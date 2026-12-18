/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "ActiveAE.h"
#include "windowing/amlogic/SettingsMirror.h"

#include "ActiveAEDeviceChange.h"
#include "ActiveAESettings.h"
#include "ActiveAESound.h"
#include "ActiveAEStream.h"
#include "ServiceBroker.h"
#include "cores/AudioEngine/AEResampleFactory.h"
#include "cores/AudioEngine/Encoders/AEEncoderFFmpeg.h"
#include "cores/AudioEngine/Interfaces/IAudioCallback.h"
#include "cores/AudioEngine/Utils/AEStreamData.h"
#include "cores/AudioEngine/Utils/AEStreamInfo.h"
#include "cores/AudioEngine/Utils/AEUtil.h"
#include "cores/DataCacheCore.h"
#include "filesystem/File.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/StringUtils.h"
#include "utils/log.h"
#include "windowing/WinSystem.h"
#if defined(HAS_LIBAMCODEC)
#include "windowing/amlogic/OutputWorker.h"
#include "windowing/amlogic/ThreadRole.h"
#endif

#include <algorithm>
#include <chrono>
#include <fstream>
#include <sstream>
#include <time.h>
#include <memory>
#include <mutex>

using namespace AE;
using namespace ActiveAE;

using namespace std::chrono_literals;

namespace
{
constexpr float MAX_CACHE_LEVEL = 0.4f; // total cache time of stream in seconds;
constexpr unsigned int PCM_HISTORY_MS = 800; // more than the water level and the device hold
constexpr float MAX_WATER_LEVEL = 0.2f; // buffered time after stream stages in seconds;
constexpr float MIN_WATER_LEVEL = 0.02f; // min buffer time to prevent underrun
constexpr float MIN_WATER_LEVEL_RESAMPLE = 0.1f; // min buffer time in resample mode
constexpr float BUFFER_LEVEL_INCREMENT = 0.0001f; // increment step for ramp-up
// TrueHD passthrough sync errors are measured scaled by this factor (see the
// sync measurement loop); the engine's accumulator holds scaled ms.
constexpr double TRUEHD_PASSTHROUGH_ERROR_SCALE = 0.45;
constexpr double MAX_BUFFER_TIME = 0.1; // max time of a buffer in seconds;

#if defined(HAS_LIBAMCODEC)
std::string ReadWhole(const char* path)
{
  std::ifstream file(path);
  std::ostringstream text;
  text << file.rdbuf();
  return text.str();
}

// 5.B2-6: the device list (the ALSA cards) and the HDMI sink's audio block as hdmitx parsed it
// from the EDID (the SADs an ELD carries); the second is empty while hdmitx renegotiates
std::pair<std::string, std::string> DeviceSnapshot()
{
  return {ReadWhole("/proc/asound/cards"), ReadWhole("/sys/class/amhdmitx/amhdmitx0/aud_cap")};
}

bool Blank(const std::string& text)
{
  return text.find_first_not_of(" \t\r\n") == std::string::npos;
}
#endif

//! \brief Retry interval for a sink that will not open, doubling to a ceiling.
//! A device that returns announces itself, so only a fault that clears by itself needs the
//! interval to stay short.
std::chrono::milliseconds ErrorRetryDelay(unsigned int consecutiveFailures)
{
  constexpr std::chrono::milliseconds FIRST{500};
  constexpr std::chrono::milliseconds CEILING{30000};

  const unsigned int doublings = std::min(consecutiveFailures ? consecutiveFailures - 1 : 0u, 8u);
  const std::chrono::milliseconds delay{FIRST.count() * (1LL << doublings)};
  return std::min(delay, CEILING);
}

bool IsDefaultDevice(const AESinkDevice& device)
{
  return StringUtils::EqualsNoCase(device.name, "default");
}

bool IsSameDevice(const std::string& driver, const std::string& name, const AESinkDevice& device)
{
  return driver == device.driver && name == device.name;
}

bool IsPreferredDeviceAvailable(const AESinkDevice& configured, const AESinkDevice& validated)
{
  if (configured.driver != validated.driver)
    return false;

  if (configured.name == validated.name)
    return true;

  return !configured.friendlyName.empty() && !validated.friendlyName.empty() &&
         configured.friendlyName == validated.friendlyName;
}
} // unnamed namespace

void CEngineStats::Reset(unsigned int sampleRate, bool pcm)
{
  std::unique_lock lock(m_lock);
  m_sinkDelay.SetDelay(0.0);
  m_sinkSampleRate = sampleRate;
  m_bufferedSamples = 0;
  m_bufferedRawTime = 0.0;
  m_suspended = false;
  m_pcmOutput = pcm;
}

void CEngineStats::UpdateSinkDelay(const AEDelayStatus& status, int samples, int pauseMs)
{
  std::unique_lock lock(m_lock);
  m_sinkDelay = status;
  if (samples > m_bufferedSamples)
  {
    CLog::Log(LOGERROR, "CEngineStats::UpdateSinkDelay - inconsistency in buffer time");
  }
  else
  {
    m_bufferedSamples -= samples;
    if (!m_pcmOutput)
      m_bufferedRawTime = std::max(0.0, m_bufferedRawTime - samples * RawPacketTime(pauseMs));
  }
}

void CEngineStats::AddSamples(int samples,
                              const std::list<CActiveAEStream*>& streams,
                              int pauseMs,
                              double padMs)
{
  std::unique_lock lock(m_lock);
  m_bufferedSamples += samples;
  if (!m_pcmOutput)
    m_bufferedRawTime += samples * RawPacketTime(pauseMs) + padMs / 1000.0;

  for (auto stream : streams)
  {
    UpdateStream(stream);
  }
}

void CEngineStats::PadWritten(double padMs)
{
  std::unique_lock lock(m_lock);
  if (!m_pcmOutput)
    m_bufferedRawTime = std::max(0.0, m_bufferedRawTime - padMs / 1000.0);
}

double CEngineStats::RawPacketTime(int pauseMs) const
{
  // a pause burst plays for its own length, which the start-sync walk sets
  // below a frame and a muted DTS frame truncates to whole ms
  if (pauseMs > 0)
    return pauseMs / 1000.0;
  return m_sinkFormat.m_streamInfo.GetDuration() / 1000;
}

double CEngineStats::BufferedTime() const
{
  // Passthrough counts queued time packet by packet: a packet count times the
  // frame duration read a queued sub-frame pause burst as a whole frame, and
  // the start sync landed off by the difference once it had played.
  if (m_pcmOutput)
    return static_cast<double>(m_bufferedSamples) / m_sinkSampleRate;
  return m_bufferedRawTime;
}

void CEngineStats::GetDelay(AEDelayStatus& status)
{
  std::unique_lock lock(m_lock);
  status = m_sinkDelay;
  status.delay += BufferedTime();
}

void CEngineStats::AddStream(unsigned int streamid)
{
  StreamStats stream;
  stream.m_streamId = streamid;
  stream.m_bufferedTime = 0;
  stream.m_resampleRatio = 1.0;
  stream.m_syncError = 0;
  stream.m_syncState = CAESyncInfo::AESyncState::SYNC_OFF;
  m_streamStats.push_back(stream);
}

void CEngineStats::RemoveStream(unsigned int streamid)
{
  for (auto it = m_streamStats.begin(); it != m_streamStats.end(); ++it)
  {
    if (it->m_streamId == streamid)
    {
      m_streamStats.erase(it);
      return;
    }
  }
}

void CEngineStats::UpdateStream(CActiveAEStream *stream)
{
  std::unique_lock lock(m_lock);
  for (auto &str : m_streamStats)
  {
    if (str.m_streamId == stream->m_id)
    {
      float delay = 0;
      str.m_syncState = stream->m_syncState;
      str.m_syncError = stream->m_syncError.GetLastError(str.m_errorTime);
      if (stream->m_processingBuffers)
      {
        str.m_resampleRatio = stream->m_processingBuffers->GetRR();
        delay += stream->m_processingBuffers->GetDelay();
      }
      else
      {
        str.m_resampleRatio = 1.0;
      }

      std::unique_lock lock(stream->m_statsLock);
      std::deque<CSampleBuffer*>::iterator itBuf;
      for(itBuf=stream->m_processingSamples.begin(); itBuf!=stream->m_processingSamples.end(); ++itBuf)
      {
        if (m_pcmOutput)
          delay += (float)(*itBuf)->pkt->nb_samples / (*itBuf)->pkt->config.sample_rate;
        else
          delay += static_cast<float>(m_sinkFormat.m_streamInfo.GetDuration() / 1000.0);
        delay += static_cast<float>((*itBuf)->padMs / 1000.0);
      }
      str.m_bufferedTime = static_cast<double>(delay);
      stream->m_bufferedTime = 0;
      break;
    }
  }
}

// this is used to sync a/v so we need to add sink latency here
void CEngineStats::GetDelay(AEDelayStatus& status, CActiveAEStream *stream)
{
  std::unique_lock lock(m_lock);
  status = m_sinkDelay;
  status.delay += static_cast<double>(m_sinkLatency);
  status.delay += BufferedTime();

  for (auto &str : m_streamStats)
  {
    if (str.m_streamId == stream->m_id)
    {
      std::unique_lock lock(stream->m_statsLock);
      float buffertime = static_cast<float>(str.m_bufferedTime) + stream->m_bufferedTime;
      status.delay += static_cast<double>(buffertime) * str.m_resampleRatio;
      return;
    }
  }
}

// this is used to sync a/v so we need to add sink latency here
void CEngineStats::GetSyncInfo(CAESyncInfo& info, CActiveAEStream *stream)
{
  std::unique_lock lock(m_lock);
  AEDelayStatus status;
  status = m_sinkDelay;
  status.delay += BufferedTime();

  status.delay += static_cast<double>(m_sinkLatency);

  for (auto &str : m_streamStats)
  {
    if (str.m_streamId == stream->m_id)
    {
      std::unique_lock lock(stream->m_statsLock);
      float buffertime = static_cast<float>(str.m_bufferedTime) + stream->m_bufferedTime;
      status.delay += static_cast<double>(buffertime) * str.m_resampleRatio;
      info.delay = status.GetDelay();
      info.error = str.m_syncError;
      // The player gates and corrects in real ms (its 50 ms gate, ErrorAdjust's
      // whole-frame step): hand it real ms, not the engine's scaled TrueHD unit,
      // which made its gate 111 ms real.
      if (!m_pcmOutput && m_sinkFormat.m_dataFormat == AE_FMT_RAW &&
          m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD)
        info.error /= TRUEHD_PASSTHROUGH_ERROR_SCALE;
      info.errortime = str.m_errorTime;
      info.state = str.m_syncState;
      info.rr = str.m_resampleRatio;
      return;
    }
  }
}

float CEngineStats::GetCacheTime(CActiveAEStream *stream)
{
  std::unique_lock lock(m_lock);
  float delay = 0;

  for (auto &str : m_streamStats)
  {
    if (str.m_streamId == stream->m_id)
    {
      std::unique_lock lock(stream->m_statsLock);
      float buffertime = static_cast<float>(str.m_bufferedTime) + stream->m_bufferedTime;
      delay += buffertime * static_cast<float>(str.m_resampleRatio);
      break;
    }
  }
  return delay;
}

float CEngineStats::GetCacheTotal()
{
  return MAX_CACHE_LEVEL;
}

float CEngineStats::GetMaxDelay() const
{
  return MAX_CACHE_LEVEL + MAX_WATER_LEVEL + m_sinkCacheTotal;
}

float CEngineStats::GetWaterLevel()
{
  std::unique_lock lock(m_lock);
  if (m_pcmOutput)
    return static_cast<float>(m_bufferedSamples) / m_sinkSampleRate;
  else
    return static_cast<float>(static_cast<double>(m_bufferedSamples) *
                              m_sinkFormat.m_streamInfo.GetDuration() / 1000.0);
}

void CEngineStats::SetSuspended(bool state)
{
  std::unique_lock lock(m_lock);
  m_suspended = state;
}

bool CEngineStats::IsSuspended()
{
  std::unique_lock lock(m_lock);
  return m_suspended;
}

void CEngineStats::SetCurrentSinkFormat(const AEAudioFormat& SinkFormat)
{
  std::unique_lock lock(m_lock);
  m_sinkFormat = SinkFormat;
}

AEAudioFormat CEngineStats::GetCurrentSinkFormat()
{
  std::unique_lock lock(m_lock);
  return m_sinkFormat;
}

CActiveAE::CActiveAE() :
  CThread("ActiveAE"),
  m_controlPort("OutputControlPort", &m_inMsgEvent, &m_outMsgEvent),
  m_dataPort("OutputDataPort", &m_inMsgEvent, &m_outMsgEvent),
  m_sink(&m_outMsgEvent)
{
  m_volume = 1.0;
  m_volumeScaled = 1.0;
  m_aeVolume = 1.0;
  m_muted = false;
  m_aeMuted = false;
  m_mode = MODE_PCM;
  m_encoder = NULL;
  m_vizInitialized = false;
  m_sinkHasVolume = false;
  m_aeGUISoundForce = false;
  m_stats.Reset(48000, true);
  m_streamIdGen = 0;

  m_settingsHandler = std::make_unique<CActiveAESettings>(*this);
}

CActiveAE::~CActiveAE()
{
  m_settingsHandler.reset();

  Dispose();
}

void CActiveAE::Dispose()
{
  if (m_isWinSysReg)
  {
    CWinSystemBase *winsystem = CServiceBroker::GetWinSystem();
    if (winsystem)
      winsystem->Unregister(this);
    m_isWinSysReg = false;
  }

  m_bStop = true;
  m_outMsgEvent.Set();
  StopThread();
  m_controlPort.Purge();
  m_dataPort.Purge();
  m_sink.Dispose();
}

//-----------------------------------------------------------------------------
// Behavior
//-----------------------------------------------------------------------------

enum AE_STATES
{
  AE_TOP = 0,                      // 0
  AE_TOP_WAIT_PRECOND,             // 1
  AE_TOP_ERROR,                    // 2
  AE_TOP_UNCONFIGURED,             // 3
  AE_TOP_RECONFIGURING,            // 4
  AE_TOP_CONFIGURED,               // 5
  AE_TOP_CONFIGURED_SUSPEND,       // 6
  AE_TOP_CONFIGURED_IDLE,          // 6
  AE_TOP_CONFIGURED_PLAY,          // 7
};

int AE_parentStates[] = {
    -1,
    0, //TOP_ERROR
    0, //AE_TOP_WAIT_PRECOND
    0, //TOP_UNCONFIGURED
    0, //TOP_CONFIGURED
    0, //TOP_RECONFIGURING
    5, //TOP_CONFIGURED_SUSPEND
    5, //TOP_CONFIGURED_IDLE
    5, //TOP_CONFIGURED_PLAY
};

void CActiveAE::StateMachine(int signal, Protocol *port, Message *msg)
{
  for (int state = m_state; ; state = AE_parentStates[state])
  {
    switch (state)
    {
    case AE_TOP: // TOP
      if (port == &m_controlPort)
      {
        switch (signal)
        {
        case CActiveAEControlProtocol::GETSTATE:
          msg->Reply(CActiveAEControlProtocol::ACC, &m_state, sizeof(m_state));
          return;
        case CActiveAEControlProtocol::VOLUME:
          m_volume = *(float*)msg->data;
          m_volumeScaled = CAEUtil::GainToScale(CAEUtil::PercentToGain(m_volume));
          if (m_sinkHasVolume)
            m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::VOLUME, &m_volume, sizeof(float));
          return;
        case CActiveAEControlProtocol::MUTE:
          m_muted = *(bool*)msg->data;
          return;
        case CActiveAEControlProtocol::KEEPCONFIG:
          m_extKeepConfig = std::chrono::milliseconds(*reinterpret_cast<unsigned int*>(msg->data));
          return;
        case CActiveAEControlProtocol::SESSIONHOLD:
        {
          const bool hold = *reinterpret_cast<bool*>(msg->data);
          if (hold == m_extSessionHold)
            return;
          m_extSessionHold = hold;
          m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::HOLDBURSTS, &hold, sizeof(bool));
          // a format from before this session (music) is not the session's
          if (hold)
            m_heldFormatValid = false;
          CLog::Log(LOGINFO, "CActiveAE - session hold {}", hold ? "on" : "off");
          if (!hold)
          {
            m_heldFormatValid = false;
            // released between streams: fall back as a normal stream end,
            // once the output still in the sink has played
            if (m_streams.empty() && m_state != AE_TOP_UNCONFIGURED)
            {
              AEDelayStatus status;
              m_stats.GetDelay(status);
              m_extDrainTimer.Set(
                  std::chrono::milliseconds(static_cast<int>(status.GetDelay() * 1000)));
              m_extDrain = true;
              m_extTimeout = 0ms;
            }
          }
          return;
        }
        case CActiveAEControlProtocol::STARTGATE:
        {
          const bool gated = *reinterpret_cast<bool*>(msg->data);
          if (gated == m_extStartGate)
            return;
          m_extStartGate = gated;
          if (gated)
          {
            m_startGateDroppedSounds = 0;
            CLog::Log(LOGINFO, "CActiveAE - start gate set");
            // a drain's Configure would open 2.0 PCM in the old mode
            if (m_extDrain)
            {
              m_extDrain = false;
              CLog::Log(LOGINFO, "CActiveAE - start gate: pending drain cancelled");
            }
          }
          else
          {
            CLog::Log(LOGINFO, "CActiveAE - start gate clear, {} GUI sounds dropped",
                      m_startGateDroppedSounds);
            // a FREESTREAM under the gate armed no drain: with no stream and nothing held, fall
            // back as that stream end would have (a stream opening next cancels it in Configure)
            if (m_streams.empty() && !(m_extSessionHold && m_heldFormatValid) &&
                m_state != AE_TOP_UNCONFIGURED && !m_extDrain)
            {
              if (m_extKeepConfig > 0ms)
                m_extDrainTimer.Set(m_extKeepConfig);
              else
              {
                AEDelayStatus status;
                m_stats.GetDelay(status);
                m_extDrainTimer.Set(
                    std::chrono::milliseconds(static_cast<int>(status.GetDelay() * 1000)) + 1s);
              }
              m_extDrain = true;
              m_extTimeout = 0ms;
              CLog::Log(LOGINFO, "CActiveAE - start gate clear with no stream: drain armed");
            }
          }
          return;
        }
        case CActiveAEControlProtocol::DISPLAYRESET:
          m_extDisplayLost = false;
          ReplayAfterDisplayReset();
          return;
        case CActiveAEControlProtocol::APPFOCUSED:
          m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::APPFOCUSED, msg->data, sizeof(bool));
          return;
        case CActiveAEControlProtocol::YIELDDEVICE:
        {
          Message* sinkReply = nullptr;
          bool success = false;
          if (m_sink.m_controlPort.SendOutMessageSync(CSinkControlProtocol::RESERVE, &sinkReply, 1s,
                                                      msg->data, sizeof(bool)))
          {
            success = sinkReply->signal == CSinkControlProtocol::ACC;
            sinkReply->Release();
          }
          if (!success)
            CLog::LogF(LOGERROR, "sink failed to handle the yield request");
          msg->Reply(success ? CActiveAEControlProtocol::ACC : CActiveAEControlProtocol::ERR);
          return;
        }
        case CActiveAEControlProtocol::STREAMRESAMPLEMODE:
          MsgStreamParameter *par;
          par = reinterpret_cast<MsgStreamParameter*>(msg->data);
          if (par->stream)
          {
            par->stream->m_resampleMode = par->parameter.int_par;
            par->stream->m_resampleIntegral = 0.0;
          }
          ConfigureLowLatency();
          return;
        default:
          break;
        }
      }
      else if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CActiveAEDataProtocol::NEWSOUND:
          CActiveAESound *sound;
          sound = *(CActiveAESound**)msg->data;
          if (sound)
          {
            m_sounds.push_back(sound);
            ResampleSounds();
          }
          return;
        case CActiveAEDataProtocol::FREESTREAM:
          MsgStreamFree *msgStreamFree;
          msgStreamFree = reinterpret_cast<MsgStreamFree*>(msg->data);
          DiscardStream(msgStreamFree->stream);
          msg->Reply(CActiveAEDataProtocol::ACC);
          return;
        case CActiveAEDataProtocol::FREESOUND:
          sound = *(CActiveAESound**)msg->data;
          DiscardSound(sound);
          return;
        case CActiveAEDataProtocol::DRAINSTREAM:
          CActiveAEStream *stream;
          stream = *(CActiveAEStream**)msg->data;
          stream->m_drain = true;
          stream->m_processingBuffers->SetDrain(true);
          msg->Reply(CActiveAEDataProtocol::ACC);
          stream->m_streamPort->SendInMessage(CActiveAEDataProtocol::STREAMDRAINED);
          return;
        default:
          break;
        }
      }
      else if (port == &m_sink.m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::RETURNSAMPLE:
          CSampleBuffer **buffer;
          buffer = (CSampleBuffer**)msg->data;
          if (buffer)
          {
            (*buffer)->Return();
          }
          return;
        default:
          break;
        }
      }
      {
        std::string portName = port == NULL ? "timer" : port->portName;
        CLog::Log(LOGWARNING, "CActiveAE::{} - signal: {} from port: {} not handled for state: {}",
                  __FUNCTION__, signal, portName, m_state);
      }
      return;

    case AE_TOP_WAIT_PRECOND:
      if (port == &m_controlPort)
      {
        switch (signal)
        {
          case CActiveAEControlProtocol::INIT:
            LoadSettings();
            if (!m_settings.device.empty() && CAESinkFactory::HasSinks())
            {
              m_state = AE_TOP_UNCONFIGURED;
              m_bStateMachineSelfTrigger = true;
            }
            else
            {
              // Application can't handle error case and work without an AE
              msg->Reply(CActiveAEControlProtocol::ACC);
            }
            return;

          case CActiveAEControlProtocol::DEVICECHANGE:
          case CActiveAEControlProtocol::DEFAULTDEVICECHANGE:
          case CActiveAEControlProtocol::DEVICECOUNTCHANGE:
            LoadSettings();
            if (!m_settings.device.empty() && CAESinkFactory::HasSinks())
            {
              m_controlPort.SendOutMessage(CActiveAEControlProtocol::INIT);
            }
            return;

          default:
            break;
        }
      }
      break;

    case AE_TOP_ERROR:
      if (port == &m_controlPort)
      {
        switch (signal)
        {
          case CActiveAEControlProtocol::DEVICECHANGE:
          case CActiveAEControlProtocol::DEFAULTDEVICECHANGE:
          case CActiveAEControlProtocol::DEVICECOUNTCHANGE:
            if (m_extTimeout != 0ms)
            {
              m_sink.EnumerateSinkList(true, "");
              m_extErrorRetries = 0;
              m_extTimeout = 0ms;
            }
            return;
          case CActiveAEControlProtocol::DISPLAYRESET:
            // a sink that comes back with the display announces itself here (the HDMI sound
            // card reports no ELD change), so retry at once; the top state replays the reset
            m_extErrorRetries = 0;
            m_extTimeout = 0ms;
            break;
          case CActiveAEControlProtocol::RECONFIGURE:
            m_extErrorRetries = 0;
            m_extTimeout = 0ms;
            return;
          default:
            break;
        }
      }
      else if (port == NULL) // timeout
      {
        switch (signal)
        {
        case CActiveAEControlProtocol::TIMEOUT:
          m_extError = false;
          // a held format the sink refused between streams: retry as a
          // normal stream end would, so the next stream can still open
          if (m_streams.empty())
            m_heldFormatValid = false;
          LoadSettings();
          Configure();
          if (!m_extError)
          {
            m_extErrorRetries = 0;
            m_state = AE_TOP_CONFIGURED_PLAY;
            m_extTimeout = 0ms;
          }
          else
          {
            m_state = AE_TOP_ERROR;
            m_extTimeout = ErrorRetryDelay(++m_extErrorRetries);
          }
          return;
        default:
          break;
        }
      }
      break;

    case AE_TOP_UNCONFIGURED:
      if (port == &m_controlPort)
      {
        switch (signal)
        {
        case CActiveAEControlProtocol::INIT:
          m_keepOutputAcrossDisplay = aml_presentation_validated() &&
                                      !XFILE::CFile::Exists("special://profile/keepsink_off");
          m_extError = false;
          m_sink.EnumerateSinkList(false, "");
          LoadSettings();
          ValidateOutputDevices(true);
          Configure();
          if (!m_isWinSysReg)
          {
            CWinSystemBase *winsystem = CServiceBroker::GetWinSystem();
            if (winsystem)
            {
              winsystem->Register(this);
              m_isWinSysReg = true;
            }
          }
          msg->Reply(CActiveAEControlProtocol::ACC);
          if (!m_extError)
          {
            m_state = AE_TOP_CONFIGURED_IDLE;
            m_extTimeout = 0ms;
          }
          else
          {
            m_state = AE_TOP_ERROR;
            m_extTimeout = 500ms;
          }
          return;

        default:
          break;
        }
      }
      break;

    case AE_TOP_RECONFIGURING:
      if (port == NULL) // timeout
      {
        switch (signal)
        {
        case CActiveAEControlProtocol::TIMEOUT:
          // drain
          if (RunStages())
          {
            m_extTimeout = 0ms;
            return;
          }
          if (!m_sinkBuffers->m_inputSamples.empty() || !m_sinkBuffers->m_outputSamples.empty())
          {
            m_extTimeout = 100ms;
            return;
          }
          if (NeedReconfigureSink())
            DrainSink();

          if (!m_extError)
            Configure();
          if (!m_extError)
          {
            m_state = AE_TOP_CONFIGURED_PLAY;
            m_extTimeout = 0ms;
          }
          else
          {
            m_state = AE_TOP_ERROR;
            m_extTimeout = 500ms;
          }
          m_extDeferData = false;
          return;
        default:
          break;
        }
      }
      break;

    case AE_TOP_CONFIGURED:
      if (port == &m_controlPort)
      {
        bool streaming;
        switch (signal)
        {
        case CActiveAEControlProtocol::RECONFIGURE:
        {
          // held between streams: the sink keeps sending pause bursts
          if (m_streams.empty() && !m_extSessionHold)
          {
            streaming = false;
            m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::STREAMING, &streaming, sizeof(bool));
          }
          LoadSettings();
          m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::SETNOISETYPE, &m_settings.streamNoise, sizeof(bool));
          m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::SETSILENCETIMEOUT,
                                              &m_settings.silenceTimeoutMinutes, sizeof(int));
          ChangeResamplers();
          if (!NeedReconfigureBuffers() && !NeedReconfigureSink())
            return;
          m_state = AE_TOP_RECONFIGURING;
          m_extTimeout = 0ms;
          // don't accept any data until we are reconfigured
          m_extDeferData = true;
          return;
        }
        case CActiveAEControlProtocol::SUSPEND:
          UnconfigureSink();
          m_stats.SetSuspended(true);
          m_state = AE_TOP_CONFIGURED_SUSPEND;
          m_extDeferData = true;
          m_extSuspended = true;
          return;
        case CActiveAEControlProtocol::DISPLAYLOST:
          if (m_sink.GetDeviceType(m_mode == MODE_PCM ? m_settings.device : m_settings.passthroughdevice) == AE_DEVTYPE_HDMI)
          {
            const bool idleClosed = StartGateIdleClose();
            // the output keeps its sink across the mode change: the player
            // takes back what the device has not played and lands it after
            if (m_keepOutputAcrossDisplay)
            {
              m_extDisplayLost = true;
              m_extLostIgnored = 0;
#if defined(HAS_LIBAMCODEC)
              // a superseding set's loss keeps the window's record and its snapshot (union)
              if (!m_extLostRecord && OUTPUT::SettleOnW())
              {
                m_extLostRecord = true;
                m_extLostChanges = 0;
                const auto snapshot = DeviceSnapshot();
                m_extLostSnapshot = snapshot.first + '\x1f' + snapshot.second;
              }
#endif
              msg->Reply(CActiveAEControlProtocol::ACC);
              return;
            }
            // closed and the device kept: the reset's Configure reopens only on a change
            if (!idleClosed)
              UnconfigureSink();
            m_stats.SetSuspended(true);
            m_state = AE_TOP_CONFIGURED_SUSPEND;
            m_extDeferData = true;
          }
          msg->Reply(CActiveAEControlProtocol::ACC);
          return;
        case CActiveAEControlProtocol::DEVICECHANGE:
          // no reopen inside a mode change, as a suspended engine drops it
          if (m_extDisplayLost)
          {
            LogIgnoredInDisplayLost("DEVICECHANGE");
            RecordInDisplayLost(signal, nullptr);
            return;
          }
          time_t now;
          time(&now);
          CLog::Log(LOGDEBUG,"CActiveAE - device change event");
          while (!m_extLastDeviceChange.empty() && (now - m_extLastDeviceChange.front() > 0))
          {
            m_extLastDeviceChange.pop();
          }
          if (m_extLastDeviceChange.size() > 2)
          {
            CLog::Log(LOGWARNING, "CActiveAE - received {} device change events within one second",
                      m_extLastDeviceChange.size());
            return;
          }
          m_extLastDeviceChange.push(now);
          UnconfigureSink();
          // after the close: no landing can reach the old sink any more
          RestartSyncForSinkReopen(true);
          m_controlPort.PurgeOut(CActiveAEControlProtocol::DEVICECHANGE);
          m_sink.EnumerateSinkList(true, "");
          LoadSettings();
          ValidateOutputDevices(false);
          m_extErrorRetries = 0;
          m_extError = false;
          // another device between streams: the held format was the old one's
          if (m_streams.empty())
            m_heldFormatValid = false;
          Configure();
          if (!m_extError)
          {
            m_state = AE_TOP_CONFIGURED_PLAY;
            m_extTimeout = 0ms;
          }
          else
          {
            m_state = AE_TOP_ERROR;
            m_extTimeout = 500ms;
          }
          return;
        case CActiveAEControlProtocol::DEVICECOUNTCHANGE:
          if (!m_extDisplayLost)
            HandleDeviceCountChange(reinterpret_cast<const char*>(msg->data), false);
          else
          {
            LogIgnoredInDisplayLost("DEVICECOUNTCHANGE");
            RecordInDisplayLost(signal, reinterpret_cast<const char*>(msg->data));
          }
          return;
        case CActiveAEControlProtocol::DEFAULTDEVICECHANGE:
          if (!m_extDisplayLost)
            HandleDeviceCountChange("", true);
          else
          {
            LogIgnoredInDisplayLost("DEFAULTDEVICECHANGE");
            RecordInDisplayLost(signal, nullptr);
          }
          return;
        case CActiveAEControlProtocol::PAUSESTREAM:
          CActiveAEStream *stream;
          stream = *(CActiveAEStream**)msg->data;
          TakeBackParkJump(stream, "pause");
          // Arm the resume landing target. The resume start-sync lands AT the
          // remembered epoch alignment (see SyncStream) instead of taking a
          // fresh draw around zero: a RAW stream has no post-INSYNC actuator,
          // so wherever start-sync lands is permanent, and a resume that
          // re-parks tens of ms away from the pre-pause alignment is a visible
          // lipsync step (measured 2026-08-19: -44.5ms in one pause/resume
          // cycle, parked under the 50ms DISCON gate forever). The target
          // itself was captured at the epoch's first settled measurement - NOT
          // here - so a pause right after a landing (when the accumulator's
          // last error was just flushed to zero) still aims at the true park.
          if (!stream->m_paused && m_mode == MODE_RAW &&
              stream->m_syncState == CAESyncInfo::AESyncState::SYNC_INSYNC &&
              stream->m_resumeSyncTargetValid)
          {
            stream->m_useResumeSyncTarget = true;
            stream->m_resumeSyncChecks = 2;
            CLog::Log(LOGDEBUG,
                      "CActiveAE - pause with parked sync error {:f} ms, resume will land there",
                      stream->m_resumeSyncTarget);
          }
          if (!stream->m_paused && HoldOutput() && stream->m_pClock &&
              stream->m_pClock->GetHoldFrom() > 0.0 && HoldStream(stream))
          {
            // P5-97: a held pause re-cues the audio from the picture it resumes on, so its resume
            // lands in sync; a park kept through a display's hold carried the error of a dark
            // window the player had not known about for the rest of the stream
            if (stream->m_useResumeSyncTarget && stream->m_resumeSyncTarget != 0.0)
            {
              CLog::Log(LOGDEBUG,
                        "CActiveAE - held pause: resume will land at 0 (the park {:f} ms is not "
                        "kept)",
                        stream->m_resumeSyncTarget);
              stream->m_resumeSyncTarget = 0.0;
              stream->m_resumeSyncTargetJumpAt = {};
            }
            stream->m_paused = true;
            return;
          }
          if (!stream->m_paused && m_streams.size() == 1)
          {
            // PCM: the output plays to the cut, the rest waits on the stream
            if (!(HoldPcm() && stream->m_pClock && stream->m_pClock->GetHoldFrom() > 0.0 &&
                  HoldStream(stream)))
              FlushEngine();
            // a held session pauses on pause bursts, as a player's bitstream
            // output does (a held start, a user pause); zeros re-lock the AVR
            if (!m_extSessionHold)
            {
              streaming = false;
              m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::STREAMING, &streaming,
                                                  sizeof(bool));
            }
          }
          stream->m_paused = true;
          return;
        case CActiveAEControlProtocol::RESUMESTREAM:
          stream = *(CActiveAEStream**)msg->data;
          if (stream->m_paused)
            stream->m_syncState = CAESyncInfo::AESyncState::SYNC_START;
          stream->m_paused = false;
          streaming = true;
          m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::STREAMING, &streaming, sizeof(bool));
          m_extTimeout = 0ms;
          return;
        case CActiveAEControlProtocol::FLUSHSTREAM:
          stream = *(CActiveAEStream**)msg->data;
          SFlushStream(stream);
          msg->Reply(CActiveAEControlProtocol::ACC);
          m_extTimeout = 0ms;
          return;
        case CActiveAEControlProtocol::STREAMAMP:
          MsgStreamParameter *par;
          par = reinterpret_cast<MsgStreamParameter*>(msg->data);
          par->stream->m_limiter.SetAmplification(par->parameter.float_par);
          par->stream->m_amplify = par->parameter.float_par;
          return;
        case CActiveAEControlProtocol::STREAMVOLUME:
          par = reinterpret_cast<MsgStreamParameter*>(msg->data);
          par->stream->m_volume = par->parameter.float_par;
          return;
        case CActiveAEControlProtocol::STREAMRGAIN:
          par = reinterpret_cast<MsgStreamParameter*>(msg->data);
          par->stream->m_rgain = par->parameter.float_par;
          return;
        case CActiveAEControlProtocol::STREAMRESAMPLERATIO:
          par = reinterpret_cast<MsgStreamParameter*>(msg->data);
          if (par->stream->m_processingBuffers)
          {
            par->stream->m_processingBuffers->SetRR(par->parameter.double_par, m_settings.atempoThreshold);
          }
          return;
        case CActiveAEControlProtocol::STREAMFFMPEGINFO:
          MsgStreamFFmpegInfo *info;
          info = reinterpret_cast<MsgStreamFFmpegInfo*>(msg->data);
          info->stream->m_profile = info->profile;
          info->stream->m_matrixEncoding = info->matrix_encoding;
          info->stream->m_audioServiceType = info->audio_service_type;
          return;
        case CActiveAEControlProtocol::STREAMFADE:
          MsgStreamFade *fade;
          fade = reinterpret_cast<MsgStreamFade*>(msg->data);
          fade->stream->m_fadingBase = fade->from;
          fade->stream->m_fadingTarget = fade->target;
          fade->stream->m_fadingTime = fade->millis;
          fade->stream->m_fadingSamples = -1;
          return;
        case CActiveAEControlProtocol::STOPSOUND:
          CActiveAESound *sound;
          sound = *(CActiveAESound**)msg->data;
          SStopSound(sound);
          return;
        default:
          break;
        }
      }
      else if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CActiveAEDataProtocol::PLAYSOUND:
          CActiveAESound *sound;
          sound = *(CActiveAESound**)msg->data;
          if (sound)
          {
            if (m_settings.guisoundmode == AE_SOUND_OFF ||
               (m_settings.guisoundmode == AE_SOUND_IDLE && !m_streams.empty()))
              return;
            // a held bitstream output has no PCM mix for it
            if (m_extSessionHold && m_mode == MODE_RAW)
              return;
            // it would reopen an idle sink before a gated start's mode is set
            if (m_extStartGate && m_streams.empty())
            {
              if (m_startGateDroppedSounds++ == 0)
                CLog::Log(LOGINFO, "CActiveAE - start gate: GUI sound dropped");
              return;
            }

            SoundState st = {sound, 0};
            m_sounds_playing.push_back(st);
            m_extTimeout = 0ms;
            m_state = AE_TOP_CONFIGURED_PLAY;
          }
          return;
        case CActiveAEDataProtocol::NEWSTREAM:
          MsgStreamNew *streamMsg;
          CActiveAEStream *stream;
          streamMsg = reinterpret_cast<MsgStreamNew*>(msg->data);
          stream = CreateStream(streamMsg);
          if(stream)
          {
            msg->Reply(CActiveAEDataProtocol::ACC, &stream, sizeof(CActiveAEStream*));
            LoadSettings(&streamMsg->format);
            Configure();
            if (!m_extError)
            {
              m_state = AE_TOP_CONFIGURED_PLAY;
              m_extTimeout = 0ms;
            }
            else
            {
              m_state = AE_TOP_ERROR;
              m_extTimeout = 500ms;
            }
          }
          else
            msg->Reply(CActiveAEDataProtocol::ERR);
          return;
        case CActiveAEDataProtocol::STREAMSAMPLE:
          MsgStreamSample *msgData;
          CSampleBuffer *samples;
          msgData = reinterpret_cast<MsgStreamSample*>(msg->data);
          samples = msgData->stream->m_processingSamples.front();
          msgData->stream->m_processingSamples.pop_front();
          if (samples != msgData->buffer)
            CLog::Log(LOGERROR, "CActiveAE - inconsistency in stream sample message");
          if (msgData->buffer->pkt->nb_samples == 0)
            msgData->buffer->Return();
          else
            msgData->stream->m_processingBuffers->m_inputSamples.push_back(msgData->buffer);
          m_extTimeout = 0ms;
          m_state = AE_TOP_CONFIGURED_PLAY;
          return;
        case CActiveAEDataProtocol::FREESTREAM:
          MsgStreamFree *msgStreamFree;
          msgStreamFree = reinterpret_cast<MsgStreamFree*>(msg->data);
          DiscardStream(msgStreamFree->stream);
          msg->Reply(CActiveAEDataProtocol::ACC);
          // held: the sink stays open in this format until the next stream
          if (m_streams.empty() && m_extSessionHold && m_heldFormatValid)
          {
            CLog::Log(LOGDEBUG, "CActiveAE - last stream gone, output held");
          }
          else if (m_streams.empty() && !m_extStartGate)
          {
            if (m_extKeepConfig > 0ms)
              m_extDrainTimer.Set(m_extKeepConfig);
            else
            {
              AEDelayStatus status;
              m_stats.GetDelay(status);
              if (msgStreamFree->finish)
                m_extDrainTimer.Set(
                    std::chrono::milliseconds(static_cast<int>(status.GetDelay() * 1000)));
              else
                m_extDrainTimer.Set(
                    std::chrono::milliseconds(static_cast<int>(status.GetDelay() * 1000)) + 1s);
            }
            m_extDrain = true;
          }
          m_extTimeout = 0ms;
          m_state = AE_TOP_CONFIGURED_PLAY;
          return;
        case CActiveAEDataProtocol::DRAINSTREAM:
          stream = *(CActiveAEStream**)msg->data;
          stream->m_drain = true;
          stream->m_processingBuffers->SetDrain(true);
          m_extTimeout = 0ms;
          m_state = AE_TOP_CONFIGURED_PLAY;
          msg->Reply(CActiveAEDataProtocol::ACC);
          return;
        default:
          break;
        }
      }
      else if (port == &m_sink.m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::RETURNSAMPLE:
          CSampleBuffer **buffer;
          buffer = (CSampleBuffer**)msg->data;
          if (buffer)
          {
            (*buffer)->Return();
          }
          m_extTimeout = 0ms;
          m_state = AE_TOP_CONFIGURED_PLAY;
          return;
        default:
          break;
        }
      }
      break;

    case AE_TOP_CONFIGURED_SUSPEND:
      if (port == &m_controlPort)
      {
        bool displayReset = false;
        switch (signal)
        {
        case CActiveAEControlProtocol::DISPLAYLOST:
          // already closed: a second announcement of the same loss
          msg->Reply(CActiveAEControlProtocol::ACC);
          return;
        case CActiveAEControlProtocol::DISPLAYRESET:
          m_extDisplayLost = false;
          // a kept-lost window ending here is dropped, as today (no replay later)
          m_extLostRecord = false;
          m_extLostChanges = 0;
          if (m_extSuspended)
            return;
          CLog::Log(LOGDEBUG,"CActiveAE - display reset event");
          displayReset = true;
          [[fallthrough]];
        case CActiveAEControlProtocol::INIT:
          m_extError = false;
          m_extSuspended = false;
          if (!displayReset)
          {
            m_controlPort.PurgeOut(CActiveAEControlProtocol::DEVICECHANGE);
            m_controlPort.PurgeOut(CActiveAEControlProtocol::DEFAULTDEVICECHANGE);
            m_controlPort.PurgeOut(CActiveAEControlProtocol::DEVICECOUNTCHANGE);
            m_sink.EnumerateSinkList(true, "");
            LoadSettings();
            ValidateOutputDevices(false);
          }
          RestartSyncForSinkReopen(false);
          Configure();
          if (!displayReset)
            msg->Reply(CActiveAEControlProtocol::ACC);
          if (!m_extError)
          {
            m_state = AE_TOP_CONFIGURED_PLAY;
            m_extTimeout = 0ms;
          }
          else
          {
            m_state = AE_TOP_ERROR;
            m_extTimeout = 500ms;
          }
          m_stats.SetSuspended(false);
          m_extDeferData = false;
          return;
        case CActiveAEControlProtocol::DEVICECHANGE:
        case CActiveAEControlProtocol::DEFAULTDEVICECHANGE:
        case CActiveAEControlProtocol::DEVICECOUNTCHANGE:
          return;
        default:
          break;
        }
      }
      else if (port == &m_sink.m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::RETURNSAMPLE:
          CSampleBuffer **buffer;
          buffer = (CSampleBuffer**)msg->data;
          if (buffer)
          {
            (*buffer)->Return();
          }
          return;
        default:
          break;
        }
      }
      else if (port == NULL) // timeout
      {
        switch (signal)
        {
        case CActiveAEControlProtocol::TIMEOUT:
          m_extTimeout = 1000ms;
          return;
        default:
          break;
        }
      }
      break;

    case AE_TOP_CONFIGURED_IDLE:
      if (port == &m_controlPort)
      {
        switch (signal)
        {
        case CActiveAEControlProtocol::RESUMESTREAM:
          CActiveAEStream *stream;
          stream = *(CActiveAEStream**)msg->data;
          stream->m_paused = false;
          stream->m_syncState = CAESyncInfo::AESyncState::SYNC_START;
          m_state = AE_TOP_CONFIGURED_PLAY;
          m_extTimeout = 0ms;
          return;
        case CActiveAEControlProtocol::FLUSHSTREAM:
          stream = *(CActiveAEStream**)msg->data;
          SFlushStream(stream);
          msg->Reply(CActiveAEControlProtocol::ACC);
          m_state = AE_TOP_CONFIGURED_PLAY;
          m_extTimeout = 0ms;
          return;
        default:
          break;
        }
      }
      else if (port == NULL) // timeout
      {
        switch (signal)
        {
        case CActiveAEControlProtocol::TIMEOUT:
          ResampleSounds();
          ClearDiscardedBuffers();
          if (m_extDrain)
          {
            if (m_extDrainTimer.IsTimePast())
            {
              Configure();
              if (!m_extError)
              {
                m_state = AE_TOP_CONFIGURED_PLAY;
                m_extTimeout = 0ms;
              }
              else
              {
                m_state = AE_TOP_ERROR;
                m_extTimeout = 500ms;
              }
            }
            else
              m_extTimeout = m_extDrainTimer.GetTimeLeft();
          }
          else
            m_extTimeout = 5000ms;
          return;
        default:
          break;
        }
      }
      break;

    case AE_TOP_CONFIGURED_PLAY:
      if (port == NULL) // timeout
      {
        switch (signal)
        {
        case CActiveAEControlProtocol::TIMEOUT:
          if (m_extError)
          {
            m_state = AE_TOP_ERROR;
            m_extTimeout = 100ms;
            return;
          }
          if (RunStages())
          {
            m_extTimeout = 0ms;
            return;
          }
          if (!m_extDrain && HasWork())
          {
            ClearDiscardedBuffers();
            m_extTimeout = 100ms;
            return;
          }
          m_extTimeout = 0ms;
          m_state = AE_TOP_CONFIGURED_IDLE;
          return;
        default:
          break;
        }
      }
      break;

    default: // we are in no state, should not happen
      CLog::Log(LOGERROR, "CActiveAE::{} - no valid state: {}", __FUNCTION__, m_state);
      return;
    }
  } // for
}

void CActiveAE::Process()
{
#if defined(HAS_LIBAMCODEC)
  OUTPUT::SetThreadRole("A");
#endif
  Message *msg = NULL;
  Protocol *port = NULL;
  bool gotMsg;
  XbmcThreads::EndTime<> timer;

  m_state = AE_TOP_WAIT_PRECOND;
  m_extTimeout = 1000ms;
  m_bStateMachineSelfTrigger = false;
  m_extDrain = false;
  m_extDeferData = false;
  m_extKeepConfig = 0ms;

  // start sink
  m_sink.Start();

  while (!m_bStop)
  {
    gotMsg = false;
    timer.Set(m_extTimeout);

    if (m_bStateMachineSelfTrigger)
    {
      m_bStateMachineSelfTrigger = false;
      // self trigger state machine
      StateMachine(msg->signal, port, msg);
      if (!m_bStateMachineSelfTrigger)
      {
        msg->Release();
        msg = NULL;
      }
      continue;
    }
    // check control port
    else if (m_controlPort.ReceiveOutMessage(&msg))
    {
      gotMsg = true;
      port = &m_controlPort;
    }
    // check sink data port
    else if (m_sink.m_dataPort.ReceiveInMessage(&msg))
    {
      gotMsg = true;
      port = &m_sink.m_dataPort;
    }
    else if (!m_extDeferData)
    {
      // check data port
      if (m_dataPort.ReceiveOutMessage(&msg))
      {
        gotMsg = true;
        port = &m_dataPort;
      }
      // stream data ports
      else
      {
        std::list<CActiveAEStream*>::iterator it;
        for(it=m_streams.begin(); it!=m_streams.end(); ++it)
        {
          if((*it)->m_streamPort->ReceiveOutMessage(&msg))
          {
            gotMsg = true;
            port = &m_dataPort;
            break;
          }
        }
      }
    }

    if (gotMsg)
    {
      StateMachine(msg->signal, port, msg);
      if (!m_bStateMachineSelfTrigger)
      {
        msg->Release();
        msg = NULL;
      }
      continue;
    }

    // wait for message
    else if (m_outMsgEvent.Wait(m_extTimeout))
    {
      m_extTimeout = timer.GetTimeLeft();
      continue;
    }
    // time out
    else
    {
      msg = m_controlPort.GetMessage();
      msg->signal = CActiveAEControlProtocol::TIMEOUT;
      port = 0;
      // signal timeout to state machine
      StateMachine(msg->signal, port, msg);
      if (!m_bStateMachineSelfTrigger)
      {
        msg->Release();
        msg = NULL;
      }
    }
  }
}

AEAudioFormat CActiveAE::GetInputFormat(AEAudioFormat *desiredFmt)
{
  AEAudioFormat inputFormat;

  if (m_streams.empty() && m_extSessionHold && m_heldFormatValid)
  {
    inputFormat = m_heldFormat;
  }
  else if (m_streams.empty())
  {
    inputFormat.m_dataFormat    = AE_FMT_FLOAT;
    inputFormat.m_sampleRate    = 48000;
    inputFormat.m_channelLayout = AE_CH_LAYOUT_2_0;
    inputFormat.m_frames        = 0;
    inputFormat.m_frameSize     = 0;
  }
  // force input format after unpausing slave
  else if (desiredFmt != NULL)
  {
    inputFormat = *desiredFmt;
  }
  // keep format when having multiple streams
  else if (m_streams.size() > 1 && m_silenceBuffers == NULL)
  {
    inputFormat = m_inputFormat;
  }
  else
  {
    inputFormat = m_streams.front()->m_format;
    m_inputFormat = inputFormat;
  }

  return inputFormat;
}

void CActiveAE::Configure(AEAudioFormat *desiredFmt)
{
  bool initSink = false;

  AEAudioFormat sinkInputFormat, inputFormat;
  AEAudioFormat oldInternalFormat = m_internalFormat;
  AEAudioFormat oldSinkRequestFormat = m_sinkRequestFormat;

  inputFormat = GetInputFormat(desiredFmt);

  m_sinkRequestFormat = inputFormat;
  ApplySettingsToFormat(m_sinkRequestFormat, m_settings, (int*)&m_mode);
  // the hold keeps a bitstream output; decoded PCM (and transcode, whose rule
  // needs a stream) takes the normal path between streams
  if (!m_streams.empty())
  {
    m_heldFormat = inputFormat;
    m_heldFormatValid = m_mode == MODE_RAW;
  }
  m_extKeepConfig = 0ms;

  std::string device = (m_sinkRequestFormat.m_dataFormat == AE_FMT_RAW) ? m_settings.passthroughdevice : m_settings.device;

  const AESinkDevice dev = CAESinkFactory::ParseDevice(device);
  const bool requestedDefaultDevice = IsDefaultDevice(dev);

  if ((!CompareFormat(m_sinkRequestFormat, m_sinkFormat) &&
       !CompareFormat(m_sinkRequestFormat, oldSinkRequestFormat)) ||
      m_currDevice.compare(dev.name) != 0 || m_settings.driver.compare(dev.driver) != 0)
  {
    FlushEngine();
    if (!InitSink())
      return;
    m_settings.driver = dev.driver;
    m_currDevice = dev.name;
    m_currentDeviceFollowsDefault =
        requestedDefaultDevice || !IsSameDevice(m_openedDriver, m_openedDevice, dev);
    initSink = true;
    m_outputIsHdmi = m_sink.GetDeviceType(m_mode == MODE_PCM ? m_settings.device
                                                             : m_settings.passthroughdevice) ==
                     AE_DEVTYPE_HDMI;
    m_stats.Reset(m_sinkFormat.m_sampleRate, m_mode == MODE_PCM);
    m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::VOLUME, &m_volume, sizeof(float));

    if (m_sinkRequestFormat.m_dataFormat != AE_FMT_RAW)
    {
      // limit buffer size in case of sink returns large buffer
      double buffertime = (double)m_sinkFormat.m_frames / m_sinkFormat.m_sampleRate;
      if (buffertime > MAX_BUFFER_TIME)
      {
        CLog::Log(LOGWARNING,
                  "ActiveAE::{} - sink returned large period time of {} ms, reducing to {} ms",
                  __FUNCTION__, (int)(buffertime * 1000), (int)(MAX_BUFFER_TIME * 1000));
        m_sinkFormat.m_frames = MAX_BUFFER_TIME * m_sinkFormat.m_sampleRate;
      }
    }
  }

  if (m_silenceBuffers)
  {
    m_discardBufferPools.push_back(std::move(m_silenceBuffers));
    m_silenceBuffers = NULL;
  }

  // held bitstream output between streams: the sink stays in the stream's
  // format and sends pause bursts; no PCM silence or GUI-sound buffers
  if (m_streams.empty() && m_extSessionHold && m_heldFormatValid && m_mode == MODE_RAW)
  {
    sinkInputFormat = m_sinkFormat;
    m_internalFormat = inputFormat;
    bool streaming = true;
    m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::STREAMING, &streaming, sizeof(bool));
  }
  // buffers for driving gui sounds if no streams are active
  else if (m_streams.empty())
  {
    inputFormat = m_sinkFormat;
    if (m_sinkFormat.m_channelLayout.Count() > m_sinkRequestFormat.m_channelLayout.Count())
    {
      inputFormat.m_channelLayout = m_sinkRequestFormat.m_channelLayout;
      inputFormat.m_channelLayout.ResolveChannels(m_sinkFormat.m_channelLayout);
    }
    inputFormat.m_dataFormat = AE_FMT_FLOAT;
    inputFormat.m_frameSize = inputFormat.m_channelLayout.Count() *
                              (CAEUtil::DataFormatToBits(inputFormat.m_dataFormat) >> 3);
    m_silenceBuffers = std::make_unique<CActiveAEBufferPool>(inputFormat);
    m_silenceBuffers->Create(MAX_WATER_LEVEL*1000);
    sinkInputFormat = inputFormat;
    m_internalFormat = inputFormat;

    bool streaming = false;
    m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::STREAMING, &streaming, sizeof(bool));

    delete m_encoder;
    m_encoder = NULL;

    if (m_encoderBuffers)
    {
      m_discardBufferPools.push_back(std::move(m_encoderBuffers));
    }
    if (m_vizBuffers)
    {
      m_discardBufferPools.push_back(std::move(m_vizBuffers));
    }
    if (m_vizBuffersInput)
    {
      m_discardBufferPools.push_back(std::move(m_vizBuffersInput));
    }
  }
  // resample buffers for streams
  else
  {
    bool streaming = true;
    m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::STREAMING, &streaming, sizeof(bool));

    AEAudioFormat outputFormat;
    if (m_mode == MODE_RAW)
    {
      inputFormat.m_frames = m_sinkFormat.m_frames;
      outputFormat = inputFormat;
      sinkInputFormat = m_sinkFormat;
    }
    // transcode everything with more than 2 channels
    else if (m_mode == MODE_TRANSCODE)
    {
      outputFormat = inputFormat;
      outputFormat.m_dataFormat = AE_FMT_FLOATP;
      outputFormat.m_sampleRate = 48000;
      outputFormat.m_streamInfo.m_type = m_sinkRequestFormat.m_streamInfo.m_type;

      // setup encoder
      if (!m_encoder)
      {
        m_encoder = new CAEEncoderFFmpeg();
        m_encoder->Initialize(outputFormat, true);
        m_encoderFormat = outputFormat;
      }
      else
        outputFormat = m_encoderFormat;

      outputFormat.m_channelLayout = m_encoderFormat.m_channelLayout;
      outputFormat.m_frames = m_encoderFormat.m_frames;

      // encoder buffer
      if (m_encoder->GetCodecID() == AV_CODEC_ID_AC3 || m_encoder->GetCodecID() == AV_CODEC_ID_EAC3)
      {
        AEAudioFormat format;
        format.m_channelLayout += AE_CH_FC;
        format.m_dataFormat = AE_FMT_RAW;
        format.m_sampleRate = 48000;
        format.m_channelLayout = AE_CH_LAYOUT_2_0;
        format.m_streamInfo.m_type = (m_encoder->GetCodecID() == AV_CODEC_ID_EAC3)
                                         ? CAEStreamInfo::STREAM_TYPE_EAC3
                                         : CAEStreamInfo::STREAM_TYPE_AC3;
        format.m_streamInfo.m_channels = 2;
        format.m_streamInfo.m_sampleRate = 48000;
        format.m_streamInfo.m_frameSize = m_encoderFormat.m_frames;
        //! @todo implement
        if (m_encoderBuffers && initSink)
        {
          m_discardBufferPools.push_back(std::move(m_encoderBuffers));
        }
        if (!m_encoderBuffers)
        {
          m_encoderBuffers = std::make_unique<CActiveAEBufferPool>(format);
          m_encoderBuffers->Create(MAX_WATER_LEVEL*1000);
        }
      }

      sinkInputFormat = m_sinkFormat;
    }
    else
    {
      outputFormat = m_sinkFormat;
      outputFormat.m_dataFormat = AE_IS_PLANAR(outputFormat.m_dataFormat) ? AE_FMT_FLOATP : AE_FMT_FLOAT;
      outputFormat.m_frameSize = outputFormat.m_channelLayout.Count() *
                                 (CAEUtil::DataFormatToBits(outputFormat.m_dataFormat) >> 3);

      // due to channel ordering of the driver, a sink may return more channels than
      // requested, i.e. 2.1 request returns FL,FR,BL,BR,FC,LFE for ALSA
      // in this case we need to downmix to requested format
      if (m_sinkFormat.m_channelLayout.Count() > m_sinkRequestFormat.m_channelLayout.Count())
      {
        outputFormat.m_channelLayout = m_sinkRequestFormat.m_channelLayout;
        outputFormat.m_channelLayout.ResolveChannels(m_sinkFormat.m_channelLayout);
      }

      // internally we use ffmpeg layouts, means that layout won't change in resample
      // stage. preserve correct layout for sink stage where remapping is done
      uint64_t avlayout = CAEUtil::GetAVChannelLayout(outputFormat.m_channelLayout);
      outputFormat.m_channelLayout = CAEUtil::GetAEChannelLayout(avlayout);

      //! @todo adjust to decoder
      sinkInputFormat = outputFormat;
    }
    m_internalFormat = outputFormat;

    std::list<CActiveAEStream*>::iterator it;
    for(it=m_streams.begin(); it!=m_streams.end(); ++it)
    {
      if (!(*it)->m_inputBuffers)
      {
        // align input buffers with period of sink or encoder
        (*it)->m_format.m_frames = m_internalFormat.m_frames * ((float)(*it)->m_format.m_sampleRate / m_internalFormat.m_sampleRate);

        // create buffer pool
        (*it)->m_inputBuffers = std::make_unique<CActiveAEBufferPool>((*it)->m_format);
        // a pause can give back what the output holds (design §16.22)
        // E-AC-3 counts its pool in bursts; with m_repeat > 1 a buffer is a part of one
        const bool hold = m_mode == MODE_RAW && aml_presentation_validated();
        const unsigned int repeat =
            (*it)->m_format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_EAC3
                ? std::max(1u, (*it)->m_format.m_streamInfo.m_repeat)
                : 1;
        (*it)->m_inputBuffers->Create(hold ? (MAX_CACHE_LEVEL * 1000 + 200) * repeat
                                           : MAX_CACHE_LEVEL * 1000);
        (*it)->m_streamSpace = (*it)->m_format.m_frameSize * (*it)->m_format.m_frames;

        // if input format does not follow ffmpeg channel mask, we may need to remap channels
        (*it)->InitRemapper();
      }
      // a paused stream holds only unprocessed input from its own pool, which
      // outlives the sink: a held start keeps the start of its sound across
      // the display reset's sink reopen (design 13.ab)
      std::deque<CSampleBuffer*> carried;
      if (initSink && (*it)->m_processingBuffers && (*it)->m_paused)
      {
        carried.swap((*it)->m_processingBuffers->m_inputSamples);
        if (!(*it)->m_processingBuffers->m_outputSamples.empty())
          CLog::Log(LOGWARNING, "ActiveAE - sink reopen drops {} processed buffers of a paused stream",
                    (*it)->m_processingBuffers->m_outputSamples.size());
      }
      double resampleRatio = 1.0;
      if (initSink && (*it)->m_processingBuffers)
      {
        resampleRatio = (*it)->m_processingBuffers->GetRR();
        (*it)->m_processingBuffers->Flush();
        (*it)->m_padSplit = false;
        m_discardBufferPools.push_back((*it)->m_processingBuffers->GetResampleBuffers());
        m_discardBufferPools.push_back((*it)->m_processingBuffers->GetAtempoBuffers());
        (*it)->m_processingBuffers.reset();
      }
      if (!(*it)->m_processingBuffers)
      {
        (*it)->m_processingBuffers = std::make_unique<CActiveAEStreamBuffers>(
            (*it)->m_inputBuffers->m_format, outputFormat, m_settings.resampleQuality);
        (*it)->m_processingBuffers->ForceResampler((*it)->m_forceResampler);

        (*it)->m_processingBuffers->Create(MAX_CACHE_LEVEL * 1000, false, m_settings.stereoupmix,
                                           m_settings.normalizelevels, m_settings.mixSubLevel);

        // A stream only sends its resample ratio when it changes, so keep it
        // across a sink change
        (*it)->m_processingBuffers->SetRR(resampleRatio, m_settings.atempoThreshold);
      }
      if (!carried.empty())
      {
        CLog::Log(LOGINFO, "ActiveAE - sink reopen keeps {} input buffers of a paused stream",
                  carried.size());
        (*it)->m_processingBuffers->m_inputSamples = std::move(carried);
      }
      if (m_mode == MODE_TRANSCODE || m_streams.size() > 1)
        (*it)->m_processingBuffers->FillBuffer();

      // amplification
      (*it)->m_limiter.SetSamplerate(outputFormat.m_sampleRate);
    }

    // update buffered time of streams
    m_stats.AddSamples(0, m_streams);

    // buffers for viz
    if (!(inputFormat.m_dataFormat == AE_FMT_RAW))
    {
      std::unique_lock lock(m_vizLock);
      if (initSink && (m_vizBuffers || m_vizBuffersInput))
      {
        if (m_vizBuffers)
          m_discardBufferPools.push_back(std::move(m_vizBuffers));
        if (m_vizBuffersInput)
          m_discardBufferPools.push_back(std::move(m_vizBuffersInput));
        m_vizInitialized = false;
      }
      if (!m_audioCallback.empty())
        InitVizBuffers();
    }

    // buffers need to sync
    m_silenceBuffers = std::make_unique<CActiveAEBufferPool>(outputFormat);
    m_silenceBuffers->Create(500);
  }

  // resample buffers for sink
  if (m_sinkBuffers &&
     (!CompareFormat(m_sinkBuffers->m_format,m_sinkFormat) ||
      !CompareFormat(m_sinkBuffers->m_inputFormat, sinkInputFormat) ||
      m_sinkBuffers->m_format.m_frames != m_sinkFormat.m_frames))
  {
    m_discardBufferPools.push_back(std::move(m_sinkBuffers));
  }
  if (!m_sinkBuffers)
  {
    m_sinkBuffers = std::make_unique<CActiveAEBufferPoolResample>(sinkInputFormat, m_sinkFormat,
                                                                  m_settings.resampleQuality);
    m_sinkBuffers->Create(MAX_WATER_LEVEL*1000, true, false);
  }

  // PCM history (design §16.24): what the output holds, twice over for a resume
  ClearHistory();
  const bool history = m_mode == MODE_PCM && !m_streams.empty() &&
                       (m_internalFormat.m_dataFormat == AE_FMT_FLOAT ||
                        m_internalFormat.m_dataFormat == AE_FMT_FLOATP) &&
                       aml_presentation_validated();
  if (m_historyBuffers && (!history || !CompareFormat(m_historyBuffers->m_format, m_internalFormat) ||
                           m_historyBuffers->m_format.m_frames != m_internalFormat.m_frames))
    m_discardBufferPools.push_back(std::move(m_historyBuffers));
  if (history && !m_historyBuffers)
  {
    m_historyBuffers = std::make_unique<CActiveAEBufferPool>(m_internalFormat);
    m_historyBuffers->Create(2 * PCM_HISTORY_MS);
  }

  ConfigureLowLatency();

  // reset gui sounds
  if (!CompareFormat(oldInternalFormat, m_internalFormat))
  {
    CServiceBroker::GetDataCacheCore().ResetAudioCache();
    if (m_settings.guisoundmode == AE_SOUND_ALWAYS ||
       (m_settings.guisoundmode == AE_SOUND_IDLE && m_streams.empty()) ||
       m_aeGUISoundForce)
    {
      std::vector<CActiveAESound*>::iterator it;
      for (it = m_sounds.begin(); it != m_sounds.end(); ++it)
      {
        (*it)->SetConverted(false);
      }
    }
    m_sounds_playing.clear();
  }

  ClearDiscardedBuffers();
  m_extDrain = false;
}

void CActiveAE::InitVizBuffers()
{
  if (m_internalFormat.m_dataFormat == AE_FMT_RAW || m_internalFormat.m_sampleRate == 0)
    return;

  if (!m_vizBuffers)
  {
    if (m_vizBuffersInput)
      m_discardBufferPools.push_back(std::move(m_vizBuffersInput));

    AEAudioFormat vizFormat = m_internalFormat;
    vizFormat.m_channelLayout = AE_CH_LAYOUT_2_0;
    vizFormat.m_dataFormat = AE_FMT_FLOAT;
    vizFormat.m_sampleRate = 44100;
    vizFormat.m_frames =
        m_internalFormat.m_frames *
        (static_cast<float>(vizFormat.m_sampleRate) / m_internalFormat.m_sampleRate);

    // input buffers
    m_vizBuffersInput = std::make_unique<CActiveAEBufferPool>(m_internalFormat);
    m_vizBuffersInput->Create(2000 + m_stats.GetMaxDelay() * 1000);

    // resample buffers
    m_vizBuffers = std::make_unique<CActiveAEBufferPoolResample>(m_internalFormat, vizFormat,
                                                                 m_settings.resampleQuality);
    //! @todo use cache of sync + water level
    m_vizBuffers->Create(2000 + m_stats.GetMaxDelay() * 1000, false, false);
    m_vizInitialized = false;
  }
}

CActiveAEStream* CActiveAE::CreateStream(MsgStreamNew *streamMsg)
{
  // we only can handle a single pass through stream
  bool hasRawStream = false;
  bool hasStream = false;
  std::list<CActiveAEStream*>::iterator it;
  for(it = m_streams.begin(); it != m_streams.end(); ++it)
  {
    if ((*it)->IsDrained())
      continue;
    if ((*it)->m_format.m_dataFormat == AE_FMT_RAW)
      hasRawStream = true;
    hasStream = true;
  }
  if (hasRawStream || (hasStream && (streamMsg->format.m_dataFormat == AE_FMT_RAW)))
  {
    return NULL;
  }

  // create the stream
  CActiveAEStream *stream;
  stream = new CActiveAEStream(&streamMsg->format, m_streamIdGen++, this);
  stream->m_streamPort =
      std::make_unique<CActiveAEDataProtocol>("stream", &stream->m_inMsgEvent, &m_outMsgEvent);

  // create buffer pool
  stream->m_inputBuffers = NULL; // create in Configure when we know the sink format
  stream->m_fadingSamples = 0;
  stream->m_started = false;
  stream->m_resampleMode = 0;
  stream->m_syncState = CAESyncInfo::AESyncState::SYNC_OFF;

  if (streamMsg->options & AESTREAM_PAUSED)
  {
    stream->m_paused = true;
    stream->m_streamIsBuffering = true;
  }

  if (streamMsg->options & AESTREAM_FORCE_RESAMPLE)
    stream->m_forceResampler = true;

  stream->m_pClock = streamMsg->clock;

  m_streams.push_back(stream);
  m_stats.AddStream(stream->m_id);

  return stream;
}

void CActiveAE::DiscardStream(CActiveAEStream *stream)
{
  std::list<CActiveAEStream*>::iterator it;
  for (it=m_streams.begin(); it!=m_streams.end(); )
  {
    if (stream == (*it))
    {
      while (!(*it)->m_processingSamples.empty())
      {
        (*it)->m_processingSamples.front()->Return();
        (*it)->m_processingSamples.pop_front();
      }
      if ((*it)->m_inputBuffers)
        m_discardBufferPools.push_back(std::move((*it)->m_inputBuffers));
      if ((*it)->m_processingBuffers)
      {
        (*it)->m_processingBuffers->Flush();
        m_discardBufferPools.push_back((*it)->m_processingBuffers->GetResampleBuffers());
        m_discardBufferPools.push_back((*it)->m_processingBuffers->GetAtempoBuffers());
      }
      // player_core #7 (review L6): the stream is gone, so a start it took has no taker left
      if ((*it)->m_syncState == CAESyncInfo::AESyncState::SYNC_SCHEDULED && (*it)->m_pClock)
        (*it)->m_pClock->ScheduledStartReleased((*it)->m_schedEpoch);
      ClearHistory();
      CLog::Log(LOGDEBUG, "CActiveAE::DiscardStream - audio stream deleted");
      m_stats.RemoveStream((*it)->m_id);
      delete (*it);
      it = m_streams.erase(it);
    }
    else
      ++it;
  }

  ClearDiscardedBuffers();
}

void CActiveAE::SFlushStream(CActiveAEStream *stream)
{
  while (!stream->m_processingSamples.empty())
  {
    stream->m_processingSamples.front()->Return();
    stream->m_processingSamples.pop_front();
  }
  stream->m_processingBuffers->Flush();
  stream->m_streamPort->Purge();
  stream->m_bufferedTime = 0.0;
  stream->m_paused = false;
  // player_core #7: a start it took and had no verdict for is no longer held
  if (stream->m_syncState == CAESyncInfo::AESyncState::SYNC_SCHEDULED && stream->m_pClock)
    stream->m_pClock->ScheduledStartReleased(stream->m_schedEpoch);
  stream->m_syncState = CAESyncInfo::AESyncState::SYNC_START;
  stream->m_syncError.Flush();
  stream->m_padSplit = false;
  // A flush (seek, stream switch) is a deliberate re-anchor: the fresh landing
  // toward zero IS the intended alignment, so drop the anchor epoch's target.
  // The landing that follows starts the next epoch and captures the new one.
  stream->m_useResumeSyncTarget = false;
  stream->m_resumeSyncTargetValid = false;
  stream->m_resumeSyncTarget = 0.0;
  stream->m_resumeSyncTargetRefused = 0.0;
  stream->m_resumeSyncTargetJumpAt = {};
  stream->m_resumeSyncChecks = 0;
  stream->m_captureAfterSinkReopen = false;
  stream->ResetFreeBuffers();

  // Reset Logic State Variables to revive Servo
  stream->m_lastPts = 0.0;
  stream->m_lastPtsJump = 0.0;
  stream->m_errorInterval = std::chrono::milliseconds(1000);

  // Synchronously reset servo state to prevent stale cache interaction.
  // This MUST be done before m_stats.UpdateStream(stream) is called.
  stream->m_resampleIntegral = 0.0;
  if (stream->m_processingBuffers)
  {
    stream->m_processingBuffers->SetRR(1.0, m_settings.atempoThreshold);
  }

  // flush the engine if we only have a single stream
  if (m_streams.size() == 1)
  {
    FlushEngine();
  }

  m_stats.UpdateStream(stream);
}

void CActiveAE::FlushEngine()
{
  ClearHistory();
  if (m_sinkBuffers)
    m_sinkBuffers->Flush();
  if (m_vizBuffers)
    m_vizBuffers->Flush();

  // The AC3/EAC3 encoder keeps internal state (MDCT overlap, partially filled input frame).
  // If it survives a flush, the first encoded frame after seek/pause mixes stale data from the
  // old position with the new audio, which results in an audible pop. Start from a clean encoder.
  if (m_mode == MODE_TRANSCODE && m_encoder)
  {
    AEAudioFormat encFormat = m_encoderFormat;
    delete m_encoder;
    m_encoder = new CAEEncoderFFmpeg();
    if (m_encoder->Initialize(encFormat, true))
    {
      m_encoderFormat = encFormat;
    }
    else
    {
      CLog::Log(LOGERROR, "ActiveAE::{} - failed to re-initialize encoder on flush", __FUNCTION__);
      delete m_encoder;
      m_encoder = nullptr;
      m_extError = true;
    }
  }

  // send message to sink
  Message *reply;
  if (m_sink.m_controlPort.SendOutMessageSync(CSinkControlProtocol::FLUSH, &reply, 2s))
  {
    bool success = reply->signal == CSinkControlProtocol::ACC;
    if (!success)
    {
      CLog::Log(LOGERROR, "ActiveAE::{} - returned error on flush", __FUNCTION__);
      m_extError = true;
    }
    reply->Release();
  }
  else
  {
    CLog::Log(LOGERROR, "ActiveAE::{} - failed to flush", __FUNCTION__);
    m_extError = true;
  }
  m_stats.Reset(m_sinkFormat.m_sampleRate, m_mode == MODE_PCM);
}

bool CActiveAE::KeepsOutputAcrossDisplayReset()
{
  return m_keepOutputAcrossDisplay;
}

bool CActiveAE::HoldOutput() const
{
  // a bitstream packed here (an E-AC-3 burst may carry several buffers)
  return m_mode == MODE_RAW && m_streams.size() == 1 && m_sink.NeedIecPack() &&
         aml_presentation_validated();
}

bool CActiveAE::HoldPcm() const
{
  // the history is labelled in the output's time only without a rate change
  return m_mode == MODE_PCM && m_streams.size() == 1 && m_historyBuffers &&
         m_internalFormat.m_sampleRate == m_sinkFormat.m_sampleRate;
}

namespace
{
double StartMs(const CSampleBuffer* buf)
{
  const int rate = buf->pkt->config.sample_rate;
  return (buf->ptsUs ? buf->ptsUs / 1000.0 : static_cast<double>(buf->timestamp)) -
         (rate ? buf->pkt_start_offset * 1000.0 / rate : 0.0);
}

double EndMs(const CSampleBuffer* buf)
{
  const int rate = buf->pkt->config.sample_rate;
  return StartMs(buf) + (rate ? buf->pkt->nb_samples * 1000.0 / rate : 0.0);
}

//! bytes of one frame in one plane
int PlaneFrameBytes(const CSoundPacket& pkt)
{
  return pkt.bytes_per_sample * (pkt.planes == 1 ? pkt.config.channels : 1);
}
} // namespace

void CActiveAE::KeepHistory(const CSampleBuffer* out)
{
  const CSoundPacket& pkt = *out->pkt;
  if (!out->labelled || !pkt.config.sample_rate || m_historyBuffers->m_allSamples.empty())
  {
    ClearHistory();
    return;
  }
  // a jump back (a seek the engine was not told of) starts again
  if (!m_history.empty() && StartMs(out) < StartMs(m_history.back()))
    ClearHistory();
  CSampleBuffer* buf = m_historyBuffers->GetFreeBuffer();
  if (!buf && !m_history.empty())
  {
    buf = m_history.front();
    m_history.pop_front();
  }
  const CSoundPacket* shape = m_historyBuffers->m_allSamples.front()->pkt.get();
  if (!buf || pkt.planes != shape->planes || pkt.bytes_per_sample != shape->bytes_per_sample ||
      pkt.config.channels != shape->config.channels || pkt.nb_samples > shape->max_nb_samples)
  {
    if (buf)
      buf->Return();
    ClearHistory();
    return;
  }
  const size_t bytes = static_cast<size_t>(pkt.nb_samples) * PlaneFrameBytes(pkt);
  for (int i = 0; i < pkt.planes; i++)
    memcpy(buf->pkt->data[i], pkt.data[i], bytes);
  buf->pkt->nb_samples = pkt.nb_samples;
  buf->timestamp = out->timestamp;
  buf->ptsUs = out->ptsUs;
  buf->labelled = out->labelled;
  buf->pkt_start_offset = out->pkt_start_offset;
  buf->padMs = out->padMs;
  buf->labelLagMs = out->labelLagMs;
  buf->centerMixLevel = out->centerMixLevel;
  buf->landNs = 0;
  buf->landEpoch = 0;
  m_history.push_back(buf);
  while (m_history.size() > 1 && EndMs(m_history.back()) - EndMs(m_history.front()) > PCM_HISTORY_MS)
  {
    m_history.front()->Return();
    m_history.pop_front();
  }
}

void CActiveAE::ClearHistory()
{
  for (CSampleBuffer* buf : m_history)
    buf->Return();
  m_history.clear();
}

bool CActiveAE::HoldHistory(CActiveAEStream* stream, double cutMs)
{
  // after volume and conversion: the history has the same samples
  m_sinkBuffers->Flush();
  if (m_vizBuffers)
    m_vizBuffers->Flush();
  if (cutMs <= 0.0)
  {
    ClearHistory();
    return false;
  }

  std::deque<CSampleBuffer*> older;
  for (CSampleBuffer* buf : m_history)
  {
    CSoundPacket& pkt = *buf->pkt;
    if (EndMs(buf) <= cutMs + 0.001)
    {
      buf->Return();
      continue;
    }
    const double startMs = StartMs(buf);
    if (older.empty() && startMs < cutMs)
    {
      // the output played the head
      const int skip = std::min(
          pkt.nb_samples - 1,
          static_cast<int>(std::llround((cutMs - startMs) * pkt.config.sample_rate / 1000.0)));
      const int frameBytes = PlaneFrameBytes(pkt);
      for (int i = 0; i < pkt.planes; i++)
        memmove(pkt.data[i], pkt.data[i] + skip * frameBytes,
                static_cast<size_t>(pkt.nb_samples - skip) * frameBytes);
      pkt.nb_samples -= skip;
      buf->pkt_start_offset -= skip;
    }
    if (older.empty())
      buf->padMs = 0;
    older.push_back(buf);
  }
  m_history.clear();
  // the output has cut: nothing queued again is a gap at the resume, not a flush
  if (older.empty())
  {
    CLog::Log(LOGWARNING, "ActiveAE - pause: nothing after the cut {:.3f} ms in the history",
              cutMs);
    if (stream->m_schedEpoch)
      m_sink.AbandonStart(stream->m_schedEpoch);
    m_stats.Reset(m_sinkFormat.m_sampleRate, m_mode == MODE_PCM);
    return true;
  }

  const double firstMs = StartMs(older.front());
  if (firstMs > cutMs + 1.0)
    CLog::Log(LOGWARNING, "ActiveAE - pause: {:.3f} ms after the cut no longer in the history",
              firstMs - cutMs);
  // the output faded out at the cut: fade in from it
  const int fadeFrames = static_cast<int>(m_internalFormat.m_sampleRate / 250);
  int faded = 0;
  for (CSampleBuffer* buf : older)
  {
    CSoundPacket& pkt = *buf->pkt;
    const int perFrame = pkt.planes == 1 ? pkt.config.channels : 1;
    int i = 0;
    for (; i < pkt.nb_samples && faded < fadeFrames; i++, faded++)
    {
      const float gain = static_cast<float>(faded + 1) / fadeFrames;
      for (int p = 0; p < pkt.planes; p++)
      {
        float* sample = reinterpret_cast<float*>(pkt.data[p]) + i * perFrame;
        for (int c = 0; c < perFrame; c++)
          sample[c] *= gain;
      }
    }
    if (faded >= fadeFrames)
      break;
  }

  const size_t kept = older.size();
  stream->m_processingBuffers->PrependOutput(older);
  if (stream->m_schedEpoch)
    m_sink.AbandonStart(stream->m_schedEpoch);
  m_stats.Reset(m_sinkFormat.m_sampleRate, m_mode == MODE_PCM);
  CLog::Log(LOGINFO, "ActiveAE - pause at the cut {:.3f} ms: {} buffers from {:.3f} ms back on the stream",
            cutMs, kept, firstMs);
  return true;
}

bool CActiveAE::HoldStream(CActiveAEStream* stream)
{
  double fromMs = stream->m_pClock->GetHoldFrom();
  const bool pcm = m_mode != MODE_RAW;
  if (pcm && m_history.empty())
    return false;
  // the cut never goes before what the history still has
  if (pcm)
    fromMs = std::max(fromMs, StartMs(m_history.front()));
  Message* reply;
  if (!m_sink.m_controlPort.SendOutMessageSync(CSinkControlProtocol::HOLD, &reply, 2s, &fromMs,
                                                sizeof(fromMs)))
  {
    CLog::Log(LOGERROR, "ActiveAE::{} - failed to hold", __FUNCTION__);
    m_extError = true;
    return false;
  }
  const SinkHoldReply hold = *reinterpret_cast<SinkHoldReply*>(reply->data);
  if (pcm)
  {
    reply->Release();
    return HoldHistory(stream, hold.cutMs);
  }
  const auto* handBack = hold.handBack;
  std::deque<CSampleBuffer*> older;
  // a stream that went before this one (a track change) keeps its buffers out
  const auto keep = [&](CSampleBuffer* samples)
  {
    if (samples->pool == stream->m_inputBuffers.get() && samples->pkt->nb_samples > 0)
      older.push_back(samples);
    else
      samples->Return();
  };
  for (CSampleBuffer* samples : *handBack)
    keep(samples);
  reply->Release();

  // on their way to the output: a bitstream passes the sink pool unchanged
  for (auto* queue : {&m_sinkBuffers->m_outputSamples, &m_sinkBuffers->m_inputSamples})
  {
    for (CSampleBuffer* samples : *queue)
      keep(samples);
    queue->clear();
  }
  m_sinkBuffers->Flush();
  if (m_vizBuffers)
    m_vizBuffers->Flush();

  // A gap after the cut (a pad over 100 ms) was paid as pauses that are gone
  // now, or not at all: the buffer after it owes all of it again. The split
  // leaves every such buffer some pad, so a pad marks it.
  const bool gaps = aml_presentation_validated();
  const double frameMs = stream->m_format.m_streamInfo.GetDuration();
  const auto labelMs = [](const CSampleBuffer* samples)
  {
    return samples->ptsUs ? static_cast<double>(samples->ptsUs) / 1000.0
                          : static_cast<double>(samples->timestamp);
  };
  double contentEndMs = fromMs;
  for (CSampleBuffer* samples : older)
  {
    const double gapMs = labelMs(samples) - contentEndMs;
    samples->landNs = 0;
    samples->landEpoch = 0;
    samples->padMs = gaps && samples->labelled && samples->padMs > 0 && gapMs > 100 ? gapMs : 0;
    samples->sinkHold = false;
    if (samples->labelled)
      contentEndMs = labelMs(samples) + frameMs;
  }
  if (gaps && stream->m_padSplit && !stream->m_processingBuffers->m_outputSamples.empty())
  {
    CSampleBuffer* split = stream->m_processingBuffers->m_outputSamples.front();
    const double gapMs = labelMs(split) - contentEndMs;
    if (split->labelled && gapMs > split->padMs)
      split->padMs = std::min(gapMs, stream->m_padSplitMs);
  }
  const size_t kept = older.size();
  stream->m_processingBuffers->Prepend(older);
  stream->m_padSplit = false;
  // a start landed but not yet reached plays nothing now
  if (stream->m_schedEpoch)
    m_sink.AbandonStart(stream->m_schedEpoch);
  m_stats.Reset(m_sinkFormat.m_sampleRate, m_mode == MODE_PCM);
  CLog::Log(LOGINFO, "ActiveAE - pause from pts {:.3f} ms: {} buffers back on the stream", fromMs,
            kept);
  return true;
}

void CActiveAE::ClearDiscardedBuffers()
{
  auto it = m_discardBufferPools.begin();
  while (it != m_discardBufferPools.end())
  {
    CActiveAEBufferPoolResample* rbuf = dynamic_cast<CActiveAEBufferPoolResample*>((*it).get());
    if (rbuf)
    {
      rbuf->Flush();
    }
    // if all buffers have returned, we can delete the buffer pool
    if ((*it)->m_allSamples.size() == (*it)->m_freeSamples.size())
    {
      CLog::Log(LOGDEBUG, "CActiveAE::ClearDiscardedBuffers - buffer pool deleted");
      it = m_discardBufferPools.erase(it);
    }
    else
      ++it;
  }
}

void CActiveAE::SStopSound(CActiveAESound *sound)
{
  // A sound played again before it finished is in the list once for each play.
  const auto removed = std::erase_if(m_sounds_playing, [sound](const SoundState& state)
                                     { return state.sound == sound; });
  if (removed > 0 && sound->GetChannel() != AE_CH_NULL)
    m_aeGUISoundForce = false;
}

void CActiveAE::DiscardSound(CActiveAESound *sound)
{
  SStopSound(sound);

  std::vector<CActiveAESound*>::iterator it;
  for (it=m_sounds.begin(); it!=m_sounds.end(); ++it)
  {
    if ((*it) == sound)
    {
      m_sounds.erase(it);
      delete sound;
      return;
    }
  }
}

void CActiveAE::ChangeResamplers()
{
  std::list<CActiveAEStream*>::iterator it;
  for(it=m_streams.begin(); it!=m_streams.end(); ++it)
  {
    (*it)->m_processingBuffers->ConfigureResampler(
        m_settings.normalizelevels, m_settings.stereoupmix, m_settings.resampleQuality,
        m_settings.mixSubLevel);
  }
}

// Configure buffer level ramp-up when low latency mode is enabled
// Resample OFF --> from ~20ms to ~200ms
// Resample ON --> from ~100ms to ~200ms
// Low latency OFF --> constant to ~200ms (no ramp-up)
// The increment is added to avoid ambiguous float comparisons (0.0199999 instead of 0.020001)
void CActiveAE::ConfigureLowLatency()
{
  bool resample{false};

  if (m_settings.lowLatencyMode)
  {
    if (!m_streams.empty())
    {
      for (const auto& stream : m_streams)
      {
        if (stream->m_streamResampleMode != 0 || stream->m_resampleMode != 0)
        {
          resample = true;
          break;
        }
      }
    }
    if (resample)
      m_initialTargetBufferLevel = MIN_WATER_LEVEL_RESAMPLE + BUFFER_LEVEL_INCREMENT;
    else
      m_initialTargetBufferLevel = MIN_WATER_LEVEL + BUFFER_LEVEL_INCREMENT;
  }
  else
  {
    m_initialTargetBufferLevel = MAX_WATER_LEVEL + BUFFER_LEVEL_INCREMENT;
  }

  m_targetBufferLevel = m_initialTargetBufferLevel;

  CLog::LogF(LOGDEBUG, "Low latency mode: {} - Initial buffer level: {:.0f}ms (resample: {})",
             m_settings.lowLatencyMode, m_initialTargetBufferLevel * 1000.0f, resample);
}

void CActiveAE::ApplySettingsToFormat(AEAudioFormat& format,
                                      const AudioSettings& settings,
                                      int* mode)
{
  int oldMode = m_mode;
  if (mode)
    *mode = MODE_PCM;

  // raw pass through
  if (format.m_dataFormat == AE_FMT_RAW)
  {
    if (mode)
      *mode = MODE_RAW;
  }
  // transcode
  else if (settings.channels <= AE_CH_LAYOUT_2_0 && // no multichannel pcm
           settings.passthrough &&
           settings.ac3passthrough &&
           settings.ac3transcode &&
           !m_streams.empty() &&
           (format.m_channelLayout.Count() > 2 || settings.stereoupmix))
  {
    format.m_dataFormat = AE_FMT_RAW;
    format.m_sampleRate = 48000;
    format.m_channelLayout = AE_CH_LAYOUT_2_0;
    format.m_streamInfo.m_channels = 2;
    format.m_streamInfo.m_sampleRate = 48000;
    format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_EAC3;
    if (!settings.eac3passthrough || !m_sink.SupportsFormat(settings.passthroughdevice, format))
      format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
    if (mode)
      *mode = MODE_TRANSCODE;
  }
  else
  {
    format.m_dataFormat = AE_IS_PLANAR(format.m_dataFormat) ? AE_FMT_FLOATP : AE_FMT_FLOAT;
    // consider user channel layout for those cases
    // 1. input stream is multichannel
    // 2. stereo upmix is selected
    // 3. fixed mode
    if ((format.m_channelLayout.Count() > 2) ||
         settings.stereoupmix ||
         (settings.config == AE_CONFIG_FIXED))
    {
      CAEChannelInfo stdLayout;
      switch (settings.channels)
      {
        default:
        case  0: stdLayout = AE_CH_LAYOUT_2_0; break;
        case  1: stdLayout = AE_CH_LAYOUT_2_0; break;
        case  2: stdLayout = AE_CH_LAYOUT_2_1; break;
        case  3: stdLayout = AE_CH_LAYOUT_3_0; break;
        case  4: stdLayout = AE_CH_LAYOUT_3_1; break;
        case  5: stdLayout = AE_CH_LAYOUT_4_0; break;
        case  6: stdLayout = AE_CH_LAYOUT_4_1; break;
        case  7: stdLayout = AE_CH_LAYOUT_5_0; break;
        case  8: stdLayout = AE_CH_LAYOUT_5_1; break;
        case  9: stdLayout = AE_CH_LAYOUT_7_0; break;
        case 10: stdLayout = AE_CH_LAYOUT_7_1; break;
      }

      if (m_settings.config == AE_CONFIG_FIXED || (settings.stereoupmix && format.m_channelLayout.Count() <= 2))
        format.m_channelLayout = stdLayout;
      else if ((m_extKeepConfig > 0ms) && (settings.config == AE_CONFIG_AUTO) &&
               (oldMode != MODE_RAW))
        format.m_channelLayout = m_internalFormat.m_channelLayout;
      else
      {
        if (stdLayout == AE_CH_LAYOUT_5_0 || stdLayout == AE_CH_LAYOUT_5_1)
        {
          std::vector<CAEChannelInfo> alts;
          alts.push_back(stdLayout);
          stdLayout.ReplaceChannel(AE_CH_BL, AE_CH_SL);
          stdLayout.ReplaceChannel(AE_CH_BR, AE_CH_SR);
          alts.push_back(stdLayout);
          int bestMatch = format.m_channelLayout.BestMatch(alts);
          stdLayout = alts[bestMatch];
        }
        format.m_channelLayout.ResolveChannels(stdLayout);
      }
    }
    // don't change from multi to stereo in AUTO mode
    else if ((settings.config == AE_CONFIG_AUTO) &&
              m_stats.GetWaterLevel() > 0 && m_internalFormat.m_channelLayout.Count() > 2)
    {
      format.m_channelLayout = m_internalFormat.m_channelLayout;
    }

    if (m_sink.GetDeviceType(m_settings.device) == AE_DEVTYPE_IEC958)
    {
      if (format.m_sampleRate > m_settings.samplerate)
      {
        format.m_sampleRate = m_settings.samplerate;
        CLog::Log(LOGINFO, "CActiveAE::ApplySettings - limit samplerate for SPDIF to {}",
                  format.m_sampleRate);
      }
      format.m_channelLayout = AE_CH_LAYOUT_2_0;
    }

    if (m_settings.config == AE_CONFIG_FIXED)
    {
      format.m_sampleRate = m_settings.samplerate;
      format.m_dataFormat = AE_FMT_FLOAT;
      CLog::Log(LOGINFO, "CActiveAE::ApplySettings - Forcing samplerate to {}",
                format.m_sampleRate);
    }

    // sinks may not support mono
    if (format.m_channelLayout.Count() == 1)
    {
      format.m_channelLayout = AE_CH_LAYOUT_2_0;
    }
  }
}

bool CActiveAE::NeedReconfigureBuffers()
{
  AEAudioFormat newFormat = GetInputFormat();
  ApplySettingsToFormat(newFormat, m_settings);

  return newFormat.m_dataFormat != m_sinkRequestFormat.m_dataFormat ||
      newFormat.m_channelLayout != m_sinkRequestFormat.m_channelLayout ||
      newFormat.m_sampleRate != m_sinkRequestFormat.m_sampleRate;
}

bool CActiveAE::NeedReconfigureSink()
{
  AEAudioFormat newFormat = GetInputFormat();
  ApplySettingsToFormat(newFormat, m_settings);

  std::string device = (newFormat.m_dataFormat == AE_FMT_RAW) ? m_settings.passthroughdevice : m_settings.device;

  const AESinkDevice dev = CAESinkFactory::ParseDevice(device);

  return !CompareFormat(newFormat, m_sinkFormat) || m_currDevice.compare(dev.name) != 0 ||
         m_settings.driver.compare(dev.driver) != 0;
}

bool CActiveAE::InitSink()
{
  SinkConfig config;
  config.format = m_sinkRequestFormat;
  config.stats = &m_stats;
  config.device = (m_sinkRequestFormat.m_dataFormat == AE_FMT_RAW) ? &m_settings.passthroughdevice :
                                                                     &m_settings.device;

  // send message to sink
  m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::SETNOISETYPE, &m_settings.streamNoise, sizeof(bool));
  m_sink.m_controlPort.SendOutMessage(CSinkControlProtocol::SETSILENCETIMEOUT,
                                      &m_settings.silenceTimeoutMinutes, sizeof(int));

  Message *reply;
  if (m_sink.m_controlPort.SendOutMessageSync(CSinkControlProtocol::CONFIGURE, &reply, 5s, &config,
                                              sizeof(config)))
  {
    bool success = reply->signal == CSinkControlProtocol::ACC;
    if (!success)
    {
      reply->Release();
      CLog::Log(LOGERROR, "ActiveAE::{} - returned error", __FUNCTION__);
      m_extError = true;
      return false;
    }
    SinkReply *data;
    data = reinterpret_cast<SinkReply*>(reply->data);
    if (data)
    {
      m_sinkFormat = data->format;
      if (data->device)
      {
        const AESinkDevice openedDevice = CAESinkFactory::ParseDevice(*data->device);
        m_openedDriver = openedDevice.driver;
        m_openedDevice = openedDevice.name;
      }
      m_sinkHasVolume = data->hasVolume;
      m_stats.SetSinkCacheTotal(data->cacheTotal);
      m_stats.SetSinkLatency(data->latency);
      m_stats.SetCurrentSinkFormat(m_sinkFormat);
      m_stats.SetSinkNeedIec(m_sink.NeedIecPack());
    }
    reply->Release();
  }
  else
  {
    CLog::Log(LOGERROR, "ActiveAE::{} - failed to init", __FUNCTION__);
    m_stats.SetSinkCacheTotal(0);
    m_stats.SetSinkLatency(0);
    AEAudioFormat invalidFormat;
    invalidFormat.m_dataFormat = AE_FMT_INVALID;
    m_stats.SetCurrentSinkFormat(invalidFormat);
    m_extError = true;
    return false;
  }

  m_inMsgEvent.Reset();
  return true;
}

void CActiveAE::DrainSink()
{
  // send message to sink
  Message *reply;
  if (m_sink.m_dataPort.SendOutMessageSync(CSinkDataProtocol::DRAIN, &reply, 2s))
  {
    bool success = reply->signal == CSinkDataProtocol::ACC;
    if (!success)
    {
      reply->Release();
      CLog::Log(LOGERROR, "ActiveAE::{} - returned error on drain", __FUNCTION__);
      m_extError = true;
      return;
    }
    reply->Release();
  }
  else
  {
    CLog::Log(LOGERROR, "ActiveAE::{} - failed to drain", __FUNCTION__);
    m_extError = true;
    return;
  }
}

void CActiveAE::UnconfigureSink()
{
  // send message to sink
  Message *reply;
  if (m_sink.m_controlPort.SendOutMessageSync(CSinkControlProtocol::UNCONFIGURE, &reply, 2s))
  {
    bool success = reply->signal == CSinkControlProtocol::ACC;
    if (!success)
    {
      CLog::Log(LOGERROR, "ActiveAE::{} - returned error", __FUNCTION__);
      m_extError = true;
    }
    reply->Release();
  }
  else
  {
    CLog::Log(LOGERROR, "ActiveAE::{} - failed to unconfigure", __FUNCTION__);
    m_extError = true;
  }

  // make sure we open sink on next configure
  m_currDevice = "";
  m_openedDevice = "";
  m_openedDriver = "";
  m_currentDeviceFollowsDefault = false;

  m_inMsgEvent.Reset();
}


bool CActiveAE::RunStages()
{
  bool busy = false;

  // serve input streams
  std::list<CActiveAEStream*>::iterator it;
  for (it = m_streams.begin(); it != m_streams.end(); ++it)
  {
    if ((*it)->m_processingBuffers && !(*it)->m_paused)
      busy = (*it)->m_processingBuffers->ProcessBuffers();

    if ((*it)->m_streamIsBuffering &&
        (*it)->m_processingBuffers &&
        ((*it)->m_processingBuffers->HasInputLevel(50)))
    {
      std::unique_lock lock((*it)->m_streamLock);
      (*it)->m_streamIsBuffering = false;
    }

    // provide buffers to stream
    float time = m_stats.GetCacheTime((*it));
    CSampleBuffer *buffer;
    if (!(*it)->m_drain)
    {
      float buftime = (float)(*it)->m_inputBuffers->m_format.m_frames / (*it)->m_inputBuffers->m_format.m_sampleRate;
      if ((*it)->m_inputBuffers->m_format.m_dataFormat == AE_FMT_RAW)
        buftime = (*it)->m_inputBuffers->m_format.m_streamInfo.GetDuration() / 1000;
      while ((time < MAX_CACHE_LEVEL || (*it)->m_streamIsBuffering) &&
             !(*it)->m_inputBuffers->m_freeSamples.empty())
      {
        buffer = (*it)->m_inputBuffers->GetFreeBuffer();
        (*it)->m_processingSamples.push_back(buffer);
        (*it)->m_streamPort->SendInMessage(CActiveAEDataProtocol::STREAMBUFFER, &buffer, sizeof(CSampleBuffer*));
        (*it)->IncFreeBuffers();
        time += buftime;
      }
    }
    else
    {
      if ((*it)->m_processingBuffers->IsDrained() &&
          (*it)->m_processingSamples.empty())
      {
        (*it)->m_streamPort->SendInMessage(CActiveAEDataProtocol::STREAMDRAINED);
        (*it)->m_drain = false;
        (*it)->m_processingBuffers->SetDrain(false);
        (*it)->m_started = false;

        // set variables being polled via stream interface
        std::unique_lock lock((*it)->m_streamLock);
        if ((*it)->m_streamSlave)
        {
          CActiveAEStream *slave = (CActiveAEStream*)((*it)->m_streamSlave);
          slave->m_paused = false;

          //! @todo find better solution for this gapless bites audiophile
          if (m_settings.config == AE_CONFIG_MATCH)
            Configure(&slave->m_format);

          (*it)->m_streamSlave = NULL;
        }
        (*it)->m_streamDrained = true;
        (*it)->m_streamDraining = false;
        (*it)->m_streamFading = false;
      }
    }
  }

  // TrueHD is very jumpy, meaning the frames don't come in equidistantly. They are only smoothed
  // at the end when the IEC packing happens. Therefore adjust earlier.
  const bool isTrueHDPassthrough =
      (m_mode == MODE_RAW && m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD);

  if (m_settings.lowLatencyMode)
  {
    // m_targetBufferLevel grows progressively from ~20ms (virtual zero buffer and zero latency)
    // to ~200 ms (nominal buffer and nominal latency), same as before.
    // In resample mode is from ~100ms to ~200ms to prevent buffer underrun.
    if (m_targetBufferLevel < MAX_WATER_LEVEL)
      m_targetBufferLevel += BUFFER_LEVEL_INCREMENT; // 2000 iterations -> ramp-up of ~10 seconds
  }

  // The buffer level "GetWaterLevel()" always tries to follow m_targetBufferLevel because when it
  // is lower, audio samples are added, and when it is higher, audio samples stop being added
  // and the level goes down.
  if ((m_stats.GetWaterLevel() < m_targetBufferLevel || isTrueHDPassthrough) &&
      (m_mode != MODE_TRANSCODE || (m_encoderBuffers && !m_encoderBuffers->m_freeSamples.empty())))
  {
    // calculate sync error
    for (it = m_streams.begin(); it != m_streams.end(); ++it)
    {
      // reset target buffer level at pause (but not initial start pause)
      if ((*it)->m_paused && (*it)->m_started && m_settings.lowLatencyMode)
        m_targetBufferLevel = m_initialTargetBufferLevel;

      if ((*it)->m_paused || !(*it)->m_started || !(*it)->m_processingBuffers || !(*it)->m_pClock)
        continue;

      if ((*it)->m_processingBuffers->m_outputSamples.empty())
        continue;

      // before a scheduled start the front buffers may be ones it drops, and its
      // commit flushes the error anyway; SyncStream takes a pending one after this
      if ((*it)->m_syncState == CAESyncInfo::AESyncState::SYNC_SCHEDULED)
        continue;
      if ((*it)->m_syncState == CAESyncInfo::AESyncState::SYNC_START &&
          (m_mode == MODE_RAW || m_mode == MODE_PCM || m_mode == MODE_TRANSCODE))
      {
        int64_t startNs = 0;
        double startClockMs = 0.0;
        unsigned int epoch = 0;
        if ((*it)->m_pClock->GetScheduledStart(startNs, startClockMs, epoch) &&
            epoch != m_sink.GetCommittedStart())
          continue;
      }

      CSampleBuffer *buf = (*it)->m_processingBuffers->m_outputSamples.front();
      if (buf->labelled)
      {
        AEDelayStatus status;
        m_stats.GetDelay(status);
        double pts = StartMs(buf) - buf->padMs;
        double delay = status.GetDelay() * 1000;
        double playingPts = pts - delay;
        double maxError = ((*it)->m_syncState == CAESyncInfo::SYNC_INSYNC) ? 1000 : 5000;
        double error = playingPts - (*it)->m_pClock->GetClock();
        // Restored to upstream (2026-08-11). This fork had removed the scaling
        // on the argument that it created a physical dead zone masking real
        // error; measurement showed removing it made corrections MORE
        // sensitive to the vsyncAdjust sawtooth (up to a full frame period)
        // riding on `error` - i.e. more likely to move VIDEO when audio was
        // fine, the exact failure the scaling exists to prevent. (An earlier
        // version of this comment blamed a receiver lip-sync latch for the
        // then-open menu->feature offset; that was wrong - the offset was
        // fabricated video frame labels, fixed in AMLCodec by the per-AU pts
        // checkin. The sawtooth measurement stands on its own.)
        //
        // The accumulator therefore holds SCALED milliseconds for TrueHD
        // passthrough. SyncStream credits its corrections with the same
        // factor (errorScale) - the two sides must stay in one currency or
        // the servo over-credits itself by 1/0.45.
        //
        // underestimate error for TrueHD passthrough
        // oscillations should be less than frametime 40ms to avoid unnecessary a/v sync corrections
        if (isTrueHDPassthrough)
          error *= TRUEHD_PASSTHROUGH_ERROR_SCALE;

        if (error > maxError)
        {
          CLog::Log(LOGWARNING, "ActiveAE - large audio sync error: {:f}", error);
          error = maxError;
        }
        else if (error < -maxError)
        {
          CLog::Log(LOGWARNING, "ActiveAE - large audio sync error: {:f}", error);
          error = -maxError;
        }
        (*it)->m_syncError.Add(error);
      }
    }

    // mix streams and sounds sounds
    if (m_mode != MODE_RAW)
    {
      CSampleBuffer *out = NULL;
      if (!m_sounds_playing.empty() && m_streams.empty())
      {
        if (m_silenceBuffers && !m_silenceBuffers->m_freeSamples.empty())
        {
          out = m_silenceBuffers->GetFreeBuffer();
          for (int i=0; i<out->pkt->planes; i++)
          {
            memset(out->pkt->data[i], 0, out->pkt->linesize);
          }
          out->pkt->nb_samples = out->pkt->max_nb_samples;
        }
      }

      // mix streams
      std::list<CActiveAEStream*>::iterator it;

      // if we deal with more than a single stream, all streams
      // must provide samples for mixing
      bool allStreamsReady = true;
      for (it = m_streams.begin(); it != m_streams.end(); ++it)
      {
        if ((*it)->m_paused || !(*it)->m_started || !(*it)->m_processingBuffers)
          continue;

        if ((*it)->m_processingBuffers->m_outputSamples.empty())
          allStreamsReady = false;
      }

      bool needClamp = false;
      for (it = m_streams.begin(); it != m_streams.end() && allStreamsReady; ++it)
      {
        if ((*it)->m_paused || !(*it)->m_processingBuffers)
          continue;

        if (!(*it)->m_processingBuffers->m_outputSamples.empty())
        {
          CSampleBuffer *tmp = SyncStream(*it);
          m_stats.UpdateStream(*it);
          if (tmp)
          {
            if (!out)
              out = tmp;
            continue;
          }
          if ((*it)->m_syncWaitSilence)
            continue;

          (*it)->m_started = true;

          if (!out)
          {
            out = (*it)->m_processingBuffers->m_outputSamples.front();
            (*it)->m_processingBuffers->m_outputSamples.pop_front();
            // a buffer a scheduled start dropped plays for no time
            if (out->pkt->nb_samples == 0)
            {
              out->Return();
              out = nullptr;
              busy = true;
              continue;
            }
            if (HoldPcm())
              KeepHistory(out);

            int nb_floats = out->pkt->nb_samples * out->pkt->config.channels / out->pkt->planes;
            int nb_loops = 1;
            float fadingStep = 0.0f;

            // fading
            if ((*it)->m_fadingSamples == -1)
            {
              (*it)->m_fadingSamples = m_internalFormat.m_sampleRate * (float)(*it)->m_fadingTime / 1000.0f;
              if ((*it)->m_fadingSamples > 0)
                (*it)->m_volume = (*it)->m_fadingBase;
              else
              {
                (*it)->m_volume = (*it)->m_fadingTarget;
                std::unique_lock lock((*it)->m_streamLock);
                (*it)->m_streamFading = false;
              }
            }
            if ((*it)->m_fadingSamples > 0)
            {
              nb_floats = out->pkt->config.channels / out->pkt->planes;
              nb_loops = out->pkt->nb_samples;
              float delta = (*it)->m_fadingTarget - (*it)->m_fadingBase;
              int samples = m_internalFormat.m_sampleRate * (float)(*it)->m_fadingTime / 1000.0f;
              fadingStep = delta / samples;
            }

            // for stream amplification,
            // turned off downmix normalization,
            // or if sink format is float (in order to prevent from clipping)
            // we need to run on a per sample basis
            if ((*it)->m_amplify != 1.0f || !(*it)->m_processingBuffers->DoesNormalize() ||
                (m_sinkFormat.m_dataFormat == AE_FMT_FLOAT))
            {
              nb_floats = out->pkt->config.channels / out->pkt->planes;
              nb_loops = out->pkt->nb_samples;
            }

            for(int i=0; i<nb_loops; i++)
            {
              if ((*it)->m_fadingSamples > 0)
              {
                (*it)->m_volume += fadingStep;
                (*it)->m_fadingSamples--;

                if ((*it)->m_fadingSamples == 0)
                {
                  // set variables being polled via stream interface
                  std::unique_lock lock((*it)->m_streamLock);
                  (*it)->m_streamFading = false;
                }
              }

              // volume for stream
              float volume = (*it)->m_volume * (*it)->m_rgain;
              if(nb_loops > 1)
                volume *= (*it)->m_limiter.Run((float**)out->pkt->data, out->pkt->config.channels, i*nb_floats, out->pkt->planes > 1);

              for(int j=0; j<out->pkt->planes; j++)
              {
#if defined(HAVE_SSE) && defined(__SSE__)
                CAEUtil::SSEMulArray((float*)out->pkt->data[j]+i*nb_floats, volume, nb_floats);
#else
                float* fbuffer = (float*) out->pkt->data[j]+i*nb_floats;
                for (int k = 0; k < nb_floats; ++k)
                {
                  fbuffer[k] *= volume;
                }
#endif
              }
            }
          }
          else
          {
            CSampleBuffer *mix = NULL;
            mix = (*it)->m_processingBuffers->m_outputSamples.front();
            (*it)->m_processingBuffers->m_outputSamples.pop_front();
            if (mix->pkt->nb_samples == 0)
            {
              mix->Return();
              busy = true;
              continue;
            }
            // mixed sample for sample: a scheduled start's landing holds for both
            if (mix->landNs && !out->landNs)
            {
              out->landNs = mix->landNs;
              out->landEpoch = mix->landEpoch;
            }

            int nb_floats = mix->pkt->nb_samples * mix->pkt->config.channels / mix->pkt->planes;
            int nb_loops = 1;
            float fadingStep = 0.0f;

            // fading
            if ((*it)->m_fadingSamples == -1)
            {
              (*it)->m_fadingSamples = m_internalFormat.m_sampleRate * (float)(*it)->m_fadingTime / 1000.0f;
              (*it)->m_volume = (*it)->m_fadingBase;
            }
            if ((*it)->m_fadingSamples > 0)
            {
              nb_floats = mix->pkt->config.channels / mix->pkt->planes;
              nb_loops = mix->pkt->nb_samples;
              float delta = (*it)->m_fadingTarget - (*it)->m_fadingBase;
              int samples = m_internalFormat.m_sampleRate * (float)(*it)->m_fadingTime / 1000.0f;
              fadingStep = delta / samples;
            }

            // for streams amplification of turned off downmix normalization
            // we need to run on a per sample basis
            if ((*it)->m_amplify != 1.0f || !(*it)->m_processingBuffers->DoesNormalize())
            {
              nb_floats = out->pkt->config.channels / out->pkt->planes;
              nb_loops = out->pkt->nb_samples;
            }

            for(int i=0; i<nb_loops; i++)
            {
              if ((*it)->m_fadingSamples > 0)
              {
                (*it)->m_volume += fadingStep;
                (*it)->m_fadingSamples--;

                if ((*it)->m_fadingSamples == 0)
                {
                  // set variables being polled via stream interface
                  std::unique_lock lock((*it)->m_streamLock);
                  (*it)->m_streamFading = false;
                }
              }

              // volume for stream
              float volume = (*it)->m_volume * (*it)->m_rgain;
              if(nb_loops > 1)
                volume *= (*it)->m_limiter.Run((float**)mix->pkt->data, mix->pkt->config.channels, i*nb_floats, mix->pkt->planes > 1);

              for(int j=0; j<out->pkt->planes && j<mix->pkt->planes; j++)
              {
                float *dst = (float*)out->pkt->data[j]+i*nb_floats;
                float *src = (float*)mix->pkt->data[j]+i*nb_floats;
#if defined(HAVE_SSE) && defined(__SSE__)
                CAEUtil::SSEMulAddArray(dst, src, volume, nb_floats);
                for (int k = 0; k < nb_floats; ++k)
                {
                  if (fabs(dst[k]) > 1.0f)
                  {
                    needClamp = true;
                    break;
                  }
                }
#else
                for (int k = 0; k < nb_floats; ++k)
                {
                  dst[k] += src[k] * volume;
                  if (fabs(dst[k]) > 1.0f)
                    needClamp = true;
                }
#endif
              }
            }
            mix->Return();
          }
          busy = true;
        }
      }// for

      // finally clamp samples
      if (out && needClamp)
      {
        int nb_floats = out->pkt->nb_samples * out->pkt->config.channels / out->pkt->planes;
        for (int i=0; i<out->pkt->planes; i++)
        {
          CAEUtil::ClampArray((float*)out->pkt->data[i], nb_floats);
        }
      }

      // process output buffer, gui sounds, encode, viz
      if (out)
      {
        // viz
        {
          std::unique_lock lock(m_vizLock);
          if (!m_audioCallback.empty() && !m_streams.empty())
          {
            if (!m_vizBuffers)
              InitVizBuffers();

            if (!m_vizInitialized && m_vizBuffers)
            {
              for (auto& it : m_audioCallback)
                it->OnInitialize(2, m_vizBuffers->m_format.m_sampleRate, 32);
              m_vizInitialized = true;
            }

            if (m_vizBuffers && m_vizBuffersInput)
            {
              if (!m_vizBuffersInput->m_freeSamples.empty())
              {
                // copy the samples into the viz input buffer
                CSampleBuffer *viz = m_vizBuffersInput->GetFreeBuffer();
                int samples = out->pkt->nb_samples;
                int bytes = samples * out->pkt->config.channels / out->pkt->planes * out->pkt->bytes_per_sample;
                for(int i= 0; i < out->pkt->planes; i++)
                {
                  memcpy(viz->pkt->data[i], out->pkt->data[i], bytes);
                }
                viz->pkt->nb_samples = samples;
                m_vizBuffers->m_inputSamples.push_back(viz);
              }
              else
                CLog::Log(LOGWARNING, "ActiveAE::{} - viz ran out of free buffers", __FUNCTION__);
              AEDelayStatus status;
              m_stats.GetDelay(status);
              int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
              int64_t timestamp = now + status.GetDelay() * 1000;
              busy |= m_vizBuffers->ResampleBuffers(timestamp);
              while(!m_vizBuffers->m_outputSamples.empty())
              {
                CSampleBuffer *buf = m_vizBuffers->m_outputSamples.front();
                if ((now - buf->timestamp) < 0)
                  break;
                else
                {
                  unsigned int samples = static_cast<unsigned int>(buf->pkt->nb_samples) *
                                         buf->pkt->config.channels / buf->pkt->planes;
                  for (auto& it : m_audioCallback)
                    it->OnAudioData((float*)(buf->pkt->data[0]), samples);
                  buf->Return();
                  m_vizBuffers->m_outputSamples.pop_front();
                }
              }
            }
          }
          else if (m_vizBuffers || m_vizBuffersInput)
          {
            // Discard unused visualization pools once so RunStages does not call
            // Flush() (rebuilding SwrContext) on every audio packet.
            if (m_vizBuffers)
              m_discardBufferPools.push_back(std::move(m_vizBuffers));
            if (m_vizBuffersInput)
              m_discardBufferPools.push_back(std::move(m_vizBuffersInput));
            m_vizInitialized = false;
          }
        }

        // mix gui sounds
        MixSounds(*(out->pkt));
        if (!m_sinkHasVolume || m_muted)
          Deamplify(*(out->pkt));

        if (m_mode == MODE_TRANSCODE && m_encoder)
        {
          CSampleBuffer *buf = nullptr;
          if (out->pkt->nb_samples)
          {
            buf = m_encoderBuffers->GetFreeBuffer();
            buf->pkt->nb_samples = m_encoder->Encode(out->pkt->data[0], out->pkt->planes*out->pkt->linesize,
                                                     buf->pkt->data[0], buf->pkt->planes*buf->pkt->linesize);

            // label the frame's first decoded sample: the mix's sample 0, less
            // the encoder's priming (nb_samples here counts bytes, not samples)
            const double paddingMs = m_encoder->GetPadding() * 1000.0 / m_encoderFormat.m_sampleRate;
            const int outRate = out->pkt->config.sample_rate;
            const double startMs =
                (out->ptsUs ? static_cast<double>(out->ptsUs) / 1000.0
                            : static_cast<double>(out->timestamp)) -
                (outRate ? static_cast<double>(out->pkt_start_offset) * 1000.0 / outRate : 0.0) -
                paddingMs;
            buf->pkt_start_offset = 0;
            buf->timestamp = out->labelled ? static_cast<int64_t>(std::llround(startMs)) : 0;
            buf->ptsUs = out->labelled ? std::llround(startMs * 1000.0) : 0;
            buf->labelled = out->labelled;
            // a scheduled start lands the frame whose decode carries the mix's
            // sample 0 at its landing: the frame begins the encoder's priming earlier
            if (out->landNs && buf->pkt->nb_samples)
            {
              buf->landNs = out->landNs - std::llround(paddingMs * 1e6);
              buf->landEpoch = out->landEpoch;
            }
          }

          out->Return();
          out = buf;
        }
        busy = true;
      }

      // update stats
      if(out)
      {
        int samples = (m_mode == MODE_TRANSCODE) ? 1 : out->pkt->nb_samples;
        m_stats.AddSamples(samples, m_streams);
        m_sinkBuffers->m_inputSamples.push_back(out);
      }
    }
    // pass through
    else
    {
      std::list<CActiveAEStream*>::iterator it;
      CSampleBuffer *buffer;
      for (it = m_streams.begin(); it != m_streams.end(); ++it)
      {
        if (!(*it)->m_processingBuffers->m_outputSamples.empty() && !(*it)->m_paused)
        {
          (*it)->m_started = true;
          buffer = SyncStream(*it);
          m_stats.UpdateStream(*it);
          if (!buffer && (*it)->m_syncWaitSilence)
            continue;
          if (!buffer)
          {
            buffer = (*it)->m_processingBuffers->m_outputSamples.front();
            if (SplitRawPad(*it, buffer))
            {
              if (!(*it)->m_syncWaitSilence)
                busy = true;
              continue;
            }
            (*it)->m_processingBuffers->m_outputSamples.pop_front();
            (*it)->m_padSplit = false;
          }
          // A packet SyncStream skipped (no data, no pause burst) plays for no
          // time. Queued to the sink it would still count as a full frame of
          // sink delay until the sink dequeued it, hiding the skip from the
          // sync measurement for a whole queue depth.
          if (buffer->pkt->nb_samples == 0 && buffer->pkt->pause_burst_ms == 0)
          {
            if (m_mode == MODE_RAW && buffer->padMs > 0 && aml_presentation_validated())
              CLog::Log(LOGINFO, "ActiveAE - pad of {:.3f} ms dropped with a skipped frame",
                        buffer->padMs);
            buffer->Return();
            busy = true; // run the next walk step now, as a queued buffer would
            continue;
          }
          m_stats.AddSamples(1, m_streams,
                             buffer->pkt->nb_samples == 0 ? buffer->pkt->pause_burst_ms : 0,
                             buffer->pkt->nb_samples > 0 ? buffer->padMs : 0.0);
          m_sinkBuffers->m_inputSamples.push_back(buffer);
        }
      }
    }
  }

  // serve sink buffers
  busy |= m_sinkBuffers->ResampleBuffers();
  const bool hold = HoldOutput();
  while(!m_sinkBuffers->m_outputSamples.empty())
  {
    CSampleBuffer *out = NULL;
    out = m_sinkBuffers->m_outputSamples.front();
    m_sinkBuffers->m_outputSamples.pop_front();
    // a reference for the output, given back when the buffer has played
    out->sinkHold = hold && out->pool && out->pkt->nb_samples > 0;
    if (out->sinkHold)
      out->Acquire();
    m_sink.m_dataPort.SendOutMessage(CSinkDataProtocol::SAMPLE,
        &out, sizeof(CSampleBuffer*));
    busy = true;
  }

  return busy;
}

bool CActiveAE::HasWork()
{
  if (!m_sounds_playing.empty())
    return true;
  if (!m_sinkBuffers->m_inputSamples.empty())
    return true;
  if (!m_sinkBuffers->m_outputSamples.empty())
    return true;

  std::list<CActiveAEStream*>::iterator it;
  for (it = m_streams.begin(); it != m_streams.end(); ++it)
  {
    if (!(*it)->m_processingBuffers->HasWork())
      return true;
    if (!(*it)->m_processingSamples.empty())
      return true;
    // a scheduled start holds its first buffer until the landing is close
    if ((*it)->m_syncState == CAESyncInfo::AESyncState::SYNC_SCHEDULED)
      return true;
  }

  return false;
}

namespace
{
// RAW start-sync landing band, in the measurement's unit: the pause burst's
// whole-ms truncation leaves under one real ms (errorScale <= 1 of this).
constexpr double RAW_LANDING_BAND = 1.0;
// P5-97: a park move this large (real ms) is a jump
constexpr double PARK_JUMP_MS = 10.0;
} // namespace

namespace
{
int64_t CurrentMonotonicNs()
{
  struct timespec ts = {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}
} // namespace

// A pad over 100 ms before a RAW buffer goes out as whole-ms pauses of up to a
// frame, ahead of the buffer, so the sink's delay stays current while it plays;
// the sink writes the last part, up to a frame, sample-exact. Returns true while
// the buffer must wait.
bool CActiveAE::SplitRawPad(CActiveAEStream* stream, CSampleBuffer* buffer)
{
  // a tag lands only before its start commits: after it, the sink ignores it
  if (m_mode != MODE_RAW || !aml_presentation_validated() ||
      (buffer->landNs && stream->m_syncState == CAESyncInfo::AESyncState::SYNC_SCHEDULED))
    return false;
  if (!stream->m_padSplit && buffer->padMs <= 100)
    return false;

  if (stream->m_syncState == CAESyncInfo::AESyncState::SYNC_MUTE)
  {
    CLog::Log(LOGINFO, "ActiveAE - pad of {:.3f} ms cleared: stream muted", buffer->padMs);
    buffer->padMs = 0;
    stream->m_padSplit = false;
    return false;
  }
  // a frame SyncStream skipped: dropped with its pad
  if (buffer->pkt->nb_samples == 0)
    return false;

  const double frameMs = stream->m_format.m_streamInfo.GetDuration();
  const int burstMs = static_cast<int>(frameMs);
  if (burstMs < 1)
    return false;
  if (!stream->m_padSplit)
  {
    stream->m_padSplit = true;
    stream->m_padSplitBursts = 0;
    stream->m_padSplitSkips = 0;
    stream->m_padSplitMs = buffer->padMs;
  }
  if (buffer->padMs <= frameMs)
  {
    CLog::Log(LOGINFO,
              "ActiveAE - pad of {:.3f} ms split: {} pauses of {} ms, {:.3f} ms sample-exact{}",
              stream->m_padSplitMs, stream->m_padSplitBursts, burstMs, buffer->padMs,
              stream->m_padSplitSkips
                  ? fmt::format(", {} frames skipped ({:.3f} ms)", stream->m_padSplitSkips,
                                stream->m_padSplitSkips * frameMs)
                  : std::string());
    stream->m_padSplit = false;
    return false;
  }

  CSampleBuffer* pause = m_silenceBuffers->GetFreeBuffer();
  if (!pause)
  {
    stream->m_syncWaitSilence = true;
    return true;
  }
  pause->pkt->nb_samples = 0;
  pause->pkt->pause_burst_ms = burstMs;
  buffer->padMs -= burstMs;
  stream->m_padSplitBursts++;
  m_stats.AddSamples(1, m_streams, burstMs, 0.0);
  m_sinkBuffers->m_inputSamples.push_back(pause);
  return true;
}

// P5-97: a park jump less than a second before a pause or a sink reopen came from the window
// that led to it (a clock running on a dark link the player did not know about yet), not from
// an alignment the viewer watched: the resume lands at the park before the jump
void CActiveAE::RestartSyncForSinkReopen(bool keepScheduled)
{
  // The sink reopen and Configure() discard every stream's queued audio, so the running streams
  // have lost their sync exactly as a pause does: restart their start-sync, landing at the epoch
  // park like a resume (see PAUSESTREAM). Left SYNC_INSYNC, the first measurement mixes the old
  // and the new sink's samples. Called with the old sink closed.
  for (CActiveAEStream* stream : m_streams)
  {
    // A start the old sink already landed went with its queued audio: the new sink lands it
    // again (kept SCHEDULED, or re-scheduled from SYNC_START), never "committed" on nothing
    if (stream->m_syncState == CAESyncInfo::AESyncState::SYNC_SCHEDULED)
    {
      m_sink.ForgetCommittedStart(stream->m_schedEpoch);
      stream->m_schedLandNs = 0;
    }
    if (stream->m_paused || stream->m_syncState == CAESyncInfo::AESyncState::SYNC_OFF ||
        (keepScheduled && stream->m_syncState == CAESyncInfo::AESyncState::SYNC_SCHEDULED))
      continue;
    if (m_mode == MODE_RAW && stream->m_syncState == CAESyncInfo::AESyncState::SYNC_INSYNC &&
        stream->m_resumeSyncTargetValid)
    {
      TakeBackParkJump(stream, "sink reopen");
      stream->m_useResumeSyncTarget = true;
      stream->m_resumeSyncChecks = 2;
      CLog::Log(LOGDEBUG,
                "CActiveAE - sink reopen with parked sync error {:f} ms, restart will land there",
                stream->m_resumeSyncTarget);
    }
    else if (m_mode == MODE_RAW && !stream->m_resumeSyncTargetValid)
    {
      stream->m_captureAfterSinkReopen = true;
    }
    stream->m_syncState = CAESyncInfo::AESyncState::SYNC_START;
  }
}

void CActiveAE::TakeBackParkJump(CActiveAEStream* stream, const char* why)
{
  if (stream->m_resumeSyncTargetJumpAt == std::chrono::steady_clock::time_point{})
    return;
  const auto since = std::chrono::steady_clock::now() - stream->m_resumeSyncTargetJumpAt;
  stream->m_resumeSyncTargetJumpAt = {};
  if (since >= std::chrono::seconds(1))
    return;
  CLog::Log(LOGDEBUG,
            "CActiveAE - {}: the park's jump to {:f} ms {} ms before it is taken back to {:f} ms",
            why, stream->m_resumeSyncTarget,
            std::chrono::duration_cast<std::chrono::milliseconds>(since).count(),
            stream->m_resumeSyncTargetPrev);
  stream->m_resumeSyncTarget = stream->m_resumeSyncTargetPrev;
}

CSampleBuffer* CActiveAE::SyncStream(CActiveAEStream *stream)
{
  CSampleBuffer *ret = NULL;

  const bool wasWaitingSilence = stream->m_syncWaitSilence;
  stream->m_syncWaitSilence = false;

  if (!stream->m_pClock)
    return ret;

  // The measurement loop scales TrueHD passthrough errors by 0.45 before
  // Add() (see the isTrueHDPassthrough block above), so the accumulator holds
  // SCALED milliseconds. Every physical correction below must therefore be
  // credited in the same currency, or the servo books 1/0.45 = 2.2x more
  // correction than it performed: booked-vs-true drift accumulates per
  // clamped burst and the servo can park anywhere up to the ~222 ms-true
  // re-arm threshold. (The FIXED servo's floor is 30 scaled = 67 ms true -
  // the pre-existing upstream band, unchanged here.) Same predicate as the
  // measurement side.
  const double errorScale =
      (m_mode == MODE_RAW &&
       m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD)
          ? TRUEHD_PASSTHROUGH_ERROR_SCALE
          : 1.0;

  // A start scheduled on the clock (design §15, step 2.2): instead of muting and
  // walking onto a clock that is already running, tag each buffer with the
  // instant its first sample must leave the output, and let the sink land it
  // there. Passthrough, PCM and transcode (the encoder carries the mix's tag).
  if (stream->m_syncState == CAESyncInfo::AESyncState::SYNC_START &&
      (m_mode == MODE_RAW || m_mode == MODE_PCM || m_mode == MODE_TRANSCODE))
  {
    int64_t startNs = 0;
    double startClockMs = 0.0;
    unsigned int epoch = 0;
    if (stream->m_pClock->GetScheduledStart(startNs, startClockMs, epoch) &&
        epoch != m_sink.GetCommittedStart())
    {
      stream->m_syncState = CAESyncInfo::AESyncState::SYNC_SCHEDULED;
      stream->m_schedNs = startNs;
      stream->m_schedClockMs = startClockMs;
      stream->m_schedEpoch = epoch;
      stream->m_schedLandNs = 0;
      stream->m_processingBuffers->SetRR(1.0, m_settings.atempoThreshold);
      stream->m_resampleIntegral = 0;
      // player_core #7: its verdict (Done) or a flush (Released) ends what it took
      stream->m_pClock->ScheduledStartTaken(epoch);
      CLog::Log(LOGINFO,
                "ActiveAE - scheduled start {} of audio stream: clock {:.3f} ms at {} ns",
                epoch, startClockMs, startNs);
    }
  }
  if (stream->m_syncState == CAESyncInfo::AESyncState::SYNC_SCHEDULED)
  {
    int64_t startNs = 0;
    double startClockMs = 0.0;
    unsigned int epoch = 0;
    if (!stream->m_pClock->GetScheduledStart(startNs, startClockMs, epoch) ||
        epoch != stream->m_schedEpoch)
    {
      // the clock was changed before the start landed: start as before
      CLog::Log(LOGINFO, "ActiveAE - scheduled start {} cancelled", stream->m_schedEpoch);
      m_sink.AbandonStart(stream->m_schedEpoch);
      stream->m_pClock->ScheduledStartDone(stream->m_schedEpoch);
      stream->m_syncState = CAESyncInfo::AESyncState::SYNC_START;
    }
    else if (m_sink.GetCommittedStart() != stream->m_schedEpoch &&
             CurrentMonotonicNs() > std::max(stream->m_schedNs, stream->m_schedLandNs) + 1000000000LL)
    {
      // nothing landed a second past the start (a sink that cannot pad, or
      // input too late to land): start as before
      CLog::Log(LOGWARNING, "ActiveAE - scheduled start {} did not land, starting as before",
                stream->m_schedEpoch);
      m_sink.AbandonStart(stream->m_schedEpoch);
      stream->m_pClock->ScheduledStartDone(stream->m_schedEpoch);
      stream->m_syncState = CAESyncInfo::AESyncState::SYNC_START;
    }
    else if (m_sink.GetCommittedStart() == stream->m_schedEpoch &&
             CurrentMonotonicNs() >= stream->m_schedNs)
    {
      // landed: in sync from here; measure from a clean window, with no stale
      // resume target to walk to (the landing is the alignment)
      stream->m_syncState = CAESyncInfo::AESyncState::SYNC_INSYNC;
      stream->m_syncError.Flush(1000ms);
      stream->m_useResumeSyncTarget = false;
      stream->m_resumeSyncTargetValid = false;
      stream->m_captureAfterSinkReopen = true;
      CLog::Log(LOGINFO, "ActiveAE - scheduled start {} committed", stream->m_schedEpoch);
      stream->m_pClock->ScheduledStartDone(stream->m_schedEpoch);
    }
    else
    {
      // landed but the clock not yet running: no measurement before the
      // start; buffers stay tagged (the sink ignores tags of a landed start)
      CSampleBuffer* buf = stream->m_processingBuffers->m_outputSamples.front();
      if (buf->labelled)
      {
        // the labels name the sample at pkt_start_offset (0 for passthrough):
        // land the first one
        const int rate = buf->pkt->config.sample_rate;
        const bool raw = m_mode == MODE_RAW;
        const double ptsMs =
            (buf->ptsUs ? static_cast<double>(buf->ptsUs) / 1000.0
                        : static_cast<double>(buf->timestamp)) -
            (!raw && rate ? static_cast<double>(buf->pkt_start_offset) * 1000.0 / rate : 0.0);
        const double frameMs =
            raw ? stream->m_format.m_streamInfo.GetDuration()
                : (rate ? static_cast<double>(buf->pkt->nb_samples) * 1000.0 / rate : 0.0);
        // A gap lands where its silence starts (at the start at the latest): a
        // pause lands there and the split pays the rest of the pad after it.
        // Behind a landing already queued, the split pays it all.
        if (raw && buf->padMs > 100 && !buf->landNs && aml_presentation_validated())
        {
          if (stream->m_schedLandNs)
            return ret;
          const double gapStartMs = std::max(ptsMs - buf->padMs, stream->m_schedClockMs);
          buf->padMs = ptsMs - gapStartMs;
          const int burstMs = static_cast<int>(frameMs);
          if (buf->padMs > 100 && burstMs >= 1)
          {
            double speed = stream->m_pClock->GetClockSpeed();
            if (speed <= 0.0)
              speed = 1.0;
            const int64_t landNs =
                stream->m_schedNs +
                static_cast<int64_t>((gapStartMs - stream->m_schedClockMs) * 1e6 / speed);
            if (landNs - CurrentMonotonicNs() > 450000000LL)
            {
              stream->m_syncWaitSilence = true;
              return ret;
            }
            ret = m_silenceBuffers->GetFreeBuffer();
            if (!ret)
            {
              stream->m_syncWaitSilence = true;
              return ret;
            }
            ret->pkt->nb_samples = 0;
            ret->pkt->pause_burst_ms = burstMs;
            ret->landNs = landNs;
            ret->landEpoch = stream->m_schedEpoch;
            stream->m_schedLandNs = landNs;
            stream->m_padSplit = true;
            stream->m_padSplitBursts = 1;
            stream->m_padSplitSkips = 0;
            stream->m_padSplitMs = buf->padMs;
            buf->padMs -= burstMs;
            CLog::Log(LOGINFO, "ActiveAE - scheduled start {}: gap of {:.3f} ms lands at {:.3f} ms",
                      stream->m_schedEpoch, stream->m_padSplitMs, gapStartMs);
            return ret;
          }
          // what is left of the gap the landing pads
          buf->padMs = 0;
        }
        if (ptsMs + frameMs <= stream->m_schedClockMs + 0.001)
        {
          // ends before the first picture: there is nothing to hear it with
          // (a frame that straddles the start plays its head just before it).
          // To the labels' microsecond: the start clock is a video pts, an ulp off
          buf->pkt->nb_samples = 0;
          buf->pkt->pause_burst_ms = 0;
          CLog::Log(LOGDEBUG, "ActiveAE - scheduled start {}: frame at {:.3f} ms before the start, dropped",
                    stream->m_schedEpoch, ptsMs);
          return ret;
        }
        double speed = stream->m_pClock->GetClockSpeed();
        if (speed <= 0.0)
          speed = 1.0;
        buf->landNs = stream->m_schedNs +
                      static_cast<int64_t>((ptsMs - stream->m_schedClockMs) * 1e6 / speed);
        buf->landEpoch = stream->m_schedEpoch;
        if (buf->landNs - stream->m_schedNs > 5000000000LL)
        {
          // seconds after the picture: a pts jump, not a start
          CLog::Log(LOGWARNING,
                    "ActiveAE - scheduled start {}: first audio {:.0f} ms after the start, "
                    "starting as before",
                    stream->m_schedEpoch, (buf->landNs - stream->m_schedNs) / 1e6);
          m_sink.AbandonStart(stream->m_schedEpoch);
          stream->m_pClock->ScheduledStartDone(stream->m_schedEpoch);
          stream->m_syncState = CAESyncInfo::AESyncState::SYNC_START;
          buf->landNs = 0;
          buf->landEpoch = 0;
        }
        else
        {
          stream->m_schedLandNs = buf->landNs;
          // A new audio track starts where the demuxer is, ahead of the
          // picture by what it has read. The sink pads at most half a second,
          // so hand it the buffer only when its landing is that close.
          if (buf->landNs - CurrentMonotonicNs() > 450000000LL)
            stream->m_syncWaitSilence = true;
          return ret;
        }
      }
      else
        return ret;
    }
  }

  if (stream->m_syncState == CAESyncInfo::AESyncState::SYNC_START)
  {
    stream->m_syncState = CAESyncInfo::AESyncState::SYNC_MUTE;
    stream->m_syncError.Flush(100ms);
    stream->m_processingBuffers->SetRR(1.0, m_settings.atempoThreshold);
    stream->m_resampleIntegral = 0;
    stream->m_muteWindows = 0;
    stream->m_mutePhaseWindows = 0;
    stream->m_mutePauseCarry = 0.0;
    CLog::Log(LOGDEBUG,"ActiveAE - start sync of audio stream");
  }

  double error;
  double threshold = 100;
  if (stream->m_resampleMode)
  {
    threshold *= 2;
    if (stream->m_pClock)
    {
      double clockspeed = stream->m_pClock->GetClockSpeed();
      if (clockspeed >= 1.05 || clockspeed <= 0.95)
        threshold *= 5;
    }
  }

  std::chrono::milliseconds timeout = (stream->m_syncState != CAESyncInfo::AESyncState::SYNC_INSYNC)
                                          ? 100ms
                                          : stream->GetErrorInterval();
  bool newerror = stream->m_syncError.Get(error, timeout);

  // Resume-from-pause landing: aim the state machine at the epoch's parked
  // error instead of zero, so the resume reproduces the alignment the viewer
  // was already watching (the step is the audible defect, not the park). The
  // shift is a constant on the local decision variable only - the accumulator
  // and its Correction() bookkeeping stay in absolute terms. Same units on
  // both sides: the accumulator and the target both carry the TrueHD
  // 0.45-scaled currency when it applies.
  if (m_mode == MODE_RAW && stream->m_useResumeSyncTarget)
    error -= stream->m_resumeSyncTarget;

  if (newerror && fabs(error) > threshold && stream->m_syncState == CAESyncInfo::AESyncState::SYNC_INSYNC)
  {
    stream->m_syncState = CAESyncInfo::AESyncState::SYNC_ADJUST;
    stream->m_processingBuffers->SetRR(1.0, m_settings.atempoThreshold);
    stream->m_resampleIntegral = 0;
    stream->m_lastSyncError = error;
    CLog::Log(LOGDEBUG, "ActiveAE::SyncStream - average error {:f} above threshold of {:f}", error,
              threshold);
  }
  else if (newerror && m_mode == MODE_RAW && stream->m_useResumeSyncTarget &&
           stream->m_syncState == CAESyncInfo::AESyncState::SYNC_INSYNC)
  {
    // Post-settle confirmation of a resume landing. The landing walk measures
    // against a sink that is still refilling, so its bookkeeping can diverge
    // from physical reality by tens of ms (measured 2026-08-19: books said
    // -7ms from target, the settled accumulator read 30ms further out). This
    // first fresh measurement after the landing arrives ~4s later (see the
    // landing Flush), past the measured 2-3s reopen transient, so it comes
    // from a settled sink; if it is outside the band, re-run the adjust aimed
    // at the same target - bounded by m_resumeSyncChecks so a genuinely
    // unstable basis degrades to upstream behavior instead of chasing noise.
    // `error` is already shifted by the target here.
    // The band is a whole frame + 1, not the landing's half frame: this re-land
    // runs seconds into audible playback and can only move whole frames, so it
    // acts only when one whole-frame move reduces the residual. Both sides are
    // in the measurement's unit (TrueHD: 9 scaled per frame, band 10 = 22 ms
    // real).
    double confirmBand = 30.0;
    const double frameError = stream->m_format.m_streamInfo.GetDuration() * errorScale;
    if (frameError > 0.0)
      confirmBand = std::clamp(frameError + 1.0, 5.0, 30.0);

    if (fabs(error) > confirmBand && stream->m_resumeSyncChecks > 0)
    {
      stream->m_resumeSyncChecks--;
      stream->m_syncState = CAESyncInfo::AESyncState::SYNC_ADJUST;
      stream->m_processingBuffers->SetRR(1.0, m_settings.atempoThreshold);
      stream->m_resampleIntegral = 0;
      stream->m_lastSyncError = error;
      CLog::Log(LOGDEBUG,
                "ActiveAE::SyncStream - settled {:f} ms from the resume target, re-landing "
                "({:d} checks left)",
                error, stream->m_resumeSyncChecks);
    }
    else
    {
      stream->m_useResumeSyncTarget = false;
      CLog::Log(LOGDEBUG,
                "ActiveAE::SyncStream - resume landing settled {:f} ms from the pre-pause park "
                "({:d} checks left)",
                error, stream->m_resumeSyncChecks);
    }
  }
  else if (newerror && m_mode == MODE_RAW && !stream->m_useResumeSyncTarget &&
           stream->m_syncState == CAESyncInfo::AESyncState::SYNC_INSYNC)
  {
    // Track the resume target from every SETTLED in-sync measurement - never
    // from a landing residual, which is booked against a refilling sink and
    // measured ~10ms from the settled truth. The target is the alignment the
    // viewer is watching when the pause (or display reset) comes, so it has to
    // follow it: captured once per epoch it went stale after any player
    // ErrorAdjust (which moves the clock a whole frame and with it this error)
    // or slow drift, and the next resume landed back on the old alignment - a
    // step of up to a frame, next to the player's correction gate. Mutually
    // exclusive with the confirmation branch above (not while a landing is
    // armed).
    if (stream->m_captureAfterSinkReopen)
    {
      // This window started at a landing after a sink reopen and blends in
      // the refill transient; the next one is settled.
      stream->m_captureAfterSinkReopen = false;
      CLog::Log(LOGDEBUG,
                "ActiveAE::SyncStream - sink reopen, epoch park capture deferred past {:f} ms",
                error);
    }
    else
    {
      // Keep the park the viewer is watching, as long as a landing within its
      // band stays clear of the player's correction gate. The gate is real ms
      // (GetSyncInfo reports real ms); the park and the band are in the
      // measurement's unit (TrueHD: scaled).
      const double band =
          stream->m_format.m_streamInfo.GetDuration() > 0.0 ? RAW_LANDING_BAND : 30.0;
      const double gate = CServiceBroker::GetSettingsComponent()
                              ->GetAdvancedSettings()
                              ->m_maxPassthroughOffSyncDuration;
      const double limit = std::max(0.0, (gate - 3.0) * errorScale - band);
      const double target = std::clamp(error, -limit, limit);
      const bool first = !stream->m_resumeSyncTargetValid;
      // P5-97: past the limit is no alignment the viewer watched (a clock that ran on a dark
      // link while the player did not know yet); a resume landing there keeps it for the rest
      // of the stream, under the correction gate
      if (!first && std::abs(error) > limit)
      {
        if (std::abs(error - stream->m_resumeSyncTargetRefused) > 2.0)
          CLog::Log(LOGDEBUG,
                    "ActiveAE::SyncStream - sync park update {:f} ms past the limit {:f}: kept "
                    "{:f} ms",
                    error, limit, stream->m_resumeSyncTarget);
        stream->m_resumeSyncTargetRefused = error;
      }
      else if (first && std::abs(error) > limit)
      {
        // P5-97: no first park from a fault measurement; a resume before a settled one lands
        // toward zero
        CLog::Log(LOGDEBUG,
                  "ActiveAE::SyncStream - epoch sync park {:f} ms past the limit {:f}: not taken",
                  error, limit);
      }
      else
      {
        const bool moved = first || std::abs(target - stream->m_resumeSyncTarget) > 2.0;
        // P5-97: a jump with no settled window after it is taken back by a pause or a sink
        // reopen that follows within a second (a clock running on a dark link)
        if (!first && std::abs(target - stream->m_resumeSyncTarget) > PARK_JUMP_MS * errorScale)
        {
          stream->m_resumeSyncTargetPrev = stream->m_resumeSyncTarget;
          stream->m_resumeSyncTargetJumpAt = std::chrono::steady_clock::now();
        }
        else if (std::abs(target - stream->m_resumeSyncTarget) <= 2.0)
          stream->m_resumeSyncTargetJumpAt = {};
        stream->m_resumeSyncTarget = target;
        stream->m_resumeSyncTargetValid = true;
        if (moved)
          CLog::Log(LOGDEBUG, "ActiveAE::SyncStream - {} sync park {:f} ms (limit {:f})",
                    first ? "epoch" : "updated", error, limit);
      }
    }
  }
  else if (newerror && stream->m_syncState == CAESyncInfo::AESyncState::SYNC_MUTE &&
           m_mode == MODE_RAW && stream->m_mutePhaseWindows < 30 &&
           stream->m_pClock->IsClockPhasePending())
  {
    // The video renderer was just reset (a display reset reconfigures it at
    // the audio start) and has not published the display phase that the
    // clock carries: a landing now would miss it for the rest of playback.
    // Wait for the first playing frame, for at most three seconds.
    stream->m_mutePhaseWindows++;
    stream->m_muteWindows = 0;
    CLog::Log(LOGDEBUG, "ActiveAE::SyncStream - muted, waiting for the video clock phase ({})",
              stream->m_mutePhaseWindows);
  }
  else if (newerror && stream->m_syncState == CAESyncInfo::AESyncState::SYNC_MUTE &&
           m_mode == MODE_RAW && stream->m_muteWindows < 9 &&
           (stream->m_muteWindows == 0 || stream->m_syncError.LastWindowEmpty() ||
            std::abs(stream->m_pClock->GetClockPhase() - stream->m_muteLastPhase) > 0.5 ||
            std::abs(error - stream->m_muteLastError) >
                stream->m_format.m_streamInfo.GetDuration() * errorScale * 0.5 + 1.0))
  {
    // A passthrough walk has no actuator once INSYNC, so it must start from
    // where the error IS, not from a window average taken while the sink queue
    // was still filling (the average lags a moving measurement and the walk
    // lands off by that lag). Stay muted until two consecutive windows agree
    // to within the walk's own resolution, for at most a second.
    // The clock's display phase must also be the same at both windows' ends:
    // a window the renderer published a new phase into averages the old and
    // the new clock, and the walk would land off by part of the step.
    stream->m_muteWindows++;
    stream->m_muteLastPhase = stream->m_pClock->GetClockPhase();
    // a window without samples (stalled sink) reads 0.0: not a measurement
    if (!stream->m_syncError.LastWindowEmpty())
      stream->m_muteLastError = error;
    CLog::Log(LOGDEBUG, "ActiveAE::SyncStream - muted window {} error {:f}, waiting to settle",
              stream->m_muteWindows, error);
  }
  else if (newerror && stream->m_syncState == CAESyncInfo::AESyncState::SYNC_MUTE)
  {
    stream->m_syncState = CAESyncInfo::AESyncState::SYNC_ADJUST;
    stream->m_lastSyncError = error;
    CLog::Log(LOGDEBUG, "ActiveAE::SyncStream - average error of {:f}, start adjusting", error);
  }

  if (stream->m_syncState == CAESyncInfo::AESyncState::SYNC_MUTE)
  {
    CSampleBuffer *buf = stream->m_processingBuffers->m_outputSamples.front();
    if (m_mode == MODE_RAW)
    {
      // Each muted frame must pause for exactly its own duration, or the audio
      // really drifts against the clock while muted and the settle wait sees a
      // ramp it cannot settle on. A pause is whole ms: carry the fraction (a
      // DTS-HD frame is 10.67 ms, so its pauses alternate 10 and 11 ms).
      const double pause =
          stream->m_processingBuffers->m_inputFormat.m_streamInfo.GetDuration() +
          stream->m_mutePauseCarry;
      buf->pkt->nb_samples = 0;
      buf->pkt->pause_burst_ms = static_cast<int>(pause);
      stream->m_mutePauseCarry = pause - buf->pkt->pause_burst_ms;
    }
    else
    {
      for(int i=0; i<buf->pkt->planes; i++)
      {
        memset(buf->pkt->data[i], 0, buf->pkt->linesize);
      }
    }
  }
  else if (stream->m_syncState == CAESyncInfo::AESyncState::SYNC_ADJUST)
  {
    if (error > 0)
    {
      ret = m_silenceBuffers->GetFreeBuffer();
      if (ret)
      {
        ret->pkt->nb_samples = 0;
        ret->pkt->pause_burst_ms = 0;
        int framesToDelay = error / 1000 * ret->pkt->config.sample_rate;
        if (framesToDelay > ret->pkt->max_nb_samples)
          framesToDelay = ret->pkt->max_nb_samples;
        if (m_mode == MODE_TRANSCODE)
        {
          if (framesToDelay > (int) (m_encoderFormat.m_frames / 2))
            framesToDelay = m_encoderFormat.m_frames;
          else
            framesToDelay = 0;
        }
        ret->pkt->nb_samples = framesToDelay;
        if (m_mode == MODE_RAW)
        {
          ret->pkt->nb_samples = 0;
          // `error` is in the measurement's scaled unit; the pause is real time
          ret->pkt->pause_burst_ms = error / errorScale;
          if (ret->pkt->pause_burst_ms > stream->m_format.m_streamInfo.GetDuration())
            ret->pkt->pause_burst_ms = stream->m_format.m_streamInfo.GetDuration();

          stream->m_syncError.Correction(-ret->pkt->pause_burst_ms * errorScale);
          error -= ret->pkt->pause_burst_ms * errorScale;
          // restart the window: samples measured before this correction
          // cannot show it yet
          stream->m_syncError.SetErrorInterval();
        }
        else
        {
          stream->m_syncError.Correction(-framesToDelay * 1000.0 / ret->pkt->config.sample_rate *
                                          errorScale);
          error -= framesToDelay*1000/ret->pkt->config.sample_rate;
          for(int i=0; i<ret->pkt->planes; i++)
          {
            memset(ret->pkt->data[i], 0, ret->pkt->linesize);
          }
        }
        CLog::Log(LOGDEBUG, LOGAUDIO, "ActiveAE::SyncStream - delay frames:{:d} error {:.0f}ms", framesToDelay, error);

        if ((ret->pkt->nb_samples == 0) && (ret->pkt->pause_burst_ms == 0))
        {
          ret->Return();
          ret = nullptr;
        }
      }
      else
      {
        // Every silence buffer is queued in the sink. Returning null here
        // would let the caller output the stream's real audio mid-walk: the
        // listener hears audio start, then cut when the walk resumes. The
        // pool is sized in frames (500ms / 20ms = 25 for TrueHD) and a resume
        // walk needs more than that. Hold the stream instead; the sink's
        // RETURNSAMPLE wakes the engine and the walk continues.
        stream->m_syncWaitSilence = true;
        if (!wasWaitingSilence)
          CLog::Log(LOGDEBUG,
                    "ActiveAE::SyncStream - silence pool empty at error {:.0f}ms, holding audio",
                    error);
      }
    }
    else
    {
      CSampleBuffer *buf = stream->m_processingBuffers->m_outputSamples.front();
      int framesToSkip = -error / 1000 * buf->pkt->config.sample_rate;
      if (framesToSkip > buf->pkt->nb_samples)
        framesToSkip = buf->pkt->nb_samples;
      if (m_mode == MODE_TRANSCODE)
      {
        if (framesToSkip > (int) (m_encoderFormat.m_frames / 2))
          framesToSkip = buf->pkt->nb_samples;
        else
          framesToSkip = 0;
      }
      if (m_mode == MODE_RAW)
      {
        // Skip whenever the error is below the landing band, even by less
        // than half a frame: the burst arm then inserts the sub-frame
        // remainder, so the walk lands on its aim instead of up to half a
        // frame short.
        const double frameError = stream->m_format.m_streamInfo.GetDuration() * errorScale;
        if (-error >= RAW_LANDING_BAND)
        {
          stream->m_syncError.Correction(frameError);
          error += frameError;
          // a pad still owed before the frame goes first
          const double frameMs = stream->m_format.m_streamInfo.GetDuration();
          if (frameMs > 0.0 && buf->padMs >= frameMs &&
              !(buf->landNs &&
                stream->m_syncState == CAESyncInfo::AESyncState::SYNC_SCHEDULED) &&
              aml_presentation_validated())
          {
            if (!stream->m_padSplit && buf->padMs > 100)
            {
              stream->m_padSplit = true;
              stream->m_padSplitBursts = 0;
              stream->m_padSplitSkips = 0;
              stream->m_padSplitMs = buf->padMs;
            }
            if (stream->m_padSplit)
              stream->m_padSplitSkips++;
            buf->padMs -= frameMs;
          }
          else
            buf->pkt->nb_samples = 0;
          stream->m_syncError.SetErrorInterval();
        }
      }
      else
      {
        int bytesToSkip = framesToSkip * buf->pkt->bytes_per_sample *
                                  buf->pkt->config.channels / buf->pkt->planes;
        for (int i=0; i<buf->pkt->planes; i++)
        {
          memmove(buf->pkt->data[i], buf->pkt->data[i]+bytesToSkip, buf->pkt->linesize - bytesToSkip);
        }
        buf->pkt->nb_samples -= framesToSkip;
        stream->m_syncError.Correction((double)framesToSkip * 1000 / buf->pkt->config.sample_rate *
                                       errorScale);
        error += (double)framesToSkip * 1000 / buf->pkt->config.sample_rate;
      }
      CLog::Log(LOGDEBUG, LOGAUDIO, "ActiveAE::SyncStream - skip frames:{:d} error {:.0f}ms", framesToSkip, error);
    }

    // Upstream accepts any landing under a flat 30ms. A passthrough stream has
    // no actuator once INSYNC, so whatever the walk leaves is permanent: land
    // on the aim. The burst arm inserts sub-frame pauses (whole ms) and the
    // skip arm turns any negative residual into a positive one it can take,
    // so both arms converge to under one real ms.
    // (A codec reporting no frame duration has no arm that can move it: keep
    // upstream's band there.)
    const double acceptError =
        (m_mode == MODE_RAW && stream->m_format.m_streamInfo.GetDuration() > 0.0)
            ? RAW_LANDING_BAND
            : 30.0;

    if (fabs(error) < acceptError)
    {
      if (stream->m_lastSyncError > threshold * 2)
      {
        stream->m_syncState = CAESyncInfo::AESyncState::SYNC_MUTE;
        stream->m_muteWindows = 0;
        stream->m_mutePhaseWindows = 0;
        stream->m_syncError.Flush(100ms);
        CLog::Log(LOGDEBUG, "ActiveAE::SyncStream - average error {:f}, last average error: {:f}",
                  error, stream->m_lastSyncError);
        stream->m_lastSyncError = error;
      }
      else
      {
        stream->m_syncState = CAESyncInfo::AESyncState::SYNC_INSYNC;
        if (stream->m_useResumeSyncTarget)
        {
          CLog::Log(LOGDEBUG,
                    "ActiveAE::SyncStream - resume landed {:f} ms from the pre-pause park of "
                    "{:f} ms",
                    error, stream->m_resumeSyncTarget);
          // Keep the target armed: the walk above measured against a refilling
          // sink, so this landing is provisional until the first settled
          // INSYNC measurement confirms it (see the confirmation block above).
          // Deliberately do NOT fold the landing residual into the target:
          // re-snapshotting the achieved park would integrate the one-sided
          // landing residual across pause cycles and ratchet the absolute park
          // into the player's 50ms correction gate. The target stays anchored
          // to this epoch's first landing; residuals stay centered on it.
        }
        // A resume landing gets a 4s first measurement window: the sink-reopen
        // transient takes ~2-3s to settle (measured 2026-08-20: the absolute
        // park read +12.2 at 1s, +29.0 at 2s, steady +28.6 from 2.5s), so a 1s
        // confirmation samples mid-transient, reads in-band, and wrongly
        // clears the flag. Ordinary landings keep the 1s cadence.
        stream->m_syncError.Flush(
            stream->m_useResumeSyncTarget || stream->m_captureAfterSinkReopen ? 4000ms : 1000ms);
        stream->m_resampleIntegral = 0;
        stream->m_processingBuffers->SetRR(1.0, m_settings.atempoThreshold);
        CLog::Log(LOGDEBUG, "ActiveAE::SyncStream - average error {:f} below threshold of {:f}",
                  error, acceptError);
      }
    }

    return ret;
  }

  if (!newerror || stream->m_syncState != CAESyncInfo::AESyncState::SYNC_INSYNC)
    return ret;

  if (stream->m_resampleMode)
  {
    if (stream->m_processingBuffers)
    {
      stream->m_processingBuffers->SetRR(stream->CalcResampleRatio(error), m_settings.atempoThreshold);
    }
  }
  else if (stream->m_processingBuffers)
  {
    stream->m_processingBuffers->SetRR(1.0, m_settings.atempoThreshold);
  }

  stream->m_syncError.SetErrorInterval(stream->GetErrorInterval());

  return ret;
}

void CActiveAE::MixSounds(CSoundPacket &dstSample)
{
  if (m_sounds_playing.empty())
    return;

  float volume;
  float *out;
  float *sample_buffer;
  int max_samples = dstSample.nb_samples;

  std::list<SoundState>::iterator it;
  for (it = m_sounds_playing.begin(); it != m_sounds_playing.end(); )
  {
    if (!it->sound->IsConverted())
      ResampleSound(it->sound);
    int available_samples = it->sound->GetSound(false)->nb_samples - it->samples_played;
    int mix_samples = std::min(max_samples, available_samples);
    int start = it->samples_played *
                av_get_bytes_per_sample(it->sound->GetSound(false)->config.fmt) *
                it->sound->GetSound(false)->config.channels /
                it->sound->GetSound(false)->planes;

    for(int j=0; j<dstSample.planes; j++)
    {
      volume = it->sound->GetVolume();
      out = (float*)dstSample.data[j];
      sample_buffer = (float*)(it->sound->GetSound(false)->data[j]+start);
      int nb_floats = mix_samples * dstSample.config.channels / dstSample.planes;
#if defined(HAVE_SSE) && defined(__SSE__)
      CAEUtil::SSEMulAddArray(out, sample_buffer, volume, nb_floats);
#else
      for (int k = 0; k < nb_floats; ++k)
        *out++ += *sample_buffer++ * volume;
#endif
    }

    it->samples_played += mix_samples;

    // no more frames, so remove it from the list
    if (it->samples_played >= it->sound->GetSound(false)->nb_samples)
    {
      it = m_sounds_playing.erase(it);
      continue;
    }
    ++it;
  }
}

void CActiveAE::Deamplify(CSoundPacket &dstSample)
{
  if (m_volumeScaled < 1.0f || m_muted)
  {
    int nb_floats = dstSample.nb_samples * dstSample.config.channels / dstSample.planes;
    float volume = m_muted ? 0.0f : m_volumeScaled;

    for(int j=0; j<dstSample.planes; j++)
    {
      float* buffer = reinterpret_cast<float*>(dstSample.data[j]);
#if defined(HAVE_SSE) && defined(__SSE__)
      CAEUtil::SSEMulArray(buffer, volume, nb_floats);
#else
      float *fbuffer = buffer;
      for (int i = 0; i < nb_floats; i++)
        *fbuffer++ *= volume;
#endif
    }
  }
}

//-----------------------------------------------------------------------------
// Configuration
//-----------------------------------------------------------------------------

void CActiveAE::LoadSettings(AEAudioFormat *format)
{
  // 5H-G1 Q-C: the AE thread and P/A read the lock-free mirror
  const auto* settings = &OUTPUT::CSettingsMirror::Get();
  int soc_id = aml_get_cpufamily_id();

  m_settings.device = settings->GetString(CSettings::SETTING_AUDIOOUTPUT_AUDIODEVICE);
  m_settings.passthroughdevice = settings->GetString(CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGHDEVICE);

  // find on NEWSTREAM the matching passthrough device by device type
  if (format != NULL && (soc_id >= AML_S5 || soc_id == AML_T7))
  {
    std::string device(m_settings.passthroughdevice);
    if (SupportsFormat(*format, &device))
    {
      if (device != m_settings.passthroughdevice)
      {
        CLog::LogF(LOGINFO, "Change temporary passthrough output device because of Amlogic SoC '{}', stream type: {:d}",
           aml_get_cpufamily_name(), format->m_streamInfo.m_type);
        m_settings.passthroughdevice = device;
      }
    }
  }

  m_settings.config = settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CONFIG);
  m_settings.channels = (m_sink.GetDeviceType(m_settings.device) == AE_DEVTYPE_IEC958) ? AE_CH_LAYOUT_2_0 : settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CHANNELS);
  m_settings.samplerate = settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_SAMPLERATE);

  m_settings.stereoupmix = IsSettingVisible(CSettings::SETTING_AUDIOOUTPUT_STEREOUPMIX) ? settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_STEREOUPMIX) : false;
  m_settings.normalizelevels = !settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_MAINTAINORIGINALVOLUME);
  m_settings.guisoundmode = settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_GUISOUNDMODE);

  m_settings.passthrough = m_settings.config == AE_CONFIG_FIXED ? false : settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGH);
  if (!m_sink.HasPassthroughDevice())
    m_settings.passthrough = false;
  m_settings.ac3passthrough = settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_AC3PASSTHROUGH);
  m_settings.ac3transcode = settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_AC3TRANSCODE);
  m_settings.eac3passthrough = settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_EAC3PASSTHROUGH);
  m_settings.truehdpassthrough = settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_TRUEHDPASSTHROUGH);
  m_settings.dtspassthrough = settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_DTSPASSTHROUGH);
  m_settings.dtshdpassthrough = settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_DTSHDPASSTHROUGH);
  m_settings.usesdtscorefallback =
      settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_DTSHDCOREFALLBACK);

  m_settings.resampleQuality = static_cast<AEQuality>(settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_PROCESSQUALITY));
  m_settings.atempoThreshold = settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_ATEMPOTHRESHOLD) / 100.0;
  m_settings.streamNoise = settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_STREAMNOISE);
  m_settings.silenceTimeoutMinutes = settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_STREAMSILENCE);
  m_settings.mixSubLevel = settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_MIXSUBLEVEL) / 100.0;
  m_settings.lowLatencyMode = settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_LOWLATENCY);
}

void CActiveAE::ValidateOutputDevices(bool saveChanges)
{
  std::string device = m_sink.ValidateOuputDevice(m_settings.device, false);

  if (!device.empty() && device != m_settings.device)
  {
    CLog::LogF(LOGWARNING, "audio output device setting has been updated from '{}' to '{}'",
               m_settings.device, device);

    const AESinkDevice oldDevice = CAESinkFactory::ParseDevice(m_settings.device);
    const AESinkDevice newDevice = CAESinkFactory::ParseDevice(device);

    m_settings.device = device;

    if (saveChanges && newDevice.IsSameDeviceAs(oldDevice))
    {
      const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
      if (settings)
      {
        settings->SetString(CSettings::SETTING_AUDIOOUTPUT_AUDIODEVICE, m_settings.device);
        settings->Save();
        CLog::LogF(LOGDEBUG, "the change of the audio output device setting has been saved");
      }
    }
  }

  device = m_sink.ValidateOuputDevice(m_settings.passthroughdevice, true);

  if (!device.empty() && device != m_settings.passthroughdevice)
  {
    CLog::LogF(LOGWARNING, "passthrough output device setting has been updated from '{}' to '{}'",
               m_settings.passthroughdevice, device);

    const AESinkDevice oldDevice = CAESinkFactory::ParseDevice(m_settings.passthroughdevice);
    const AESinkDevice newDevice = CAESinkFactory::ParseDevice(device);

    m_settings.passthroughdevice = device;

    if (saveChanges && newDevice.IsSameDeviceAs(oldDevice))
    {
      const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
      if (settings)
      {
        settings->SetString(CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGHDEVICE,
                            m_settings.passthroughdevice);
        settings->Save();
        CLog::LogF(LOGDEBUG, "the change of the passthrough output device setting has been saved");
      }
    }
  }
}

void CActiveAE::LogIgnoredInDisplayLost(const char* type)
{
  // a burst of device events in one window is logged once past the first few
  if (++m_extLostIgnored <= 3)
    CLog::Log(LOGINFO, "CActiveAE - device change ignored in a kept display-lost window ({})",
              type);
  else if (m_extLostIgnored == 4)
    CLog::Log(LOGINFO, "CActiveAE - further device changes in this display-lost window not logged");
}

void CActiveAE::RecordInDisplayLost(int signal, const char* driver)
{
  if (!m_extLostRecord)
    return;
  m_extLostChanges |= 1u << signal;
  if (driver)
    m_extLostDriver = driver;
}

void CActiveAE::ReplayAfterDisplayReset()
{
#if defined(HAS_LIBAMCODEC)
  if (!std::exchange(m_extLostRecord, false))
    return;
  const unsigned int changes = std::exchange(m_extLostChanges, 0);
  if (!changes)
    return;
  const auto now = DeviceSnapshot();
  const std::string::size_type split = m_extLostSnapshot.find('\x1f');
  const std::string cardsAtLoss = m_extLostSnapshot.substr(0, split);
  const std::string capsAtLoss =
      split == std::string::npos ? std::string() : m_extLostSnapshot.substr(split + 1);
  const bool known = !Blank(capsAtLoss) && !Blank(now.second);
  const bool cards = now.first != cardsAtLoss;
  const bool eld = known && now.second != capsAtLoss;
  const auto has = [changes](int signal) { return (changes & (1u << signal)) != 0; };
  const std::string kinds =
      fmt::format("{}{}{}", has(CActiveAEControlProtocol::DEVICECHANGE) ? " DEVICECHANGE" : "",
                  has(CActiveAEControlProtocol::DEVICECOUNTCHANGE) ? " DEVICECOUNTCHANGE" : "",
                  has(CActiveAEControlProtocol::DEFAULTDEVICECHANGE) ? " DEFAULTDEVICECHANGE"
                                                                     : "");
  // an unread audio block (hdmitx renegotiating) is no evidence of a change: dropped, as today
  if (!cards && !eld)
  {
    CLog::Log(LOGINFO, "CActiveAE - LEDGER device change after the reset not replayed:{} ({})",
              kinds, known ? "device list and ELD unchanged" : "ELD unread, device list unchanged");
    return;
  }
  CLog::Log(LOGINFO, "CActiveAE - LEDGER device change after the reset replayed:{} ({}{})", kinds,
            cards ? "device list" : "", cards && eld ? ", ELD" : eld ? "ELD" : "");
  // a full re-enumeration covers the others
  if (has(CActiveAEControlProtocol::DEVICECHANGE))
    m_controlPort.SendOutMessage(CActiveAEControlProtocol::DEVICECHANGE);
  else
  {
    if (has(CActiveAEControlProtocol::DEVICECOUNTCHANGE))
      m_controlPort.SendOutMessage(CActiveAEControlProtocol::DEVICECOUNTCHANGE,
                                   m_extLostDriver.c_str(), m_extLostDriver.length() + 1);
    if (has(CActiveAEControlProtocol::DEFAULTDEVICECHANGE))
      m_controlPort.SendOutMessage(CActiveAEControlProtocol::DEFAULTDEVICECHANGE);
  }
#endif
}

/*!
 * \brief At a gated start's display loss, close an idle sink so the film's first open
 * comes once, in the new mode. The device and the format are kept.
 */
bool CActiveAE::StartGateIdleClose()
{
  if (!m_extStartGate)
    return false;
  const bool held = m_extSessionHold && m_heldFormatValid;
  const bool close = m_streams.empty() && !held;
  CLog::Log(LOGINFO,
            "CActiveAE - start gate: display lost, streams {} session hold {} held format {}: {}",
            m_streams.size(), m_extSessionHold, m_heldFormatValid,
            close ? "IDLECLOSE sent" : "sink kept");
  if (!close)
    return false;
  // a sound still mixing would send a SAMPLE, and the closed sink reopens on it
  m_sounds_playing.clear();
  Message* reply;
  bool closed = false;
  if (m_sink.m_controlPort.SendOutMessageSync(CSinkControlProtocol::IDLECLOSE, &reply, 2s))
  {
    closed = reply->signal == CSinkControlProtocol::ACC;
    reply->Release();
  }
  if (!closed)
  {
    // the caller's unconfigure then forces the reopen as today
    CLog::Log(LOGWARNING, "CActiveAE - start gate: sink not idle-closed");
    return false;
  }
  // what the sink returned unplayed: buffered samples would stay counted in the delay
  ClearHistory();
  if (m_sinkBuffers)
    m_sinkBuffers->Flush();
  if (m_vizBuffers)
    m_vizBuffers->Flush();
  m_stats.Reset(m_sinkFormat.m_sampleRate, m_mode == MODE_PCM);
  return true;
}

void CActiveAE::HandleDeviceCountChange(const std::string& driver, bool defaultDeviceChanged)
{
  if (defaultDeviceChanged)
    CLog::LogF(LOGDEBUG, "default device change event");
  else
    CLog::LogF(LOGDEBUG, "device count change event from driver: {}", driver);

  const std::string currentDriver = m_openedDriver;
  const std::string currentDevice = m_openedDevice;

  m_sink.EnumerateSinkList(true, driver);

  const bool passthrough = m_mode == MODE_RAW;
  const std::string configuredDevice =
      passthrough ? m_settings.passthroughdevice : m_settings.device;
  const AESinkDevice configured = CAESinkFactory::ParseDevice(configuredDevice);
  const std::string validatedDevice = m_sink.ValidateOuputDevice(configuredDevice, passthrough);
  const AESinkDevice validated = CAESinkFactory::ParseDevice(validatedDevice);

  const INTERNAL::DeviceChangeDecision decision{
      m_sink.DeviceExist(currentDriver, currentDevice),
      defaultDeviceChanged,
      m_currentDeviceFollowsDefault,
      IsDefaultDevice(configured),
      !validatedDevice.empty() && IsPreferredDeviceAvailable(configured, validated),
      IsSameDevice(currentDriver, currentDevice, validated)};

  if (!INTERNAL::ShouldReconfigure(decision))
    return;

  // the reopen discards the queued audio as a DEVICECHANGE does
  UnconfigureSink();
  RestartSyncForSinkReopen(true);
  LoadSettings();
  ValidateOutputDevices(false);
  m_extErrorRetries = 0;
  m_extError = false;
  Configure();
  if (!m_extError)
  {
    m_state = AE_TOP_CONFIGURED_PLAY;
    m_extTimeout = 0ms;
  }
  else
  {
    m_state = AE_TOP_ERROR;
    m_extTimeout = 500ms;
  }
}

void CActiveAE::Start()
{
  Create();
  Message *reply;
  if (m_controlPort.SendOutMessageSync(CActiveAEControlProtocol::INIT, &reply, 10s))
  {
    bool success = reply->signal == CActiveAEControlProtocol::ACC;
    reply->Release();
    if (!success)
    {
      CLog::Log(LOGERROR, "ActiveAE::{} - returned error", __FUNCTION__);
    }
  }
  else
  {
    CLog::Log(LOGERROR, "ActiveAE::{} - failed to init", __FUNCTION__);
  }

  m_inMsgEvent.Reset();
}

void CActiveAE::EnumerateOutputDevices(AEDeviceList &devices, bool passthrough)
{
  m_sink.EnumerateOutputDevices(devices, passthrough);
}

void CActiveAE::OnSettingsChange()
{
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::RECONFIGURE);
}

bool CActiveAE::SupportsFormat(AEAudioFormat &format, std::string *device)
{
  AEDeviceList devices;
  AEDeviceType pt_device_type =
    m_sink.GetDeviceType(OUTPUT::CSettingsMirror::Get().GetString(CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGHDEVICE));

  m_sink.EnumerateOutputDevices(devices, true);

  for (AEDeviceList::const_iterator sink = devices.begin(); sink != devices.end(); ++sink)
  {
    if (m_sink.GetDeviceType(sink->second) == pt_device_type)
    {
      if (m_sink.SupportsFormat(sink->second, format))
      {
        if (device != NULL)
          *device = static_cast<std::string>(sink->second);
        return true;
      }
    }
  }

  return false;
}

bool CActiveAE::SupportsRaw(AEAudioFormat &format)
{
  // check if passthrough is enabled
  if (!OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGH))
    return false;

  // fixed config disabled passthrough
  if (OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_AUDIOOUTPUT_CONFIG) == AE_CONFIG_FIXED)
    return false;

  // check if the format is enabled in settings
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_AC3 && !m_settings.ac3passthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTS_512 && !m_settings.dtspassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTS_1024 && !m_settings.dtspassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTS_2048 && !m_settings.dtspassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_CORE && !m_settings.dtspassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_EAC3 && !m_settings.eac3passthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD && !m_settings.truehdpassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD && !m_settings.dtshdpassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_MA && !m_settings.dtshdpassthrough)
    return false;

  if (!SupportsFormat(format))
    return false;

  return true;
}

bool CActiveAE::UsesDtsCoreFallback()
{
  return m_settings.usesdtscorefallback;
}

bool CActiveAE::SupportsSilenceTimeout()
{
  return true;
}

bool CActiveAE::HasStereoAudioChannelCount()
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const std::string device = settings->GetString(CSettings::SETTING_AUDIOOUTPUT_AUDIODEVICE);
  int numChannels = (m_sink.GetDeviceType(device) == AE_DEVTYPE_IEC958) ? AE_CH_LAYOUT_2_0 : settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CHANNELS);
  bool passthrough = settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CONFIG) == AE_CONFIG_FIXED ? false : settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGH);
  return numChannels == AE_CH_LAYOUT_2_0 && !passthrough;
}

bool CActiveAE::HasHDAudioChannelCount()
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const std::string device = settings->GetString(CSettings::SETTING_AUDIOOUTPUT_AUDIODEVICE);
  int numChannels = (m_sink.GetDeviceType(device) == AE_DEVTYPE_IEC958) ? AE_CH_LAYOUT_2_0 : settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CHANNELS);
  return numChannels > AE_CH_LAYOUT_5_1;
}

bool CActiveAE::SupportsQualityLevel(enum AEQuality level)
{
  if (level == AE_QUALITY_LOW || level == AE_QUALITY_MID || level == AE_QUALITY_HIGH)
    return true;

  return false;
}

bool CActiveAE::IsSettingVisible(const std::string &settingId)
{
  if (settingId == CSettings::SETTING_AUDIOOUTPUT_SAMPLERATE)
  {
    // 5H-G1 Q-C: the AE thread and P/A read the lock-free mirror
    const auto* settings = &OUTPUT::CSettingsMirror::Get();
    if (m_sink.GetDeviceType(settings->GetString(CSettings::SETTING_AUDIOOUTPUT_AUDIODEVICE)) == AE_DEVTYPE_IEC958)
      return true;
    if (settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CONFIG) == AE_CONFIG_FIXED)
      return true;
  }
  else if (settingId == CSettings::SETTING_AUDIOOUTPUT_CHANNELS)
  {
    if (m_sink.GetDeviceType(OUTPUT::CSettingsMirror::Get().GetString(CSettings::SETTING_AUDIOOUTPUT_AUDIODEVICE)) != AE_DEVTYPE_IEC958)
      return true;
  }
  else if (settingId == CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGH)
  {
    if (m_sink.HasPassthroughDevice() && OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_AUDIOOUTPUT_CONFIG) != AE_CONFIG_FIXED)
      return true;
  }
  else if (settingId == CSettings::SETTING_AUDIOOUTPUT_DTSPASSTHROUGH)
  {
    AEAudioFormat format;
    format.m_dataFormat = AE_FMT_RAW;
    format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTS_512;
    format.m_sampleRate = 48000;
    // 5H-G1 Q-C: the AE thread and P/A read the lock-free mirror
    const auto* settings = &OUTPUT::CSettingsMirror::Get();
    if (SupportsFormat(format) &&
        settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CONFIG) != AE_CONFIG_FIXED)
      return true;
  }
  else if (settingId == CSettings::SETTING_AUDIOOUTPUT_TRUEHDPASSTHROUGH)
  {
    AEAudioFormat format;
    format.m_dataFormat = AE_FMT_RAW;
    format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_TRUEHD;
    format.m_streamInfo.m_sampleRate = 192000;
    // 5H-G1 Q-C: the AE thread and P/A read the lock-free mirror
    const auto* settings = &OUTPUT::CSettingsMirror::Get();
    if (SupportsFormat(format) &&
        settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CONFIG) != AE_CONFIG_FIXED)
      return true;
  }
  else if (settingId == CSettings::SETTING_AUDIOOUTPUT_DTSHDPASSTHROUGH)
  {
    AEAudioFormat format;
    format.m_dataFormat = AE_FMT_RAW;
    format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD;
    // 5H-G1 Q-C: the AE thread and P/A read the lock-free mirror
    const auto* settings = &OUTPUT::CSettingsMirror::Get();
    if (SupportsFormat(format) &&
        settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CONFIG) != AE_CONFIG_FIXED)
      return true;
  }
  else if (settingId == CSettings::SETTING_AUDIOOUTPUT_EAC3PASSTHROUGH)
  {
    AEAudioFormat format;
    format.m_dataFormat = AE_FMT_RAW;
    format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_EAC3;
    format.m_streamInfo.m_sampleRate = 48000; // the sink check uses 4x this rate (issue 36)
    // 5H-G1 Q-C: the AE thread and P/A read the lock-free mirror
    const auto* settings = &OUTPUT::CSettingsMirror::Get();
    if (SupportsFormat(format) &&
        settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CONFIG) != AE_CONFIG_FIXED)
      return true;
  }
  else if (settingId == CSettings::SETTING_AUDIOOUTPUT_STEREOUPMIX)
  {
    if (m_sink.HasPassthroughDevice() ||
        OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_AUDIOOUTPUT_CHANNELS) > AE_CH_LAYOUT_2_0)
    return true;
  }
  else if (settingId == CSettings::SETTING_AUDIOOUTPUT_AC3TRANSCODE)
  {
    // 5H-G1 Q-C: the AE thread and P/A read the lock-free mirror
    const auto* settings = &OUTPUT::CSettingsMirror::Get();
    if (m_sink.HasPassthroughDevice() &&
        settings->GetBool(CSettings::SETTING_AUDIOOUTPUT_AC3PASSTHROUGH) &&
        settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CONFIG) != AE_CONFIG_FIXED &&
        (settings->GetInt(CSettings::SETTING_AUDIOOUTPUT_CHANNELS) <= AE_CH_LAYOUT_2_0 || m_sink.GetDeviceType(settings->GetString(CSettings::SETTING_AUDIOOUTPUT_AUDIODEVICE)) == AE_DEVTYPE_IEC958))
      return true;
  }
  return false;
}

void CActiveAE::Shutdown()
{
  Dispose();
}

bool CActiveAE::Suspend()
{
  return m_controlPort.SendOutMessage(CActiveAEControlProtocol::SUSPEND);
}

bool CActiveAE::Resume()
{
  Message *reply;
  if (m_controlPort.SendOutMessageSync(CActiveAEControlProtocol::INIT, &reply, 5s))
  {
    bool success = reply->signal == CActiveAEControlProtocol::ACC;
    reply->Release();
    if (!success)
    {
      CLog::Log(LOGERROR, "ActiveAE::{} - returned error", __FUNCTION__);
      return false;
    }
  }
  else
  {
    CLog::Log(LOGERROR, "ActiveAE::{} - failed to init", __FUNCTION__);
    return false;
  }

  m_inMsgEvent.Reset();
  return true;
}

bool CActiveAE::IsSuspended()
{
  return m_stats.IsSuspended();
}

bool CActiveAE::YieldDevice()
{
  return SendYieldDevice(true);
}

bool CActiveAE::ReclaimDevice()
{
  return SendYieldDevice(false);
}

bool CActiveAE::SendYieldDevice(bool yield)
{
  Message* reply = nullptr;
  if (!m_controlPort.SendOutMessageSync(CActiveAEControlProtocol::YIELDDEVICE, &reply, 2s, &yield,
                                        sizeof(bool)))
  {
    CLog::LogF(LOGERROR, "timed out");
    return false;
  }

  const bool success = reply->signal == CActiveAEControlProtocol::ACC;
  reply->Release();
  return success;
}

float CActiveAE::GetVolume()
{
  return m_aeVolume;
}

void CActiveAE::SetVolume(const float volume)
{
  m_aeVolume = std::max( 0.0f, std::min(1.0f, volume));
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::VOLUME, &m_aeVolume, sizeof(float));
}

void CActiveAE::SetMute(const bool enabled)
{
  m_aeMuted = enabled;
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::MUTE, &m_aeMuted, sizeof(bool));
}

bool CActiveAE::IsMuted()
{
  return m_aeMuted;
}

void CActiveAE::KeepConfiguration(unsigned int millis)
{
  unsigned int timeMs = millis;
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::KEEPCONFIG, &timeMs, sizeof(unsigned int));
}

void CActiveAE::SetSessionHold(bool hold)
{
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::SESSIONHOLD, &hold, sizeof(bool));
}

void CActiveAE::SetStartGate(bool gated)
{
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::STARTGATE, &gated, sizeof(bool));
}

void CActiveAE::DeviceChange()
{
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::DEVICECHANGE);
}

void CActiveAE::DefaultDeviceChange()
{
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::DEFAULTDEVICECHANGE);
}

void CActiveAE::DeviceCountChange(const std::string& driver)
{
  const char* name = driver.c_str();
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::DEVICECOUNTCHANGE, name,
                               driver.length() + 1);
}

bool CActiveAE::GetCurrentSinkFormat(AEAudioFormat &SinkFormat)
{
  SinkFormat = m_stats.GetCurrentSinkFormat();
  return true;
}

void CActiveAE::OnLostDisplay()
{
  Message *reply;
  if (m_controlPort.SendOutMessageSync(CActiveAEControlProtocol::DISPLAYLOST, &reply, 5s))
  {
    bool success = reply->signal == CActiveAEControlProtocol::ACC;
    reply->Release();
    if (!success)
    {
      CLog::Log(LOGERROR, "ActiveAE::{} - returned error", __FUNCTION__);
    }
  }
  else
  {
    CLog::Log(LOGERROR, "ActiveAE::{} - timed out", __FUNCTION__);
  }
}

void CActiveAE::OnResetDisplay()
{
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::DISPLAYRESET);
}

void CActiveAE::OnAppFocusChange(bool focus)
{
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::APPFOCUSED, &focus, sizeof(focus));
}

//-----------------------------------------------------------------------------
// Utils
//-----------------------------------------------------------------------------

uint8_t **CActiveAE::AllocSoundSample(SampleConfig &config, int &samples, int &bytes_per_sample, int &planes, int &linesize)
{
  uint8_t **buffer;
  planes = av_sample_fmt_is_planar(config.fmt) ? config.channels : 1;
  buffer = new uint8_t*[planes];

  // align buffer to 16 in order to be compatible with sse in CAEConvert
  av_samples_alloc(buffer, &linesize, config.channels,
                                 samples, config.fmt, 16);
  bytes_per_sample = av_get_bytes_per_sample(config.fmt);
  return buffer;
}

void CActiveAE::FreeSoundSample(uint8_t **data)
{
  av_freep(data);
  delete [] data;
}

bool CActiveAE::CompareFormat(const AEAudioFormat& lhs, const AEAudioFormat& rhs)
{
  if (lhs.m_channelLayout != rhs.m_channelLayout ||
      lhs.m_dataFormat != rhs.m_dataFormat ||
      lhs.m_sampleRate != rhs.m_sampleRate)
    return false;
  else if (lhs.m_dataFormat == AE_FMT_RAW && rhs.m_dataFormat == AE_FMT_RAW &&
           (lhs.m_streamInfo.m_type != rhs.m_streamInfo.m_type ||
            // a DTS core size change keeps the type but not the burst period
            lhs.m_streamInfo.m_dtsFrameSamples != rhs.m_streamInfo.m_dtsFrameSamples))
    return false;
  else
    return true;
}

//-----------------------------------------------------------------------------
// GUI Sounds
//-----------------------------------------------------------------------------

/**
 * load sound from an audio file and store original format
 * register the sound in ActiveAE
 * later when the engine is idle it will convert the sound to sink format
 */

IAE::SoundPtr CActiveAE::MakeSound(const std::string& file)
{
  AVFormatContext *fmt_ctx = nullptr;
  AVCodecContext *dec_ctx = nullptr;
  AVIOContext *io_ctx;
  const AVInputFormat* io_fmt = nullptr;
  const AVCodec* dec = nullptr;
  SampleConfig config{};

  // No custom deleter until sound is registered
  auto sound = std::make_unique<CActiveAESound>(file, this);
  if (!sound->Prepare())
  {
    return nullptr;
  }
  int fileSize = sound->GetFileSize();

  int bufferSize = 4096;
  int blockSize = sound->GetChunkSize();
  if (blockSize > 1)
    bufferSize = blockSize;

  fmt_ctx = avformat_alloc_context();
  unsigned char* buffer = (unsigned char*)av_malloc(bufferSize);
  io_ctx = avio_alloc_context(buffer, bufferSize, 0, sound.get(), CActiveAESound::Read, NULL,
                              CActiveAESound::Seek);

  io_ctx->max_packet_size = bufferSize;

  if (!sound->IsSeekPossible())
  {
    io_ctx->seekable = 0;
    io_ctx->max_packet_size = 0;
  }

  fmt_ctx->pb = io_ctx;

  av_probe_input_buffer(io_ctx, &io_fmt, file.c_str(), nullptr, 0, 0);
  if (!io_fmt)
  {
    avformat_close_input(&fmt_ctx);
    if (io_ctx)
    {
      av_freep(&io_ctx->buffer);
      av_freep(&io_ctx);
    }
    return nullptr;
  }

  // find decoder
  if (avformat_open_input(&fmt_ctx, file.c_str(), nullptr, nullptr) == 0)
  {
    fmt_ctx->flags |= AVFMT_FLAG_NOPARSE;
    if (avformat_find_stream_info(fmt_ctx, nullptr) >= 0)
    {
      AVCodecID codecId = fmt_ctx->streams[0]->codecpar->codec_id;
      dec = avcodec_find_decoder(codecId);
      config.sample_rate = fmt_ctx->streams[0]->codecpar->sample_rate;
      config.channels = fmt_ctx->streams[0]->codecpar->ch_layout.nb_channels;
      config.channel_layout = fmt_ctx->streams[0]->codecpar->ch_layout.u.mask;
    }
  }
  if (dec == nullptr)
  {
    avformat_close_input(&fmt_ctx);
    if (io_ctx)
    {
      av_freep(&io_ctx->buffer);
      av_freep(&io_ctx);
    }
    return nullptr;
  }

  dec_ctx = avcodec_alloc_context3(dec);
  dec_ctx->sample_rate = config.sample_rate;
  AVChannelLayout layout = {};
  if (!config.channel_layout)
    av_channel_layout_default(&layout, config.channels);
  else
    av_channel_layout_from_mask(&layout, config.channel_layout);
  config.channel_layout = layout.u.mask;
  av_channel_layout_copy(&dec_ctx->ch_layout, &layout);
  av_channel_layout_uninit(&layout);

  AVPacket* avpkt = av_packet_alloc();
  if (!avpkt)
    CLog::Log(LOGERROR, "CActiveAE::{} - av_packet_alloc failed: {}", __FUNCTION__,
              strerror(errno));

  AVFrame* decoded_frame = av_frame_alloc();
  if (!decoded_frame)
    CLog::Log(LOGERROR, "CActiveAE::{} - av_frame_alloc failed: {}", __FUNCTION__, strerror(errno));

  bool error = false;

  if (avpkt && decoded_frame && avcodec_open2(dec_ctx, dec, nullptr) >= 0)
  {
    bool init = false;

    // decode until eof
    int ret;
    while (av_read_frame(fmt_ctx, avpkt) >= 0 && !error)
    {
      ret = avcodec_send_packet(dec_ctx, avpkt);
      if (ret < 0)
      {
        error = true;
        break;
      }

      while ((ret = avcodec_receive_frame(dec_ctx, decoded_frame)) == 0)
      {
        if (!init)
        {
          int samples = fileSize / av_get_bytes_per_sample(dec_ctx->sample_fmt) / config.channels;
          config.fmt = dec_ctx->sample_fmt;
          config.bits_per_sample = dec_ctx->bits_per_coded_sample;
          sound->InitSound(true, config, samples);
          init = true;
        }
        sound->StoreSound(true, decoded_frame->extended_data,
                          decoded_frame->nb_samples, decoded_frame->linesize[0]);
      }
      av_packet_unref(avpkt);

      if (ret < 0 && ret != AVERROR(EAGAIN))
      {
        error = true;
        break;
      }
    }
    ret = avcodec_send_packet(dec_ctx, nullptr);
    while ((ret = avcodec_receive_frame(dec_ctx, decoded_frame)) != AVERROR_EOF)
    {
      if (ret == 0)
      {
        sound->StoreSound(true, decoded_frame->extended_data,
                          decoded_frame->nb_samples, decoded_frame->linesize[0]);
      }
      else
      {
        error = true;
        break;
      }
    }
  }

  av_packet_free(&avpkt);
  av_frame_free(&decoded_frame);
  av_channel_layout_uninit(&dec_ctx->ch_layout);
  avcodec_free_context(&dec_ctx);
  avformat_close_input(&fmt_ctx);
  if (io_ctx)
  {
    av_freep(&io_ctx->buffer);
    av_freep(&io_ctx);
  }

  if (error)
  {
    return nullptr;
  }

  sound->Finish();

  // register sound
  m_dataPort.SendOutMessage(CActiveAEDataProtocol::NEWSOUND, &sound, sizeof(CActiveAESound*));

  // transfer ownership to std::unique_ptr that unregisters the sound
  return {sound.release(), IAESoundDeleter(*this)};
}

void CActiveAE::FreeSound(IAESound *sound)
{
  m_dataPort.SendOutMessage(CActiveAEDataProtocol::FREESOUND, &sound, sizeof(CActiveAESound*));
}

void CActiveAE::PlaySound(CActiveAESound *sound)
{
  m_dataPort.SendOutMessage(CActiveAEDataProtocol::PLAYSOUND, &sound, sizeof(CActiveAESound*));
}

void CActiveAE::StopSound(CActiveAESound *sound)
{
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::STOPSOUND, &sound, sizeof(CActiveAESound*));
}

/**
 * resample sounds to destination format for mixing
 * destination format is either format of stream or
 * default sink format when no stream is playing
 */
void CActiveAE::ResampleSounds()
{
  if ((m_settings.guisoundmode == AE_SOUND_OFF ||
      (m_settings.guisoundmode == AE_SOUND_IDLE && !m_streams.empty())) &&
      !m_aeGUISoundForce)
    return;

  std::vector<CActiveAESound*>::iterator it;
  for (it = m_sounds.begin(); it != m_sounds.end(); ++it)
  {
    if (!(*it)->IsConverted())
    {
      ResampleSound(*it);
      // only do one sound, then yield to main loop
      break;
    }
  }
}

bool CActiveAE::ResampleSound(CActiveAESound *sound)
{
  SampleConfig orig_config, dst_config;
  uint8_t **dst_buffer;
  int dst_samples;

  if (m_mode == MODE_RAW || m_internalFormat.m_dataFormat == AE_FMT_INVALID)
    return false;

  if (!sound->GetSound(true))
    return false;

  orig_config = sound->GetSound(true)->config;

  dst_config.channel_layout = CAEUtil::GetAVChannelLayout(m_internalFormat.m_channelLayout);
  dst_config.channels = m_internalFormat.m_channelLayout.Count();
  dst_config.sample_rate = m_internalFormat.m_sampleRate;
  dst_config.fmt = CAEUtil::GetAVSampleFormat(m_internalFormat.m_dataFormat);
  dst_config.bits_per_sample = CAEUtil::DataFormatToUsedBits(m_internalFormat.m_dataFormat);
  dst_config.dither_bits = CAEUtil::DataFormatToDitherBits(m_internalFormat.m_dataFormat);

  AEChannel testChannel = sound->GetChannel();
  CAEChannelInfo outChannels;
  if (sound->GetSound(true)->config.channels == 1 && testChannel != AE_CH_NULL)
  {
    for (unsigned int out=0; out < m_internalFormat.m_channelLayout.Count(); out++)
    {
      if (m_internalFormat.m_channelLayout[out] == AE_CH_FC && testChannel != AE_CH_FC) /// To become center clear on position test ??????
        outChannels += AE_CH_FL;
      else if (m_internalFormat.m_channelLayout[out] == testChannel)
        outChannels += AE_CH_FC;
      else
        outChannels += m_internalFormat.m_channelLayout[out];
    }
  }

  std::unique_ptr<IAEResample> resampler =
      CAEResampleFactory::Create(AERESAMPLEFACTORY_QUICK_RESAMPLE);

  resampler->Init(dst_config, orig_config, false, true, M_SQRT1_2,
                  outChannels.Count() > 0 ? &outChannels : nullptr, m_settings.resampleQuality,
                  false, 0.0f);

  dst_samples = resampler->CalcDstSampleCount(sound->GetSound(true)->nb_samples,
                                              m_internalFormat.m_sampleRate,
                                              orig_config.sample_rate);

  dst_buffer = sound->InitSound(false, dst_config, dst_samples);
  if (!dst_buffer)
    return false;

  int samples = resampler->Resample(dst_buffer, dst_samples,
                                    sound->GetSound(true)->data,
                                    sound->GetSound(true)->nb_samples,
                                    1.0);

  sound->GetSound(false)->nb_samples = samples;

  sound->SetConverted(true);
  return true;
}

//-----------------------------------------------------------------------------
// Streams
//-----------------------------------------------------------------------------

IAE::StreamPtr CActiveAE::MakeStream(AEAudioFormat& audioFormat,
                                     unsigned int options,
                                     IAEClockCallback* clock)
{
  if (audioFormat.m_dataFormat <= AE_FMT_INVALID || audioFormat.m_dataFormat >= AE_FMT_MAX)
  {
    return nullptr;
  }

  if (IsSuspended())
    return NULL;

  //! @todo pass number of samples in audio packet

  AEAudioFormat format = audioFormat;
  format.m_frames = format.m_sampleRate / 10;

  if (format.m_dataFormat != AE_FMT_RAW)
  {
    format.m_frameSize = format.m_channelLayout.Count() *
                         (CAEUtil::DataFormatToBits(format.m_dataFormat) >> 3);
  }
  else
    format.m_frameSize = 1;

  MsgStreamNew msg;
  msg.format = format;
  msg.options = options;
  msg.clock = clock;

  Message *reply;
  if (m_dataPort.SendOutMessageSync(CActiveAEDataProtocol::NEWSTREAM, &reply, 10s, &msg,
                                    sizeof(MsgStreamNew)))
  {
    bool success = reply->signal == CActiveAEControlProtocol::ACC;
    if (success)
    {
      IAE::StreamPtr stream(*reinterpret_cast<CActiveAEStream**>(reply->data),
                            IAEStreamDeleter(*this));
      reply->Release();
      return stream;
    }
    reply->Release();
  }

  CLog::Log(LOGERROR, "ActiveAE::{} - could not create stream", __FUNCTION__);
  return NULL;
}

bool CActiveAE::FreeStream(IAEStream *stream, bool finish)
{
  MsgStreamFree msg;
  msg.stream = static_cast<CActiveAEStream*>(stream);
  msg.finish = finish;

  Message *reply;
  if (m_dataPort.SendOutMessageSync(CActiveAEDataProtocol::FREESTREAM, &reply, 1s, &msg,
                                    sizeof(MsgStreamFree)))
  {
    bool success = reply->signal == CActiveAEControlProtocol::ACC;
    reply->Release();
    if (success)
    {
      return true;
    }
  }
  CLog::Log(LOGERROR, "CActiveAE::FreeStream - failed");
  return false;
}

void CActiveAE::FlushStream(CActiveAEStream *stream)
{
  Message *reply;
  if (m_controlPort.SendOutMessageSync(CActiveAEControlProtocol::FLUSHSTREAM, &reply, 1s, &stream,
                                       sizeof(CActiveAEStream*)))
  {
    bool success = reply->signal == CActiveAEControlProtocol::ACC;
    reply->Release();
    if (!success)
    {
      CLog::Log(LOGERROR, "CActiveAE::FlushStream - failed");
    }
  }
}

void CActiveAE::PauseStream(CActiveAEStream *stream, bool pause)
{
  //! @todo pause sink, needs api change
  if (pause)
    m_controlPort.SendOutMessage(CActiveAEControlProtocol::PAUSESTREAM,
                                   &stream, sizeof(CActiveAEStream*));
  else
    m_controlPort.SendOutMessage(CActiveAEControlProtocol::RESUMESTREAM,
                                   &stream, sizeof(CActiveAEStream*));
}

void CActiveAE::SetStreamAmplification(CActiveAEStream *stream, float amplify)
{
  MsgStreamParameter msg;
  msg.stream = stream;
  msg.parameter.float_par = amplify;
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::STREAMAMP,
                                     &msg, sizeof(MsgStreamParameter));
}

void CActiveAE::SetStreamReplaygain(CActiveAEStream *stream, float rgain)
{
  MsgStreamParameter msg;
  msg.stream = stream;
  msg.parameter.float_par = rgain;
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::STREAMRGAIN,
                                     &msg, sizeof(MsgStreamParameter));
}

void CActiveAE::SetStreamVolume(CActiveAEStream *stream, float volume)
{
  MsgStreamParameter msg;
  msg.stream = stream;
  msg.parameter.float_par = volume;
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::STREAMVOLUME,
                                     &msg, sizeof(MsgStreamParameter));
}

void CActiveAE::SetStreamResampleRatio(CActiveAEStream *stream, double ratio)
{
  MsgStreamParameter msg;
  msg.stream = stream;
  msg.parameter.double_par = ratio;
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::STREAMRESAMPLERATIO,
                                     &msg, sizeof(MsgStreamParameter));
}

void CActiveAE::SetStreamResampleMode(CActiveAEStream *stream, int mode)
{
  MsgStreamParameter msg;
  msg.stream = stream;
  msg.parameter.int_par = mode;
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::STREAMRESAMPLEMODE,
                               &msg, sizeof(MsgStreamParameter));
}

void CActiveAE::SetStreamFFmpegInfo(CActiveAEStream *stream, int profile, enum AVMatrixEncoding matrix_encoding, enum AVAudioServiceType audio_service_type)
{
  MsgStreamFFmpegInfo msg;
  msg.stream = stream;
  msg.profile = profile;
  msg.matrix_encoding = matrix_encoding;
  msg.audio_service_type = audio_service_type;

  m_controlPort.SendOutMessage(CActiveAEControlProtocol::STREAMFFMPEGINFO, &msg, sizeof(MsgStreamFFmpegInfo));
}

void CActiveAE::SetStreamFade(CActiveAEStream *stream, float from, float target, unsigned int millis)
{
  MsgStreamFade msg;
  msg.stream = stream;
  msg.from = from;
  msg.target = target;
  msg.millis = millis;
  m_controlPort.SendOutMessage(CActiveAEControlProtocol::STREAMFADE,
                                     &msg, sizeof(MsgStreamFade));
}

void CActiveAE::RegisterAudioCallback(IAudioCallback* pCallback)
{
  std::unique_lock lock(m_vizLock);
  m_audioCallback.push_back(pCallback);
  m_vizInitialized = false;
}

void CActiveAE::UnregisterAudioCallback(IAudioCallback* pCallback)
{
  std::unique_lock lock(m_vizLock);
  auto it = std::ranges::find(m_audioCallback, pCallback);
  if (it != m_audioCallback.end())
    m_audioCallback.erase(it);
}
