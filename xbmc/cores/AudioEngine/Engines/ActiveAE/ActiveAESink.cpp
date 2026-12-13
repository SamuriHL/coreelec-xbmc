/*
 *  Copyright (C) 2010-2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "ActiveAESink.h"

#include "ActiveAE.h"
#include "cores/AudioEngine/AEResampleFactory.h"
#include "cores/AudioEngine/Sinks/AESinkNULL.h"
#include "cores/AudioEngine/Utils/AEBitstreamPacker.h"
#include "cores/AudioEngine/Utils/AEPackIEC61937.h"
#include "cores/AudioEngine/Utils/AEStreamInfo.h"
#include "cores/AudioEngine/Utils/AEUtil.h"
#include "utils/AMLUtils.h"
#include "utils/EndianSwap.h"
#include "utils/MemUtils.h"
#include <time.h>
#include "utils/PresentationTimeline.h"
#if defined(HAS_LIBAMCODEC)
#include "windowing/amlogic/GraphicsTick.h"
#endif
#include "utils/log.h"

#include <algorithm>
#include <cmath>
#include <new> // for std::bad_alloc
#include <sstream>
#include <type_traits>
#include <vector>

using namespace AE;
using namespace ActiveAE;
using namespace std::chrono_literals;

CActiveAESink::CActiveAESink(CEvent* inMsgEvent)
  : CThread("AESink"),
    m_controlPort("SinkControlPort", inMsgEvent, &m_outMsgEvent),
    m_dataPort("SinkDataPort", inMsgEvent, &m_outMsgEvent),
    m_sink(nullptr),
    m_packer(nullptr)
{
  m_inMsgEvent = inMsgEvent;
  m_stats = nullptr;
  m_volume = 0.0;
  m_streamNoise = true;
}

CActiveAESink::~CActiveAESink() = default;

void CActiveAESink::Start()
{
  if (!IsRunning())
  {
    Create();
    SetPriority(ThreadPriority::ABOVE_NORMAL);
  }
}

void CActiveAESink::Dispose()
{
  m_bStop = true;
  m_outMsgEvent.Set();
  StopThread();
  m_controlPort.Purge();
  m_dataPort.Purge();

  CloseSink();

  m_sampleOfSilence.pkt.reset();

  m_packer.reset();

  CAESinkFactory::Cleanup();
}

AEDeviceType CActiveAESink::GetDeviceType(const std::string &device)
{
  const AESinkDevice dev = CAESinkFactory::ParseDevice(device);

  std::unique_lock lock(m_sinkInfoLock);

  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    for (AEDeviceInfoList::iterator itt2 = itt->m_deviceInfoList.begin(); itt2 != itt->m_deviceInfoList.end(); ++itt2)
    {
      CAEDeviceInfo& info = *itt2;
      if (info.m_deviceName == dev.name)
        return info.m_deviceType;
    }
  }
  return AE_DEVTYPE_PCM;
}

bool CActiveAESink::HasPassthroughDevice()
{
  std::unique_lock lock(m_sinkInfoLock);

  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    for (AEDeviceInfoList::iterator itt2 = itt->m_deviceInfoList.begin(); itt2 != itt->m_deviceInfoList.end(); ++itt2)
    {
      CAEDeviceInfo& info = *itt2;
      if (info.m_deviceType != AE_DEVTYPE_PCM && !info.m_streamTypes.empty())
        return true;
    }
  }
  return false;
}

bool CActiveAESink::SupportsFormat(const std::string &device, AEAudioFormat &format)
{
  const AESinkDevice dev = CAESinkFactory::ParseDevice(device);

  std::unique_lock lock(m_sinkInfoLock);

  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    if (dev.driver == itt->m_sinkName)
    {
      for (auto itt2 = itt->m_deviceInfoList.begin(); itt2 != itt->m_deviceInfoList.end(); ++itt2)
      {
        CAEDeviceInfo& info = *itt2;
        if (info.m_deviceName == dev.name)
        {
          bool isRaw = format.m_dataFormat == AE_FMT_RAW;
          bool formatExists = false;

          // PCM sample rate
          unsigned int samplerate = format.m_sampleRate;

          if (isRaw && info.m_wantsIECPassthrough)
          {
            switch (format.m_streamInfo.m_type)
            {
              case CAEStreamInfo::STREAM_TYPE_EAC3:
                // IEC 61937 carries E-AC-3 at 4x its sample rate (as CAEBitstreamPacker::
                // GetOutputRate): 192 kHz for 48 kHz, 176.4 kHz for 44.1 kHz, 128 kHz for 32 kHz.
                // 128 kHz is not an HDMI rate, so a 32 kHz stream must decode, not be passed
                // through at a rate ALSA rounds to 96 kHz (3/4 speed, issue 36). An unknown rate
                // keeps the old 192 kHz check.
                samplerate = format.m_streamInfo.m_sampleRate ? format.m_streamInfo.m_sampleRate * 4
                                                              : 192000;
                break;

              case CAEStreamInfo::STREAM_TYPE_TRUEHD:
                if (format.m_streamInfo.m_sampleRate == 48000 || format.m_streamInfo.m_sampleRate == 96000 || format.m_streamInfo.m_sampleRate == 192000)
                  samplerate = 192000;
                else
                  samplerate = 176400;
                break;

              case CAEStreamInfo::STREAM_TYPE_DTSHD:
              case CAEStreamInfo::STREAM_TYPE_DTSHD_MA:
                samplerate = 192000;
                break;

              default:
                break;
            }
            AEDataTypeList::iterator iit3;
            iit3 = find(info.m_streamTypes.begin(), info.m_streamTypes.end(), format.m_streamInfo.m_type);
            formatExists = (iit3 != info.m_streamTypes.end());
          }
          else if (isRaw && !info.m_wantsIECPassthrough)
          {
            samplerate = 48000;
            AEDataTypeList::iterator iit3;
            iit3 = find(info.m_streamTypes.begin(), info.m_streamTypes.end(), format.m_streamInfo.m_type);
            formatExists = (iit3 != info.m_streamTypes.end());
          }
          else // PCM case
          {
            AEDataFormatList::iterator itt3;
            itt3 = find(info.m_dataFormats.begin(), info.m_dataFormats.end(), format.m_dataFormat);
            formatExists = (itt3 != info.m_dataFormats.end());
          }

          // check if samplerate is available
          if (formatExists)
          {
            AESampleRateList::iterator itt4;
            itt4 = find(info.m_sampleRates.begin(), info.m_sampleRates.end(), samplerate);
            return itt4 != info.m_sampleRates.end();
          }
          else // format is not existent
          {
            return false;
          }
        }
      }
    }
  }
  return false;
}

bool CActiveAESink::NeedIECPacking()
{
  // the null sink only handles pcm, let a raw stream be packed for it
  if (m_extReserved)
    return true;

  const AESinkDevice dev = CAESinkFactory::ParseDevice(m_device);

  std::unique_lock lock(m_sinkInfoLock);

  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    if (dev.driver == itt->m_sinkName)
    {
      for (auto itt2 = itt->m_deviceInfoList.begin(); itt2 != itt->m_deviceInfoList.end(); ++itt2)
      {
        CAEDeviceInfo& info = *itt2;
        if (info.m_deviceName == dev.name)
        {
          return info.m_wantsIECPassthrough;
        }
      }
    }
  }
  return true;
}

bool CActiveAESink::DeviceExist(std::string driver, const std::string& device)
{
  if (driver.empty() && m_sink)
    driver = m_sink->GetName();

  std::unique_lock lock(m_sinkInfoLock);

  for (const auto& itt : m_sinkInfoList)
  {
    if (itt.m_sinkName != driver)
      continue;

    for (const CAEDeviceInfo& info : itt.m_deviceInfoList)
    {
      if (info.m_deviceName == device)
        return true;
    }
  }
  return false;
}

enum SINK_STATES
{
  S_TOP = 0,                      // 0
  S_TOP_UNCONFIGURED,             // 1
  S_TOP_CONFIGURED,               // 2
  S_TOP_CONFIGURED_SUSPEND,       // 3
  S_TOP_CONFIGURED_IDLE,          // 4
  S_TOP_CONFIGURED_PLAY,          // 5
  S_TOP_CONFIGURED_SILENCE,       // 6
};

int SINK_parentStates[] = {
    -1,
    0, //TOP_UNCONFIGURED
    0, //TOP_CONFIGURED
    2, //TOP_CONFIGURED_SUSPEND
    2, //TOP_CONFIGURED_IDLE
    2, //TOP_CONFIGURED_PLAY
    2, //TOP_CONFIGURED_SILENCE
};

void CActiveAESink::StateMachine(int signal, Protocol *port, Message *msg)
{
  for (int state = m_state; ; state = SINK_parentStates[state])
  {
    switch (state)
    {
    case S_TOP: // TOP
      if (port == &m_controlPort)
      {
        switch (signal)
        {
        case CSinkControlProtocol::CONFIGURE:
          SinkConfig *data;
          data = reinterpret_cast<SinkConfig*>(msg->data);
          if (data)
          {
            m_requestedFormat = data->format;
            m_stats = data->stats;
            m_device = *(data->device);
          }
          m_extError = false;
          m_extSilenceTimer.Set(0ms);
          m_extStreaming = false;
          ReturnBuffers();
          ReleaseHeld();
          OpenSink();

          if (!m_extError)
          {
            SinkReply reply;
            reply.format = m_sinkFormat;
            reply.device = &m_device;
            //! @todo
            //! use max raw packet size, for now use max size of an IEC packed packet
            //! maxIECPpacket > maxRawPacket
            //! for raw packets frameSize is set to 1
            if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
            {
              // the constant this comment asks for, rather than a copy of what
              // it happened to be - a DTS-HD subtype 5 burst is 65536 bytes and
              // has to fit here too, not just in the packer's own buffer
              reply.format.m_frames = MAX_IEC61937_PACKET;
            }
            reply.cacheTotal = m_sink->GetCacheTotal();
            reply.latency = m_sink->GetLatency();
            reply.hasVolume = m_sink->HasVolume();
            m_state = S_TOP_CONFIGURED_IDLE;
            m_extTimeout = 10s;
            m_sinkLatency = (int64_t)(reply.latency * 1000);
            msg->Reply(CSinkControlProtocol::ACC, &reply, sizeof(SinkReply));
          }
          else
          {
            m_state = S_TOP_UNCONFIGURED;
            msg->Reply(CSinkControlProtocol::ERR);
          }
          return;

        case CSinkControlProtocol::UNCONFIGURE:
          ReturnBuffers();
          CloseSink();
          m_state = S_TOP_UNCONFIGURED;
          msg->Reply(CSinkControlProtocol::ACC);
          return;

        case CSinkControlProtocol::FLUSH:
          ReturnBuffers();
          ReleaseHeld();
          ClearShadowPins();
          msg->Reply(CSinkControlProtocol::ACC);
          return;

        case CSinkControlProtocol::HOLD:
        {
          const double fromMs = *reinterpret_cast<double*>(msg->data);
          SinkHoldReply reply{&m_handBack, 0.0};
          if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
            Hold(fromMs);
          else
            reply.cutMs = HoldPcm(fromMs);
          msg->Reply(CSinkControlProtocol::ACC, &reply, sizeof(reply));
          return;
        }

        case CSinkControlProtocol::APPFOCUSED:
          m_extAppFocused = *(bool*)msg->data;
          SetSilenceTimer();
          m_extTimeout = 0ms;
          return;

        case CSinkControlProtocol::RESERVE:
        {
          const bool reserve = *reinterpret_cast<bool*>(msg->data);
          if (reserve != m_extReserved)
          {
            m_extReserved = reserve;
            CloseSink(false);
            if (m_state == S_TOP_CONFIGURED_IDLE || m_state == S_TOP_CONFIGURED_PLAY ||
                m_state == S_TOP_CONFIGURED_SILENCE)
            {
              m_state = S_TOP_CONFIGURED_SUSPEND;
              m_extTimeout = 0ms;
            }
          }
          msg->Reply(CSinkControlProtocol::ACC);
          return;
        }

        case CSinkControlProtocol::IDLECLOSE:
          // unlike the idle TIMEOUT, from any configured state; a queued SAMPLE is
          // returned, as SUSPEND would reopen on it. ERR: not configured, nothing closed
          if (m_state == S_TOP_UNCONFIGURED)
          {
            msg->Reply(CSinkControlProtocol::ERR);
            return;
          }
          CLog::Log(LOGINFO, "CActiveAESink - idle close (state {}, sink {})", m_state,
                    m_sink ? "open" : "closed");
          ReturnBuffers();
          ReleaseHeld();
          CloseSink(false);
          m_extSilenceTimer.Set(0ms);
          m_state = S_TOP_CONFIGURED_SUSPEND;
          m_extTimeout = 0ms;
          msg->Reply(CSinkControlProtocol::ACC);
          return;

        case CSinkControlProtocol::STREAMING:
          m_extStreaming = *(bool*)msg->data;
          return;

        case CSinkControlProtocol::HOLDBURSTS:
          m_extHoldBursts = *(bool*)msg->data;
          return;

        case CSinkControlProtocol::SETSILENCETIMEOUT:
          m_silenceTimeOut = std::chrono::minutes(*reinterpret_cast<int*>(msg->data));
          return;

        case CSinkControlProtocol::SETNOISETYPE:
          m_streamNoise = *(bool*)msg->data;
          return;

        default:
          break;
        }
      }
      else if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::DRAIN:
          msg->Reply(CSinkDataProtocol::ACC);
          m_state = S_TOP_UNCONFIGURED;
          m_extTimeout = 0ms;
          return;
        default:
          break;
        }
      }
      {
        std::string portName = port == nullptr ? "timer" : port->portName;
        CLog::Log(LOGWARNING,
                  "CActiveAESink::{} - signal: {} form port: {} not handled for state: {}",
                  __FUNCTION__, signal, portName, m_state);
      }
      return;

    case S_TOP_UNCONFIGURED:
      if (port == nullptr) // timeout
      {
        switch (signal)
        {
        case CSinkControlProtocol::TIMEOUT:
          m_extTimeout = 1000ms;
          return;
        default:
          break;
        }
      }
      else if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::SAMPLE:
          CSampleBuffer *samples;
          samples = *((CSampleBuffer**)msg->data);
          // Consume in real time. In RAW the packet duration is
          // m_streamInfo.GetDuration() (ms): nb_samples counts BYTES and
          // config.sample_rate is the encoded rate, so the PCM expression would
          // sleep 1280 ms per TrueHD MAT packet instead of 20 ms - and this
          // handler is what returns buffers to the stream pool, so a 64x
          // overstatement here throttles buffer recycling by the same factor.
          // Key on m_requestedFormat: CAESinkFactory::Create mutates
          // m_sinkFormat by reference, so m_sinkFormat.m_dataFormat can read
          // S16NE while we are in RAW. Neither format is cleared by UNCONFIGURE.
          if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
            CThread::Sleep(std::chrono::milliseconds(std::max(
                1, static_cast<int>(m_requestedFormat.m_streamInfo.GetDuration()))));
          else
            CThread::Sleep(std::chrono::milliseconds(1000 * samples->pkt->nb_samples /
                                                     samples->pkt->config.sample_rate));
          msg->Reply(CSinkDataProtocol::RETURNSAMPLE, &samples, sizeof(CSampleBuffer*));
          if (samples->sinkHold)
            ReleaseBuffer(samples);
          m_extTimeout = 0ms;
          return;
        default:
          break;
        }
      }
      break;

    case S_TOP_CONFIGURED:
      if (port == &m_controlPort)
      {
        switch (signal)
        {
        case CSinkControlProtocol::STREAMING:
          // already streaming: entering SILENCE now would write a period of silence
          // between two buffers of the running audio
          if (*(bool*)msg->data && m_extStreaming &&
              (m_state == S_TOP_CONFIGURED_PLAY || m_state == S_TOP_CONFIGURED_SILENCE) &&
              aml_presentation_validated())
            return;
          m_extStreaming = *(bool*)msg->data;
          SetSilenceTimer();
          if (!m_extSilenceTimer.IsTimePast())
          {
            m_state = S_TOP_CONFIGURED_SILENCE;
          }
          m_extTimeout = 0ms;
          return;
        case CSinkControlProtocol::VOLUME:
          m_volume = *(float*)msg->data;
          m_sink->SetVolume(m_volume);
          return;

        case CSinkControlProtocol::SETNOISETYPE:
        {
          bool streamNoise = *(bool*)msg->data;
          if (streamNoise != m_streamNoise)
          {
            m_streamNoise = streamNoise;
            GenerateNoise();
          }
        }
        return;
        default:
          break;
        }
      }
      else if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::DRAIN:
          m_sink->Drain();
          msg->Reply(CSinkDataProtocol::ACC);
          m_state = S_TOP_CONFIGURED_IDLE;
          m_extTimeout = 10s;
          return;
        case CSinkDataProtocol::SAMPLE:
          CSampleBuffer *samples;
          unsigned int delay;
          samples = *((CSampleBuffer**)msg->data);
          delay = OutputSamples(samples);
          msg->Reply(CSinkDataProtocol::RETURNSAMPLE, &samples, sizeof(CSampleBuffer*));
          if (samples->sinkHold && !m_lastHeld)
            ReleaseBuffer(samples);
          if (m_extError)
          {
            ReleaseHeld();
            m_sink->Deinitialize();
            m_sink.reset();
            m_state = S_TOP_CONFIGURED_SUSPEND;
            m_extTimeout = 0ms;
          }
          else
          {
            m_state = S_TOP_CONFIGURED_PLAY;
            m_extTimeout = std::chrono::milliseconds(delay / 2);
            m_extSilenceTimer.Set(m_extSilenceTimeout);
          }
          return;
        default:
          break;
        }
      }
      break;

    case S_TOP_CONFIGURED_SUSPEND:
      if (port == &m_controlPort)
      {
        switch (signal)
        {
        case CSinkControlProtocol::STREAMING:
          m_extStreaming = *(bool*)msg->data;
          SetSilenceTimer();
          m_extTimeout = 0ms;
          return;
        case CSinkControlProtocol::VOLUME:
          m_volume = *(float*)msg->data;
          return;
        default:
          break;
        }
      }
      else if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::SAMPLE:
          m_extError = false;
          OpenSink();
          if (!m_extError)
          {
            OutputSamples(&m_sampleOfSilence);
            m_state = S_TOP_CONFIGURED_PLAY;
            m_extTimeout = 0ms;
            m_bStateMachineSelfTrigger = true;
          }
          else
          {
            m_state = S_TOP_UNCONFIGURED;
            // Re-run the state machine on this same message so the
            // S_TOP_UNCONFIGURED handler consumes it and replies RETURNSAMPLE,
            // exactly as the success branch above relies on. Without this the
            // message is released unanswered - Message::Release does not reply
            // for async messages - and the CSampleBuffer is lost from the
            // stream's pool for good, one per sink-open failure.
            m_bStateMachineSelfTrigger = true;
          }
          return;
        case CSinkDataProtocol::DRAIN:
          msg->Reply(CSinkDataProtocol::ACC);
          return;
        default:
          break;
        }
      }
      else if (port == nullptr) // timeout
      {
        switch (signal)
        {
        case CSinkControlProtocol::TIMEOUT:
          m_extTimeout = 10s;
          return;
        default:
          break;
        }
      }
      break;

    case S_TOP_CONFIGURED_IDLE:
      if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::SAMPLE:
          OutputSamples(&m_sampleOfSilence);
          m_state = S_TOP_CONFIGURED_PLAY;
          m_extTimeout = 0ms;
          m_bStateMachineSelfTrigger = true;
          return;
        default:
          break;
        }
      }
      else if (port == nullptr) // timeout
      {
        switch (signal)
        {
        case CSinkControlProtocol::TIMEOUT:
          ReleaseHeld();
          m_sink->Deinitialize();
          m_sink.reset();
          m_state = S_TOP_CONFIGURED_SUSPEND;
          m_extTimeout = 10s;
          return;
        default:
          break;
        }
      }
      break;

    case S_TOP_CONFIGURED_PLAY:
      if (port == nullptr) // timeout
      {
        switch (signal)
        {
        case CSinkControlProtocol::TIMEOUT:
          if (!m_extSilenceTimer.IsTimePast())
          {
            m_state = S_TOP_CONFIGURED_SILENCE;
            m_extTimeout = 0ms;
          }
          else
          {
            m_sink->Drain();
            m_state = S_TOP_CONFIGURED_IDLE;
            if (m_extAppFocused)
              m_extTimeout = 10s;
            else
              m_extTimeout = 0ms;
          }
          return;
        default:
          break;
        }
      }
      break;

    case S_TOP_CONFIGURED_SILENCE:
      if (port == nullptr) // timeout
      {
        switch (signal)
        {
        case CSinkControlProtocol::TIMEOUT:
          OutputSamples(&m_sampleOfSilence);
          if (m_extError)
          {
            ReleaseHeld();
            m_sink->Deinitialize();
            m_sink.reset();
            m_state = S_TOP_CONFIGURED_SUSPEND;
          }
          else
            m_state = S_TOP_CONFIGURED_PLAY;
          m_extTimeout = 0ms;
          return;
        default:
          break;
        }
      }
      break;

    default: // we are in no state, should not happen
      CLog::Log(LOGERROR, "CActiveAESink::{} - no valid state: {}", __FUNCTION__, m_state);
      return;
    }
  } // for
}

void CActiveAESink::OnStartup()
{
  SetTask(ThreadTask::AUDIO);
}

void CActiveAESink::Process()
{
#if defined(HAS_LIBAMCODEC)
  // the device write: never behind log I/O (its lines go through the GTLOG writer while it runs)
  CLog::SetThreadRoute(&GRAPHICSTICK::GTLogRoute);
#endif
  Message *msg = nullptr;
  Protocol *port = nullptr;
  bool gotMsg;
  XbmcThreads::EndTime<> timer;

  m_state = S_TOP_UNCONFIGURED;
  m_extTimeout = 1000ms;
  m_bStateMachineSelfTrigger = false;
  m_extAppFocused = true;
  m_extReserved = false;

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
        msg = nullptr;
      }
      continue;
    }
    // check control port
    else if (m_controlPort.ReceiveOutMessage(&msg))
    {
      gotMsg = true;
      port = &m_controlPort;
    }
    // check data port
    else if (m_dataPort.ReceiveOutMessage(&msg))
    {
      gotMsg = true;
      port = &m_dataPort;
    }

    if (gotMsg)
    {
      StateMachine(msg->signal, port, msg);
      if (!m_bStateMachineSelfTrigger)
      {
        msg->Release();
        msg = nullptr;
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
      msg->signal = CSinkControlProtocol::TIMEOUT;
      port = 0;
      // signal timeout to state machine
      StateMachine(msg->signal, port, msg);
      if (!m_bStateMachineSelfTrigger)
      {
        msg->Release();
        msg = nullptr;
      }
    }
  }
}

void CActiveAESink::OnExit()
{
  RevertTask();
}

void CActiveAESink::EnumerateSinkList(bool force, std::string driver)
{
  std::vector<AE::AESinkInfo> tmpList;
  {
    std::unique_lock lock(m_sinkInfoLock);
    if (!m_sinkInfoList.empty() && !force)
      return;

    tmpList = m_sinkInfoList;
  }

  if (!CAESinkFactory::HasSinks())
    return;

  // Enumerate into a local list rather than into m_sinkInfoList. Probing can spend
  // seconds here - up to four retries with a 1.5s sleep between them - and the old
  // code cleared the published list before that, so a reader on another thread saw
  // either an empty list or one being reallocated under its iterators. The lock is
  // deliberately not held across any of this; the finished list is swapped in below.
  std::vector<AE::AESinkInfo> newList;

  if (!driver.empty())
  {
    for (auto const& info : tmpList)
    {
      if (info.m_sinkName != driver)
        newList.push_back(info);
    }
  }

  unsigned int c_retry = 4;
  CAESinkFactory::EnumerateEx(newList, false, driver);
  while (newList.empty() && c_retry > 0)
  {
    CLog::Log(LOGINFO, "No Devices found - retry: {}", c_retry);
    CThread::Sleep(1500ms);
    c_retry--;
    // retry the enumeration
    CAESinkFactory::EnumerateEx(newList, true, driver);
  }

  const size_t found = newList.size();
  {
    std::unique_lock lock(m_sinkInfoLock);
    m_sinkInfoList = std::move(newList);
  }

  CLog::Log(LOGINFO, "Found {} Lists of Devices", found);
  PrintSinks(driver);
}

void CActiveAESink::PrintSinks(std::string& driver)
{
  std::unique_lock lock(m_sinkInfoLock);

  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    if (!driver.empty() && itt->m_sinkName != driver)
      continue;

    CLog::Log(LOGINFO, "Enumerated {} devices:", itt->m_sinkName);
    int count = 0;
    for (auto itt2 = itt->m_deviceInfoList.begin(); itt2 != itt->m_deviceInfoList.end(); ++itt2)
    {
      CLog::Log(LOGINFO, "    Device {}", ++count);
      CAEDeviceInfo& info = *itt2;
      std::stringstream ss((std::string)info);
      std::string line;
      while(std::getline(ss, line, '\n'))
        CLog::Log(LOGINFO, "        {}", line);
    }
  }
}

std::string CActiveAESink::ValidateOuputDevice(const std::string& device, bool passthrough) const
{
  std::unique_lock lock(m_sinkInfoLock);

  if (m_sinkInfoList.empty())
    return {};

  const AESinkDevice dev = CAESinkFactory::ParseDevice(device);

  /* On Amlogic S5/T7 and newer, "surround71" is the only HDMI PCM device that
   * exposes an ALSA channel map. Without one the HDMI channel allocation stays 0
   * and a multi-channel LPCM stream is announced to the sink as stereo, which
   * most AVRs mute. Prefer it whenever we have to pick a PCM device ourselves;
   * an explicit user choice is matched earlier and still wins. */
  const int soc_id = aml_get_cpufamily_id();
  const bool prefer_lpcm = !passthrough && (soc_id >= AML_S5 || soc_id == AML_T7);

  // find exact match of deviceName in same driver
  if (!dev.driver.empty() && !dev.name.empty())
  {
    for (const auto& sink : m_sinkInfoList)
    {
      if (sink.m_sinkName != dev.driver)
        continue;

      for (const auto& d : sink.m_deviceInfoList)
      {
        if (passthrough && (d.m_deviceType == AE_DEVTYPE_PCM || d.m_onlyPCM))
          continue;

        if (!passthrough && d.m_onlyPassthrough)
          continue;

        // filter L-PCM device when passthrough on Amlogic S5/T7
        if (passthrough && (d.m_deviceName.substr(0, d.m_deviceName.find(':')) == "surround71"))
          continue;

        if (d.m_deviceName == dev.name)
          return d.ToDeviceString(sink.m_sinkName);
      }
    }
  }

  // find same friendly name on other device in same driver
  if (!dev.driver.empty() && !dev.friendlyName.empty())
  {
    for (const auto& sink : m_sinkInfoList)
    {
      if (sink.m_sinkName != dev.driver)
        continue;

      for (const auto& d : sink.m_deviceInfoList)
      {
        if (passthrough && (d.m_deviceType == AE_DEVTYPE_PCM || d.m_onlyPCM))
          continue;

        if (!passthrough && d.m_onlyPassthrough)
          continue;

        // filter L-PCM device when passthrough on Amlogic S5/T7
        if (passthrough && (d.m_deviceName.substr(0, d.m_deviceName.find(':')) == "surround71"))
          continue;

        if (d.GetFriendlyName() == dev.friendlyName)
          return d.ToDeviceString(sink.m_sinkName);
      }
    }
  }

  std::string firstDevice;

  // find default device of same driver or first device of same driver
  if (!dev.driver.empty())
  {
    for (const auto& sink : m_sinkInfoList)
    {
      if (sink.m_sinkName != dev.driver)
        continue;

      for (const auto& d : sink.m_deviceInfoList)
      {
        if (passthrough && (d.m_deviceType == AE_DEVTYPE_PCM || d.m_onlyPCM))
          continue;

        if (!passthrough && d.m_onlyPassthrough)
          continue;

        // filter L-PCM device when passthrough on Amlogic S5/T7
        if (passthrough && (d.m_deviceName.substr(0, d.m_deviceName.find(':')) == "surround71"))
          continue;

        // ...and prefer that same device for PCM, ahead of any "default" name
        if (prefer_lpcm && d.m_deviceName.substr(0, d.m_deviceName.find(':')) == "surround71")
          return d.ToDeviceString(sink.m_sinkName);

        if (firstDevice.empty())
          firstDevice = d.ToDeviceString(sink.m_sinkName);

        if (d.m_deviceName.find("default") != std::string::npos)
          return d.ToDeviceString(sink.m_sinkName);
      }

      if (!firstDevice.empty())
        break;
    }
  }

  // return first device of same driver
  if (!firstDevice.empty())
    return firstDevice;

  firstDevice.clear();

  // find the default of any driver or first of any driver
  for (const auto& sink : m_sinkInfoList)
  {
    for (const auto& d : sink.m_deviceInfoList)
    {
      if (passthrough && (d.m_deviceType == AE_DEVTYPE_PCM || d.m_onlyPCM))
        continue;

      if (!passthrough && d.m_onlyPassthrough)
        continue;

      // filter L-PCM device when passthrough on Amlogic S5/T7
      if (passthrough && (d.m_deviceName.substr(0, d.m_deviceName.find(':')) == "surround71"))
        continue;

      // ...and prefer that same device for PCM here too. This is the
      // any-driver fallback, reached when the configured device has no
      // parseable driver at all (an empty audiooutput.audiodevice). Without
      // the preference it returns "default", which on S5/S6 resolves to
      // hw:X,1 - the internal analog codec, not the HDMI TDM - so a box that
      // has never had a device chosen comes up with no HDMI audio, which is
      // the exact failure the same preference in the loop above exists to
      // prevent.
      if (prefer_lpcm && d.m_deviceName.substr(0, d.m_deviceName.find(':')) == "surround71")
        return d.ToDeviceString(sink.m_sinkName);

      if (firstDevice.empty())
        firstDevice = d.ToDeviceString(sink.m_sinkName);

      if (d.m_deviceName.find("default") != std::string::npos)
        return d.ToDeviceString(sink.m_sinkName);
    }
  }

  // return first device of any driver or empty
  return firstDevice;
}

void CActiveAESink::EnumerateOutputDevices(AEDeviceList &devices, bool passthrough)
{
  // Not locked across this: it does the slow device probing and takes the lock itself.
  EnumerateSinkList(false, "");

  std::unique_lock lock(m_sinkInfoLock);

  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    AESinkInfo sinkInfo = *itt;
    for (AEDeviceInfoList::iterator itt2 = sinkInfo.m_deviceInfoList.begin(); itt2 != sinkInfo.m_deviceInfoList.end(); ++itt2)
    {
      const CAEDeviceInfo& devInfo = *itt2;
      if (passthrough && devInfo.m_deviceType == AE_DEVTYPE_PCM)
        continue;

      // filters devices that should not be shown in the list
      // of AUDIO DEVICES or AUDIO PASSTHROUGH DEVICES
      // according to the capabilities informed by each sink
      if (devInfo.m_onlyPassthrough && !passthrough)
        continue;

      if (devInfo.m_onlyPCM && passthrough)
        continue;

      const std::string device = devInfo.ToDeviceString(sinkInfo.m_sinkName);

      std::stringstream ss;

      /* add the sink name if we have more then one sink type */
      if (m_sinkInfoList.size() > 1)
        ss << sinkInfo.m_sinkName << ": ";

      ss << devInfo.m_displayName;
      if (!devInfo.m_displayNameExtra.empty())
        ss << ", " << devInfo.m_displayNameExtra;

      devices.emplace_back(ss.str(), device);
    }
  }
}

void CActiveAESink::GetDeviceFriendlyName(const std::string& device)
{
  m_deviceFriendlyName = "Device not found";

  std::unique_lock lock(m_sinkInfoLock);

  /* Match the device and find its friendly name */
  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    AESinkInfo sinkInfo = *itt;
    for (AEDeviceInfoList::iterator itt2 = sinkInfo.m_deviceInfoList.begin(); itt2 != sinkInfo.m_deviceInfoList.end(); ++itt2)
    {
      CAEDeviceInfo& devInfo = *itt2;
      if (devInfo.m_deviceName == device)
      {
        m_deviceFriendlyName = devInfo.m_displayName;
        break;
      }
    }
  }
}

void CActiveAESink::OpenSink()
{
  bool passthrough = (m_requestedFormat.m_dataFormat == AE_FMT_RAW);

  AESinkDevice dev = CAESinkFactory::ParseDevice(m_device);

  if (dev.driver.empty() && m_sink)
    dev.driver = m_sink->GetName();

  // iec packing or raw
  if (passthrough)
  {
    m_needIecPack = NeedIECPacking();
    if (m_needIecPack)
    {
      m_packer = std::make_unique<CAEBitstreamPacker>();
      m_requestedFormat.m_sampleRate = CAEBitstreamPacker::GetOutputRate(m_requestedFormat.m_streamInfo);
      m_requestedFormat.m_channelLayout = CAEBitstreamPacker::GetOutputChannelMap(m_requestedFormat.m_streamInfo);
    }
  }

  CLog::LogF(LOGINFO, "initialize sink");

  CloseSink();

  // get the display name of the device
  GetDeviceFriendlyName(dev.name);

  // if we already have a driver, prepend it to the device string
  std::string device = dev.driver.empty() ? dev.name : dev.driver + ":" + dev.name;

  // WARNING: this changes format and does not use passthrough
  m_sinkFormat = m_requestedFormat;

  if (m_extReserved)
  {
    CLog::LogF(LOGDEBUG, "device {} is reserved, discarding output", device);
    auto nullSink = std::make_unique<CAESinkNULL>(m_reservedCacheTotal, m_reservedLatency);
    if (nullSink->Initialize(m_sinkFormat, device))
      m_sink = std::move(nullSink);
  }
  else
  {
    // Snapshot the fallback device under the lock and release it: opening a sink below
    // is slow, and the settings GUI reads this list from its own thread.
    std::string firstDriver;
    std::string firstName;
    {
      std::unique_lock lock(m_sinkInfoLock);
      if (!m_sinkInfoList.empty() && !m_sinkInfoList.front().m_deviceInfoList.empty())
      {
        firstDriver = m_sinkInfoList.front().m_sinkName;
        firstName = m_sinkInfoList.front().m_deviceInfoList.front().m_deviceName;
      }
    }

    CLog::LogF(LOGDEBUG, "trying to open device {}", device);
    m_sink = CAESinkFactory::Create(device, m_sinkFormat);

    // try first device in out list
    if (!m_sink && !firstName.empty())
    {
      dev.driver = firstDriver;
      dev.name = firstName;
      GetDeviceFriendlyName(dev.name);
      device = dev.driver.empty() ? dev.name : dev.driver + ":" + dev.name;
      m_sinkFormat = m_requestedFormat;
      CLog::LogF(LOGDEBUG, "trying to open device {}", device);
      m_sink = CAESinkFactory::Create(device, m_sinkFormat);
    }
  }

  if (!m_sink)
  {
    CLog::LogF(LOGERROR, "no sink was returned");
    m_extError = true;
    return;
  }

  m_device = device;
  const AESinkDevice openedDevice = CAESinkFactory::ParseDevice(m_device);
  GetDeviceFriendlyName(openedDevice.name);

  m_sink->SetVolume(m_volume);

#ifdef WORDS_BIGENDIAN
  if (m_sinkFormat.m_dataFormat == AE_FMT_S16BE)
    m_sinkFormat.m_dataFormat = AE_FMT_S16NE;
  else if (m_sinkFormat.m_dataFormat == AE_FMT_S32BE)
    m_sinkFormat.m_dataFormat = AE_FMT_S32NE;
#else
  if (m_sinkFormat.m_dataFormat == AE_FMT_S16LE)
    m_sinkFormat.m_dataFormat = AE_FMT_S16NE;
  else if (m_sinkFormat.m_dataFormat == AE_FMT_S32LE)
    m_sinkFormat.m_dataFormat = AE_FMT_S32NE;
#endif

  if (!m_extReserved)
  {
    m_reservedCacheTotal = std::chrono::duration<double>(m_sink->GetCacheTotal());
    m_reservedLatency = std::chrono::duration<double>(m_sink->GetLatency());
  }

  CLog::LogF(LOGDEBUG, "{} Initialized:", m_sink->GetName());
  CLog::Log(LOGDEBUG, "  Output Device : {}", m_deviceFriendlyName);
  CLog::Log(LOGDEBUG, "  Sample Rate   : {}", m_sinkFormat.m_sampleRate);
  CLog::Log(LOGDEBUG, "  Sample Format : {}", CAEUtil::DataFormatToStr(m_sinkFormat.m_dataFormat));
  CLog::Log(LOGDEBUG, "  Channel Count : {}", m_sinkFormat.m_channelLayout.Count());
  CLog::Log(LOGDEBUG, "  Channel Layout: {}", ((std::string)m_sinkFormat.m_channelLayout));
  CLog::Log(LOGDEBUG, "  Frames        : {}", m_sinkFormat.m_frames);
  CLog::Log(LOGDEBUG, "  Frame Size    : {}", m_sinkFormat.m_frameSize);

  // init sample of silence
  SampleConfig config;
  config.fmt = CAEUtil::GetAVSampleFormat(m_sinkFormat.m_dataFormat);
  config.bits_per_sample = CAEUtil::DataFormatToUsedBits(m_sinkFormat.m_dataFormat);
  config.dither_bits = CAEUtil::DataFormatToDitherBits(m_sinkFormat.m_dataFormat);
  config.channel_layout = CAEUtil::GetAVChannelLayout(m_sinkFormat.m_channelLayout);
  config.channels = m_sinkFormat.m_channelLayout.Count();
  config.sample_rate = m_sinkFormat.m_sampleRate;

  // init sample of silence/noise
  m_sampleOfSilence.pkt = std::make_unique<CSoundPacket>(config, m_sinkFormat.m_frames);
  m_sampleOfSilence.pkt->nb_samples = m_sampleOfSilence.pkt->max_nb_samples;
  if (!passthrough)
    GenerateNoise();
  else
  {
    m_sampleOfSilence.pkt->nb_samples = 0;
    m_sampleOfSilence.pkt->pause_burst_ms = m_sinkFormat.m_streamInfo.GetDuration();
  }

  m_swapState = CHECK_SWAP;
}

void CActiveAESink::CloseSink(const bool drain)
{
  if (!m_sink)
    return;

  if (drain)
    m_sink->Drain();

  ReleaseHeld();
  m_sink->Deinitialize();
  m_sink.reset();
  ClearShadowPins();
}

void CActiveAESink::ReturnBuffers()
{
  Message *msg = nullptr;
  CSampleBuffer *samples;
  while (m_dataPort.ReceiveOutMessage(&msg))
  {
    if (msg->signal == CSinkDataProtocol::SAMPLE)
    {
      samples = *((CSampleBuffer**)msg->data);
      msg->Reply(CSinkDataProtocol::RETURNSAMPLE, &samples, sizeof(CSampleBuffer*));
      if (samples->sinkHold)
        ReleaseBuffer(samples);
    }
    msg->Release();
  }
}

unsigned int CActiveAESink::OutputSamples(CSampleBuffer* samples)
{
  m_lastHeld = false;
  // The engine had nothing while the clock ran: the silence written in its
  // place delays the audio after it by as long, and the follower cannot see it.
  // Only after audible content: before a start lands, silence is the wait.
  {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t now = static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
    if (samples == &m_sampleOfSilence)
    {
      int64_t tl[PRESENTATION::TL_COUNT], cs[PRESENTATION::CS_COUNT];
      if (PRESENTATION::TimelineBoard().Read(tl) && PRESENTATION::CoordinatorBoard().Read(cs) &&
          cs[PRESENTATION::CS_PLAYING] && (m_starvedSinceNs || m_shadowAudible) &&
          std::llabs(tl[PRESENTATION::TL_KERNEL_SEQ] - cs[PRESENTATION::CS_SEQ]) < 30)
      {
        if (!m_starvedSinceNs)
          m_starvedSinceNs = now;
        m_starvedBuffers++;
      }
    }
    else if (m_starvedSinceNs)
    {
      CLog::Log(LOGINFO, "CActiveAESink: starved while playing: {} silence buffers over {:.1f} ms",
                m_starvedBuffers, (now - m_starvedSinceNs) / 1e6);
      m_starvedSinceNs = 0;
      m_starvedBuffers = 0;
    }
  }
  uint8_t **buffer = samples->pkt->data;
  uint8_t *packBuffer;
  unsigned int frames = samples->pkt->nb_samples;
  unsigned int totalFrames = frames;
  unsigned int maxFrames;
  int retry = 0;
  unsigned int written = 0;
  AEDelayStatus status;
  // a pause burst leaves the stats' queued time with its own length
  const int pauseMs = samples->pkt->nb_samples == 0 ? samples->pkt->pause_burst_ms : 0;

  const bool raw = m_requestedFormat.m_dataFormat == AE_FMT_RAW;
  // the engine counted the pad as queued: from here the device delay has it
  const double padMs = samples->pkt->nb_samples > 0 ? samples->padMs : 0.0;
  if (padMs > 0)
    m_stats->PadWritten(padMs);
  unsigned int skipFrames = 0;
  const bool landing = samples->landNs && samples->landEpoch != m_committedStart.load() &&
                       samples->landEpoch > m_abandonedStart.load() && (!raw || m_needIecPack);
  if (landing && !LandScheduled(samples, skipFrames))
  {
    // too late to land: dropped, so the next buffer can
    m_sink->GetDelay(status);
    m_stats->UpdateSinkDelay(status, samples->pool ? (raw ? 1 : frames) : 0, 0);
    return status.delay * 1000;
  }
  // a landing buffer is placed by its landNs, which already has the step
  if (padMs > 0 && !landing && raw && !m_needIecPack)
    m_sink->AddPause(static_cast<unsigned int>(std::lround(padMs)));
  else if (padMs > 0 && !landing && frames > 0)
  {
    // a step in the labels, realised: the gap before this buffer's first sample
    unsigned int padFrames =
        static_cast<unsigned int>(std::llround(padMs * m_sinkFormat.m_sampleRate / 1000.0));
    bool ok = true;
    if (!raw && (ok = WriteZeros(padFrames)))
      padFrames = 0;
    while (raw && padFrames > 0 && ok)
    {
      const unsigned int packed =
          m_packer->PackPauseFrames(m_sinkFormat.m_streamInfo, padFrames, padFrames, true);
      if (!packed)
        break;
      ok = WritePacked(packed);
      padFrames -= packed;
    }
    if (!ok || padFrames)
      CLog::Log(LOGWARNING, "CActiveAESink: pad of {:.3f} ms before pts {:.3f} ms not written",
                padMs, samples->ptsUs / 1000.0);
  }
  if (skipFrames)
  {
    // the head of a PCM buffer that landed late: it is gone, not queued
    frames -= skipFrames;
    m_sink->GetDelay(status);
    m_stats->UpdateSinkDelay(status, samples->pool ? skipFrames : 0);
  }

  if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
  {
    bool skipSwap = false;
    if (m_needIecPack)
    {
      if (frames > 0)
      {
        m_packer->Reset();
        m_packer->Pack(m_sinkFormat.m_streamInfo, buffer[0], frames);
      }
      else if (samples->pkt->pause_burst_ms > 0)
      {
        // construct a pause burst if we have already output valid audio, or
        // the session is held (a reopen between streams has sent none yet)
        bool burst = m_extStreaming && (m_packer->GetBuffer()[0] != 0 || m_extHoldBursts);
        if (!m_packer->PackPause(m_sinkFormat.m_streamInfo, samples->pkt->pause_burst_ms, burst))
          skipSwap = true;
      }
      else
        m_packer->Reset();

      unsigned int size = m_packer->GetSize();
      packBuffer = m_packer->GetBuffer();
      buffer = &packBuffer;
      totalFrames = size / m_sinkFormat.m_frameSize;
      frames = totalFrames;

      switch(m_swapState)
      {
        case SKIP_SWAP:
          break;
        case NEED_BYTESWAP:
          if (!skipSwap)
            Endian_Swap16_buf((uint16_t *)buffer[0], (uint16_t *)buffer[0], size / 2);
          break;
        case CHECK_SWAP:
          SwapInit(samples);
          if (m_swapState == NEED_BYTESWAP)
            Endian_Swap16_buf((uint16_t *)buffer[0], (uint16_t *)buffer[0], size / 2);
          break;
        default:
          break;
      }
    }
    else // Android IEC packer (RAW)
    {
      if (samples->pkt->pause_burst_ms > 0)
      {
        m_sink->AddPause(samples->pkt->pause_burst_ms);
        m_sink->GetDelay(status);
        m_stats->UpdateSinkDelay(status, samples->pool ? 1 : 0, pauseMs);
        return status.delay * 1000;
      }
    }
  }

  int framesOrPackets;
  const uint64_t writeStart = m_sink->GetWrittenFrames();

  while (frames > 0)
  {
    maxFrames = std::min(frames, m_sinkFormat.m_frames);
    written = m_sink->AddPackets(buffer, maxFrames, totalFrames - frames);
    if (written == 0)
    {
      CThread::Sleep(
          std::chrono::milliseconds(500 * m_sinkFormat.m_frames / m_sinkFormat.m_sampleRate));
      retry++;
      if (retry > 4)
      {
        m_extError = true;
        CLog::Log(LOGERROR, "CActiveAESink::OutputSamples - failed");
        status.SetDelay(0);
        framesOrPackets = frames;
        if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
          framesOrPackets = 1;
        m_stats->UpdateSinkDelay(status, samples->pool ? framesOrPackets : 0, pauseMs);
        return 0;
      }
      else
        continue;
    }
    else if (written > maxFrames)
    {
      m_extError = true;
      CLog::Log(LOGERROR, "CActiveAESink::OutputSamples - sink returned error");
      status.SetDelay(0);
      framesOrPackets = frames;
      if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
        framesOrPackets = 1;
      m_stats->UpdateSinkDelay(status, samples->pool ? framesOrPackets : 0, pauseMs);
      return 0;
    }
    frames -= written;

    m_sink->GetDelay(status);

    if (m_requestedFormat.m_dataFormat != AE_FMT_RAW)
      m_stats->UpdateSinkDelay(status, samples->pool ? written : 0);
  }

  if (!raw && aml_presentation_validated())
    LogPcmWrite(samples, skipFrames, writeStart);

  if (PRESENTATION::ShadowActive())
    ShadowOnPins(samples, totalFrames, status);

  if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
  {
    // A RAW buffer that writes nothing leaves the loop above unrun and
    // `status` still default-constructed: publishing it
    // would report ZERO sink delay for one stats cycle. That zero flows into
    // playingPts = pts - delay and pushes the measured sync error POSITIVE -
    // telling the servo audio is early at the exact moment it is correcting
    // audio-late, a positive-feedback nudge in the wrong direction. Measure
    // the real delay instead; the packet-count decrement below stays, because
    // the empty buffer was counted when it entered the sink queue.
    if (status.tick == 0)
      m_sink->GetDelay(status);
    m_stats->UpdateSinkDelay(status, samples->pool ? 1 : 0, pauseMs);
    if (samples->sinkHold && m_needIecPack && samples->pkt->nb_samples > 0)
    {
      const double ptsMs = samples->ptsUs ? samples->ptsUs / 1000.0
                                          : static_cast<double>(samples->timestamp);
      if (!totalFrames)
      {
        // E-AC-3: in the packer until its burst is complete
        m_packPending.push_back({samples, ptsMs});
        m_lastHeld = true;
      }
      else if (writeStart + totalFrames == m_sink->GetWrittenFrames())
      {
        // a burst plays as a whole: its buffers share its place and first pts
        const double firstMs = m_packPending.empty() ? ptsMs : m_packPending.front().ptsMs;
        for (const PendingPack& pending : m_packPending)
          m_heldWrites.push_back({writeStart, totalFrames, pending.samples, firstMs});
        m_packPending.clear();
        m_heldWrites.push_back({writeStart, totalFrames, samples, firstMs});
        m_lastHeld = true;
      }
      else
      {
        // not all written (a recovery): the burst's buffers are no longer placed
        for (const PendingPack& pending : m_packPending)
          ReleaseBuffer(pending.samples);
        m_packPending.clear();
      }
    }
    ReleasePlayed();
  }

  return status.delay * 1000;
}

void CActiveAESink::ReleaseBuffer(CSampleBuffer* samples)
{
  m_dataPort.SendInMessage(CSinkDataProtocol::RETURNSAMPLE, &samples, sizeof(CSampleBuffer*));
}

void CActiveAESink::ReleaseHeld()
{
  for (const HeldWrite& write : m_heldWrites)
    ReleaseBuffer(write.samples);
  m_heldWrites.clear();
  for (const PendingPack& pending : m_packPending)
    ReleaseBuffer(pending.samples);
  m_packPending.clear();
  m_pcmWrites.clear();
}

void CActiveAESink::ReleasePlayed()
{
  if (m_heldWrites.empty())
    return;
  const HeldWrite& last = m_heldWrites.back();
  const uint64_t written = m_sink ? m_sink->GetWrittenFrames() : 0;
  // the device restarted (an xrun recovery or a reopen): the positions are gone
  if (written < last.start + last.frames || m_heldWrites.front().start > last.start)
  {
    ReleaseHeld();
    return;
  }
  AEDelayStatus status;
  m_sink->GetDelay(status);
  const uint64_t unplayed =
      static_cast<uint64_t>(std::llround(status.delay * m_sinkFormat.m_sampleRate));
  const uint64_t played = written > unplayed ? written - unplayed : 0;
  while (!m_heldWrites.empty() &&
         m_heldWrites.front().start + m_heldWrites.front().frames <= played)
  {
    ReleaseBuffer(m_heldWrites.front().samples);
    m_heldWrites.pop_front();
  }
}

void CActiveAESink::Hold(double fromMs)
{
  m_handBack.clear();
  unsigned int rewound = 0;
  double firstMs = 0.0;
  if (m_sink && !m_heldWrites.empty())
  {
    AEDelayStatus status;
    m_sink->GetDelay(status);
    const uint64_t written = m_sink->GetWrittenFrames();
    const uint64_t unplayed =
        static_cast<uint64_t>(std::llround(status.delay * m_sinkFormat.m_sampleRate));
    // what the device fetches next is beyond reach: a margin past the play position
    const uint64_t reach = written - std::min(unplayed, written) + m_sinkFormat.m_sampleRate / 500;
    const double rate = m_sinkFormat.m_sampleRate;
    // to the audio labels' microsecond: a video pts converted from the stream's time
    // base lands an ulp off the burst grid, and a burst ending at the picture is out
    auto keep = std::find_if(m_heldWrites.begin(), m_heldWrites.end(),
                             [&](const HeldWrite& write) {
                               return write.start >= reach &&
                                      write.ptsMs + write.frames * 1000.0 / rate > fromMs + 0.001;
                             });
    if (keep != m_heldWrites.end() && written > keep->start)
    {
      const unsigned int frames = static_cast<unsigned int>(written - keep->start);
      rewound = m_sink->Rewind(frames);
      if (rewound == frames)
      {
        firstMs = keep->ptsMs;
        for (auto it = keep; it != m_heldWrites.end(); ++it)
          m_handBack.push_back(it->samples);
        m_heldWrites.erase(keep, m_heldWrites.end());
        // the rewound span still holds its old bursts: pause bursts over it now,
        // so the device never stops and the receiver keeps its lock
        unsigned int pad = rewound;
        while (pad > 0)
        {
          const unsigned int packed =
              m_packer->PackPauseFrames(m_sinkFormat.m_streamInfo, pad, pad, true);
          if (!packed || !WritePacked(packed))
            break;
          pad -= packed;
        }
      }
      else
        rewound = 0;
    }
  }
  // gathered for a burst not yet written
  for (const PendingPack& pending : m_packPending)
    m_handBack.push_back(pending.samples);
  m_packPending.clear();
  if (m_packer)
    m_packer->DiscardPartial();
  // queued behind the device: never written
  Message* msg = nullptr;
  while (m_dataPort.ReceiveOutMessage(&msg))
  {
    if (msg->signal == CSinkDataProtocol::SAMPLE)
    {
      CSampleBuffer* samples = *((CSampleBuffer**)msg->data);
      msg->Reply(CSinkDataProtocol::RETURNSAMPLE, &samples, sizeof(CSampleBuffer*));
      if (samples->sinkHold)
        m_handBack.push_back(samples);
    }
    msg->Release();
  }
  // ISS27-D2: a pause of a sink an underrun ran dry takes nothing back: where the sound ended is
  // still where it goes on (the starvation's resume reads it)
  if (m_handBack.empty() && !rewound && !m_shadowAudible && m_shadowEndPinsNs)
    KeepShadowEnd();
  else
    ClearShadowPins();
  CLog::Log(LOGINFO,
            "CActiveAESink: pause from pts {:.3f} ms took back {} buffers, {} frames ({:.1f} ms) "
            "from the device, first pts {:.3f} ms",
            fromMs, m_handBack.size(), rewound,
            m_sinkFormat.m_sampleRate ? rewound * 1000.0 / m_sinkFormat.m_sampleRate : 0.0,
            firstMs);
}

void CActiveAESink::LogPcmWrite(CSampleBuffer* samples,
                                unsigned int skipFrames,
                                uint64_t writeStart)
{
  const uint64_t written = m_sink ? m_sink->GetWrittenFrames() : 0;
  const unsigned int rate = m_sinkFormat.m_sampleRate;
  const unsigned int frameSize = m_sinkFormat.m_frameSize;
  const int frames = samples->pkt->nb_samples - static_cast<int>(skipFrames);
  // a restart (an xrun recovery or a reopen) ends the positions
  if (!m_pcmWrites.empty() && written < m_pcmWrites.back().start + m_pcmWrites.back().frames)
    m_pcmWrites.clear();
  if (!samples->pool || !samples->labelled || frames <= 0 || samples->pkt->planes != 1 ||
      !rate || !frameSize || writeStart + frames != written)
    return;

  // half a second: more than the device holds
  const size_t ring = static_cast<size_t>(rate / 2) * frameSize;
  if (m_pcmCopy.size() != ring)
  {
    m_pcmCopy.assign(ring, 0);
    m_pcmWrites.clear();
  }
  const uint8_t* src = samples->pkt->data[0] + static_cast<size_t>(skipFrames) * frameSize;
  size_t bytes = static_cast<size_t>(frames) * frameSize;
  size_t at = static_cast<size_t>(writeStart % (rate / 2)) * frameSize;
  while (bytes > 0)
  {
    const size_t chunk = std::min(bytes, ring - at);
    memcpy(m_pcmCopy.data() + at, src, chunk);
    src += chunk;
    bytes -= chunk;
    at = 0;
  }

  const int srcRate = samples->pkt->config.sample_rate;
  const double startMs = samples->ptsUs ? static_cast<double>(samples->ptsUs) / 1000.0
                                        : static_cast<double>(samples->timestamp);
  const double ptsMs =
      startMs - (srcRate ? (samples->pkt_start_offset - static_cast<double>(skipFrames)) * 1000.0 /
                               srcRate
                         : 0.0);
  m_pcmWrites.push_back({writeStart, static_cast<unsigned int>(frames), ptsMs});

  AEDelayStatus status;
  m_sink->GetDelay(status);
  const uint64_t unplayed = static_cast<uint64_t>(std::llround(status.delay * rate));
  const uint64_t played = written > unplayed ? written - unplayed : 0;
  while (!m_pcmWrites.empty() &&
         m_pcmWrites.front().start + m_pcmWrites.front().frames <= played)
    m_pcmWrites.pop_front();
}

unsigned int CActiveAESink::WriteFadeOut(uint64_t start, unsigned int frames)
{
  const unsigned int rate = m_sinkFormat.m_sampleRate;
  const unsigned int frameSize = m_sinkFormat.m_frameSize;
  const size_t ring = m_pcmCopy.size();
  if (!frames || !ring || frames > rate / 2)
    return 0;
  std::vector<uint8_t> fade(static_cast<size_t>(frames) * frameSize);
  size_t at = static_cast<size_t>(start % (rate / 2)) * frameSize;
  for (size_t done = 0; done < fade.size();)
  {
    const size_t chunk = std::min(fade.size() - done, ring - at);
    memcpy(fade.data() + done, m_pcmCopy.data() + at, chunk);
    done += chunk;
    at = 0;
  }

  const auto ramp = [&](auto* sample, unsigned int perFrame)
  {
    for (unsigned int i = 0; i < frames; i++)
    {
      const double gain = 1.0 - static_cast<double>(i + 1) / frames;
      for (unsigned int c = 0; c < perFrame; c++, sample++)
        *sample = static_cast<std::remove_reference_t<decltype(*sample)>>(static_cast<double>(*sample) * gain);
    }
  };
  switch (m_sinkFormat.m_dataFormat)
  {
    case AE_FMT_S16NE:
      ramp(reinterpret_cast<int16_t*>(fade.data()), frameSize / 2);
      break;
    case AE_FMT_S32NE:
    case AE_FMT_S24NE4MSB:
      ramp(reinterpret_cast<int32_t*>(fade.data()), frameSize / 4);
      break;
    case AE_FMT_S24NE4:
    {
      // 24 bits in the low bytes, the top byte zero (not sign-extended)
      uint32_t* sample = reinterpret_cast<uint32_t*>(fade.data());
      for (unsigned int i = 0; i < frames; i++)
      {
        const double gain = 1.0 - static_cast<double>(i + 1) / frames;
        for (unsigned int c = 0; c < frameSize / 4; c++, sample++)
        {
          const int32_t value = static_cast<int32_t>(*sample << 8) >> 8;
          *sample = static_cast<uint32_t>(std::lround(value * gain)) & 0x00FFFFFF;
        }
      }
      break;
    }
    case AE_FMT_FLOAT:
      ramp(reinterpret_cast<float*>(fade.data()), frameSize / 4);
      break;
    case AE_FMT_DOUBLE:
      ramp(reinterpret_cast<double*>(fade.data()), frameSize / 8);
      break;
    default:
      return 0;
  }

  uint8_t* data = fade.data();
  unsigned int done = 0;
  int retry = 0;
  while (done < frames)
  {
    const unsigned int chunk = std::min(frames - done, m_sinkFormat.m_frames);
    const unsigned int written = m_sink->AddPackets(&data, chunk, done);
    if (written == 0)
    {
      if (++retry > 4)
        break;
      CThread::Sleep(std::chrono::milliseconds(500 * m_sinkFormat.m_frames / rate));
      continue;
    }
    if (written > chunk)
      break;
    done += written;
  }
  return done;
}

double CActiveAESink::HoldPcm(double fromMs)
{
  m_handBack.clear();
  // queued behind the device: never written, the engine still has the samples
  ReturnBuffers();
  double cutMs = 0.0;
  unsigned int rewound = 0;
  unsigned int faded = 0;
  const unsigned int rate = m_sinkFormat.m_sampleRate;
  if (m_sink && rate && !m_pcmWrites.empty())
  {
    const auto endMs = [&](const PcmWrite& write)
    { return write.ptsMs + write.frames * 1000.0 / rate; };
    AEDelayStatus status;
    m_sink->GetDelay(status);
    const uint64_t written = m_sink->GetWrittenFrames();
    const uint64_t unplayed = static_cast<uint64_t>(std::llround(status.delay * rate));
    // what the device fetches next is beyond reach: a margin past the play position
    const uint64_t reach = written - std::min(unplayed, written) + rate / 500;
    auto cutAt = std::find_if(m_pcmWrites.begin(), m_pcmWrites.end(),
                              [&](const PcmWrite& write) {
                                return write.start + write.frames > reach &&
                                       endMs(write) > fromMs;
                              });
    cutMs = endMs(m_pcmWrites.back());
    if (cutAt != m_pcmWrites.end())
    {
      uint64_t cut = std::max(reach, cutAt->start);
      if (fromMs > cutAt->ptsMs)
        cut = std::max(cut, cutAt->start + static_cast<uint64_t>(
                                               std::llround((fromMs - cutAt->ptsMs) * rate / 1000.0)));
      cut = std::min<uint64_t>(cut, cutAt->start + cutAt->frames);
      const unsigned int frames = written > cut ? static_cast<unsigned int>(written - cut) : 0;
      if (frames && m_sink->Rewind(frames) == frames)
      {
        rewound = frames;
        cutMs = cutAt->ptsMs + (cut - cutAt->start) * 1000.0 / rate;
        // the rewound span still holds what was written: a short fade, then silence
        // only what this write placed is in the copy
        faded = WriteFadeOut(cut, std::min({frames, rate / 250,
                                            static_cast<unsigned int>(cutAt->start +
                                                                      cutAt->frames - cut)}));
        if (!WriteZeros(rewound - faded))
          CLog::Log(LOGWARNING, "CActiveAESink: silence after the pause cut not written");
        if (cutAt->start < cut)
        {
          cutAt->frames = static_cast<unsigned int>(cut - cutAt->start);
          ++cutAt;
        }
        m_pcmWrites.erase(cutAt, m_pcmWrites.end());
      }
    }
  }
  // ISS27-D2: as for a burst stream: nothing taken back after an underrun keeps the sound's end
  if (!rewound && !m_shadowAudible && m_shadowEndPinsNs)
    KeepShadowEnd();
  else
    ClearShadowPins();
  CLog::Log(LOGINFO,
            "CActiveAESink: pause from pts {:.3f} ms cut PCM at pts {:.3f} ms, {} frames "
            "({:.1f} ms) taken back, {} faded",
            fromMs, cutMs, rewound, rate ? rewound * 1000.0 / rate : 0.0, faded);
  return cutMs;
}

void CActiveAESink::KeepShadowEnd()
{
  // the first three cleared (nothing audible), the end of the last audible buffer kept
  const int64_t values[PRESENTATION::AQ_COUNT] = {0, 0, 0, m_shadowEndPtsUs, m_shadowEndPinsNs};
  PRESENTATION::AudioPinsBoard().Write(values);
  m_shadowAudible = false;
}

void CActiveAESink::ClearShadowPins()
{
  // The last sample published was flushed, closed or followed by silence: it
  // no longer pairs with the picture (an audio track change restarts the clock
  // up to a second before the new track lands).
  const int64_t values[PRESENTATION::AQ_COUNT] = {0, 0};
  PRESENTATION::AudioPinsBoard().Write(values);
  m_shadowAudible = false;
  m_shadowEndPtsUs = 0;
  m_shadowEndPinsNs = 0;
}

void CActiveAESink::ShadowOnPins(CSampleBuffer* samples,
                                 unsigned int writtenFrames,
                                 const AEDelayStatus& status)
{
  // pause bursts, keep-alive and muted frames are not audible content
  if (samples->pkt->nb_samples == 0 || !samples->labelled || !writtenFrames ||
      !m_sinkFormat.m_sampleRate)
  {
    // ISS27-D2: the silence of an underrun (the engine had nothing) keeps where the sound ended,
    // for the coordinator's sound-first starvation; any other silence clears it too
    if (samples == &m_sampleOfSilence && m_shadowEndPinsNs)
    {
      if (m_shadowAudible)
        KeepShadowEnd();
    }
    else if (m_shadowAudible || m_shadowEndPinsNs)
      ClearShadowPins();
    return;
  }
  struct timespec ts = {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const int64_t now = static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
  // the delay includes this buffer: its first sample leaves that much earlier
  const double ahead =
      status.delay - static_cast<double>(writtenFrames) / m_sinkFormat.m_sampleRate;
  const int64_t onPinsNs = now + static_cast<int64_t>(ahead * 1e9);
  const int rate = samples->pkt->config.sample_rate;
  const double startMs =
      samples->ptsUs ? static_cast<double>(samples->ptsUs) / 1000.0
                     : static_cast<double>(samples->timestamp);
  const double ptsMs =
      startMs - (rate ? static_cast<double>(samples->pkt_start_offset) * 1000.0 / rate : 0.0);
  // the buffer's end: its frames at the sink's rate (a passthrough burst's too)
  const double durationS =
      static_cast<double>(writtenFrames) / static_cast<double>(m_sinkFormat.m_sampleRate);
  m_shadowEndPtsUs = static_cast<int64_t>(ptsMs * 1000.0 + durationS * 1e6);
  m_shadowEndPinsNs = onPinsNs + static_cast<int64_t>(durationS * 1e9);
  const int64_t values[PRESENTATION::AQ_COUNT] = {
      static_cast<int64_t>(ptsMs * 1000.0), onPinsNs,
      static_cast<int64_t>((ptsMs - samples->labelLagMs) * 1000.0), m_shadowEndPtsUs,
      m_shadowEndPinsNs};
  PRESENTATION::AudioPinsBoard().Write(values);
  if (!m_shadowAudible)
    CLog::Log(LOGINFO,
              "PINS audio: first audible sample after silence, pts {:.3f}, on the pins at {} ns "
              "(sink delay {:.1f} ms)",
              ptsMs / 1000.0, onPinsNs, status.delay * 1000.0);
  m_shadowAudible = true;
}

bool CActiveAESink::WritePacked(unsigned int frames)
{
  uint8_t* buffer = m_packer->GetBuffer();
  if (m_swapState == CHECK_SWAP)
    SwapInit(nullptr);
  if (m_swapState == NEED_BYTESWAP)
    Endian_Swap16_buf(reinterpret_cast<uint16_t*>(buffer), reinterpret_cast<uint16_t*>(buffer),
                      frames * m_sinkFormat.m_frameSize / 2);
  unsigned int done = 0;
  int retry = 0;
  while (done < frames)
  {
    const unsigned int chunk = std::min(frames - done, m_sinkFormat.m_frames);
    const unsigned int written = m_sink->AddPackets(&buffer, chunk, done);
    if (written == 0)
    {
      if (++retry > 4)
        return false;
      CThread::Sleep(
          std::chrono::milliseconds(500 * m_sinkFormat.m_frames / m_sinkFormat.m_sampleRate));
      continue;
    }
    if (written > chunk)
      return false;
    done += written;
  }
  return true;
}

bool CActiveAESink::LandScheduled(CSampleBuffer* samples, unsigned int& skipFrames)
{
  // The delay is read here, at the write, because only the sink knows what is
  // queued ahead of this buffer (design §15, step 2.2). The pad is a pause of
  // exactly the output frames up to the landing (IEC 61937 allows any gap), or
  // PCM silence.
  const double rate = m_sinkFormat.m_sampleRate;
  const bool raw = m_requestedFormat.m_dataFormat == AE_FMT_RAW;
  const auto monoNs = []
  {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
  };
  // A device with nothing queued is not running: it starts with the first
  // write, and when the first sample leaves is not known. Up to a period of
  // the pad starts it; the rest is measured on the running device.
  unsigned int primed = 0;
  int64_t now = 0;
  double delay = DelayNow(now);
  if (delay <= 0.0)
  {
    const int64_t aheadNs = std::max<int64_t>(0, samples->landNs - monoNs());
    unsigned int prime = static_cast<unsigned int>(
        std::min<int64_t>(m_sinkFormat.m_frames, std::llround(aheadNs * rate / 2e9)));
    if (!raw && prime && WriteZeros(prime))
      primed = prime;
    while (raw && prime > 0)
    {
      const unsigned int packed =
          m_packer->PackPauseFrames(m_sinkFormat.m_streamInfo, prime, prime, true);
      if (!packed || !WritePacked(packed))
        break;
      primed += packed;
      prime -= std::min(prime, packed);
    }
    if (primed)
      delay = DelayNow(now);
    else
      now = monoNs();
  }
  const int64_t padNs = samples->landNs - now - static_cast<int64_t>(delay * 1e9);
  const double frameMs = raw ? m_sinkFormat.m_streamInfo.GetDuration()
                             : samples->pkt->nb_samples * 1000.0 / rate;
  skipFrames = 0;
  if (!raw && padNs < 0)
  {
    // PCM lands to the sample: the head that is already past goes
    const int64_t late = std::llround(-padNs * rate / 1e9);
    if (late < samples->pkt->nb_samples)
      skipFrames = static_cast<unsigned int>(late);
  }
  // a passthrough frame cannot be cut: a late one goes and the next lands on its own time
  const int64_t lateLimitNs = raw ? 0 : static_cast<int64_t>(frameMs * 0.5e6);
  if (padNs < -lateLimitNs && !skipFrames)
  {
    CLog::Log(LOGDEBUG,
              "CActiveAESink: scheduled start {}: frame {:.1f} ms late, dropped (delay {:.1f} ms)",
              samples->landEpoch, -padNs / 1e6, delay * 1000.0);
    return false;
  }

  // a start is scheduled at most about half a second ahead: a longer pad is a
  // pts jump, and would block this thread past the engine's message timeouts
  const int64_t maxPadNs = 500000000LL + static_cast<int64_t>(frameMs * 1e6);
  if (padNs > maxPadNs)
  {
    CLog::Log(LOGWARNING, "CActiveAESink: scheduled start {}: pad {:.1f} ms capped",
              samples->landEpoch, padNs / 1e6);
  }
  unsigned int padFrames =
      padNs > 0 ? static_cast<unsigned int>(std::llround(std::min(padNs, maxPadNs) * rate / 1e9)) : 0;
  const unsigned int total = padFrames;
  bool ok = true;
  if (!raw)
    ok = WriteZeros(padFrames);
  while (raw && padFrames > 0 && ok)
  {
    const unsigned int packed =
        m_packer->PackPauseFrames(m_sinkFormat.m_streamInfo, padFrames, padFrames, true);
    if (!packed)
      break;
    ok = WritePacked(packed);
    padFrames -= packed;
  }
  m_committedStart = samples->landEpoch;
  PRESENTATION::AudioLandings().fetch_add(1, std::memory_order_release);
  // the error: where the first sample written leaves against its own target
  const double errorMs = padNs > 0 ? (total * 1e9 / rate - padNs) / 1e6
                                   : (skipFrames * 1e9 / rate + padNs) / 1e6;
  // the delay after the pad: on a sink opened just before (nothing queued, the
  // device not yet running) whether it accounts for the pad as a running one does
  AEDelayStatus after;
  m_sink->GetDelay(after);
  CLog::Log(LOGINFO,
            "CActiveAESink: scheduled start {} landed: pad {} frames ({:.3f} ms), skip {} frames, "
            "delay before {:.3f} ms, after {:.3f} ms, landing error {:+.3f} ms{}{}",
            samples->landEpoch, total, total * 1000.0 / rate, skipFrames, delay * 1000.0,
            after.delay * 1000.0, errorMs, ok ? "" : " (pad write failed)",
            primed ? fmt::format(", device started with {} frames", primed) : "");
  return true;
}

double CActiveAESink::DelayNow(int64_t& atNs)
{
  // The device reports its position in steps (AML: 128 frames, 2.7 ms at 48
  // kHz, 0.7 ms at 192 kHz), so one reading is up to a step stale and a landing
  // on it is early by as much. Each reading plus its time is the instant the
  // queue runs out, over-stated by the staleness: the least over a step's span
  // is the reading taken as the position moved.
  const auto monoNs = []
  {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
  };
  AEDelayStatus status;
  m_sink->GetDelay(status);
  atNs = monoNs();
  double end = status.delay + atNs / 1e9;
  if (status.delay <= 0.0)
    return status.delay;
  // Brought to now by the age of the driver's timestamp, which is when a step
  // was first seen, the readings' end stands still until the next step is
  // seen, then drops by the staleness: one reading after a drop is the truth.
  const double first = status.delay;
  const double firstEnd = end;
  const double frame = 1.0 / m_sinkFormat.m_sampleRate;
  const int64_t start = atNs;
  const int64_t until = atNs + 6000000;
  bool stepped = false;
  int readings = 1;
  while (true)
  {
    m_sink->GetDelay(status);
    atNs = monoNs();
    readings++;
    end = std::min(end, status.delay + atNs / 1e9);
    if (stepped || atNs >= until)
      break;
    stepped = status.delay + atNs / 1e9 < firstEnd - 2 * frame;
  }
  const double delay = std::max(0.0, end - atNs / 1e9);
  CLog::Log(LOGDEBUG,
            "CActiveAESink: delay now {:.3f} ms from {} readings over {:.2f} ms, the first "
            "{:.3f} ms stale",
            delay * 1000.0, readings, (atNs - start) / 1e6,
            (first + start / 1e9 - end) * 1000.0);
  return delay;
}

bool CActiveAESink::WriteZeros(unsigned int frames)
{
  if (!frames)
    return true;
  // zero is silence in every signed and float format; unsigned 8-bit centres on 0x80
  std::vector<uint8_t> zeros(static_cast<size_t>(m_sinkFormat.m_frames) * m_sinkFormat.m_frameSize,
                             m_sinkFormat.m_dataFormat == AE_FMT_U8 ? 0x80 : 0x00);
  uint8_t* data[16];
  for (int i = 0; i < 16; i++)
    data[i] = zeros.data();
  unsigned int done = 0;
  int retry = 0;
  while (done < frames)
  {
    const unsigned int chunk = std::min(frames - done, m_sinkFormat.m_frames);
    const unsigned int written = m_sink->AddPackets(data, chunk, 0);
    if (written == 0)
    {
      if (++retry > 4)
        return false;
      CThread::Sleep(
          std::chrono::milliseconds(500 * m_sinkFormat.m_frames / m_sinkFormat.m_sampleRate));
      continue;
    }
    if (written > chunk)
      return false;
    done += written;
  }
  return true;
}

void CActiveAESink::SwapInit(CSampleBuffer* samples)
{
  if ((m_requestedFormat.m_dataFormat == AE_FMT_RAW) && CAEUtil::S16NeedsByteSwap(AE_FMT_S16NE, m_sinkFormat.m_dataFormat))
  {
    m_swapState = NEED_BYTESWAP;
  }
  else
    m_swapState = SKIP_SWAP;
}

#define PI 3.1415926536f

void CActiveAESink::GenerateNoise()
{
  int nb_floats = m_sampleOfSilence.pkt->max_nb_samples;
  nb_floats *= m_sampleOfSilence.pkt->config.channels;
  size_t size = nb_floats*sizeof(float);

  float *noise = static_cast<float*>(KODI::MEMORY::AlignedMalloc(size, 32));
  if (!noise)
    throw std::bad_alloc();

  if (!m_streamNoise)
    memset(noise, 0, size);
  else
  {
    float R1, R2;
    for(int i = 0; i < nb_floats; i++)
    {
      do
      {
        R1 = (float) rand() / (float) RAND_MAX;
        R2 = (float) rand() / (float) RAND_MAX;
      }
      while(R1 == 0.0f);

      noise[i] = sqrt( -2.0f * log( R1 )) * cos( 2.0f * PI * R2 ) * 0.00001f;
    }
  }

  SampleConfig config = m_sampleOfSilence.pkt->config;
  std::unique_ptr<IAEResample> resampler =
      CAEResampleFactory::Create(AERESAMPLEFACTORY_QUICK_RESAMPLE);

  SampleConfig dstConfig, srcConfig;
  dstConfig.channel_layout = config.channel_layout;
  dstConfig.channels = config.channels;
  dstConfig.sample_rate = config.sample_rate;
  dstConfig.fmt = config.fmt;
  dstConfig.bits_per_sample = config.bits_per_sample;
  dstConfig.dither_bits = config.dither_bits;

  srcConfig.channel_layout = config.channel_layout;
  srcConfig.channels = config.channels;
  srcConfig.sample_rate = config.sample_rate;
  srcConfig.fmt = AV_SAMPLE_FMT_FLT;
  srcConfig.bits_per_sample = CAEUtil::DataFormatToUsedBits(m_sinkFormat.m_dataFormat);
  srcConfig.dither_bits = CAEUtil::DataFormatToDitherBits(m_sinkFormat.m_dataFormat);

  resampler->Init(dstConfig, srcConfig, false, false, M_SQRT1_2, nullptr, AE_QUALITY_UNKNOWN, false,
                  0.0);

  resampler->Resample(m_sampleOfSilence.pkt->data, m_sampleOfSilence.pkt->max_nb_samples,
                     (uint8_t**)&noise, m_sampleOfSilence.pkt->max_nb_samples, 1.0);

  KODI::MEMORY::AlignedFree(noise);
}

void CActiveAESink::SetSilenceTimer()
{
  if (m_extStreaming)
    m_extSilenceTimeout = XbmcThreads::EndTime<decltype(m_extSilenceTimeout)>::Max();
  else if (m_extAppFocused) // handles no playback/GUI and playback in pause and seek
  {
    // only true with AudioTrack RAW + passthrough + DTSHD formats
    const bool noSilenceOnPause =
        !m_needIecPack && m_requestedFormat.m_dataFormat == AE_FMT_RAW &&
        (m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_MA ||
         m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD);

    m_extSilenceTimeout = (noSilenceOnPause) ? 0ms : m_silenceTimeOut;
  }
  else
  {
    m_extSilenceTimeout = 0ms;
  }

  m_extSilenceTimer.Set(m_extSilenceTimeout);
}
