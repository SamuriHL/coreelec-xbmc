/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "VideoPlayerAudio.h"

#include "DVDCodecs/Audio/DVDAudioCodec.h"
#include "DVDCodecs/Audio/DVDAudioCodecPassthrough.h"
#include "DVDCodecs/DVDFactoryCodec.h"
#include "ServiceBroker.h"
#include "cores/AudioEngine/Interfaces/AE.h"
#include "cores/AudioEngine/Utils/AEUtil.h"
#include "cores/VideoPlayer/Interface/DemuxPacket.h"
#include "filesystem/File.h"
#include "utils/AMLUtils.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/MathUtils.h"
#include "utils/StringUtils.h"
#include "utils/log.h"
#include "windowing/amlogic/SettingsMirror.h"
#include "windowing/amlogic/ThreadRole.h"

#include <mutex>

#ifdef TARGET_RASPBERRY_PI
#include "platform/linux/RBP.h"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <math.h>
#include <sstream>

#include <cstring>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

using namespace std::chrono_literals;

namespace
{
// A valid PTS is >= 0 and within a sane range; rejects DVD_NOPTS_VALUE
// (~1.8e19 as a double) and other garbage without rejecting real timestamps.
constexpr double LOCAL_NOPTS = -1.0;
constexpr double MAX_REASONABLE_PTS = 86400.0 * DVD_TIME_BASE; // 24 hours
inline bool IsValidPts(double pts)
{
  return (pts >= 0.0) && (pts <= MAX_REASONABLE_PTS);
}

// (Removed: DISCON_VSYNC_ADJUST_TIME_MS, the 20ms passthrough vsync-clock gate.
// It was ported from the CE21 LAV build where it was OPT-IN behind
// m_lavFullSyncEnabled, and made unconditional here because LAV is always-on -
// which is precisely why only CE22 builds showed the DTS sawtooth. A gate
// narrower than ErrorAdjust's whole-frame correction cannot settle; see the
// long note at the SYNC_DISCON gate in OutputPacket.)
} // namespace

class CDVDMsgAudioCodecChange : public CDVDMsg
{
public:
  CDVDMsgAudioCodecChange(const CDVDStreamInfo& hints, std::unique_ptr<CDVDAudioCodec> codec)
    : CDVDMsg(GENERAL_STREAMCHANGE), m_codec(std::move(codec)), m_hints(hints)
  {}
  ~CDVDMsgAudioCodecChange() override = default;

  std::unique_ptr<CDVDAudioCodec> m_codec;
  CDVDStreamInfo  m_hints;
};

CVideoPlayerAudio::CVideoPlayerAudio(CDVDClock* pClock,
                                     CDVDMessageQueue& parent,
                                     CProcessInfo& processInfo,
                                     double messageQueueTimeSize)
  : CThread("VideoPlayerAudio"),
    IDVDStreamPlayerAudio(processInfo),
    m_messageQueue("audio"),
    m_messageParent(parent),
    m_audioSink(pClock)
{
  m_pClock = pClock;
  m_audioClock = 0;
  m_speed = DVD_PLAYSPEED_NORMAL;
  m_stalled = true;
  m_paused = false;
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  m_startFirstPts = DVD_NOPTS_VALUE;
  m_synctype = SYNC_DISCON;
  m_prevsynctype = -1;
  m_prevskipped = false;
  m_maxspeedadjust = 0.0;

  // queue data size is dynamical changed by stream
  m_messageQueue.SetMaxDataSize(LvLAudioMIN);
  m_messageQueue.SetMaxTimeSize(messageQueueTimeSize);

  m_disconAdjustTimeMs = processInfo.GetMaxPassthroughOffSyncDuration();
}

CVideoPlayerAudio::~CVideoPlayerAudio()
{
  StopThread();

  // close the stream, and don't wait for the audio to be finished
  // CloseStream(true);
}

bool CVideoPlayerAudio::OpenStream(CDVDStreamInfo hints)
{
  CLog::Log(LOGINFO, "Finding audio codec for: {}", hints.codec);
  bool allowpassthrough = !OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK);

  CAEStreamInfo::DataType streamType =
      m_audioSink.GetPassthroughStreamType(hints.codec, hints.samplerate, hints.profile);
  std::unique_ptr<CDVDAudioCodec> codec = CDVDFactoryCodec::CreateAudioCodec(
      hints, m_processInfo, allowpassthrough, m_processInfo.AllowDTSHDDecode(), streamType);
  if(!codec)
  {
    CLog::Log(LOGERROR, "Unsupported audio codec");
    return false;
  }

  if(m_messageQueue.IsInited())
    m_messageQueue.Put(std::make_shared<CDVDMsgAudioCodecChange>(hints, std::move(codec)), 0);
  else
  {
    OpenStream(hints, std::move(codec));
    m_messageQueue.Init();
    // a close inside a lost display drops the reset that ends its hold
    m_displayHold = false;
    ClearDisplayHoldFrom();
    CLog::Log(LOGINFO, "Creating audio thread");
    Create();
  }
  return true;
}

void CVideoPlayerAudio::OpenStream(CDVDStreamInfo& hints, std::unique_ptr<CDVDAudioCodec> codec)
{
  m_boundaryEnabled =
      aml_presentation_validated() && !XFILE::CFile::Exists("special://profile/boundary_off");
  // latched for a thread run: a stream change inside it keeps the mode
  if (!IsRunning())
    m_worker = aml_presentation_validated() &&
               !XFILE::CFile::Exists("special://profile/streamsplit_audio_off");

  m_pAudioCodec = std::move(codec);
  m_labelling = false;
  m_packetsDropped = false;
  // a previous CloseStream left the create-abort set
  m_audioSink.AbortCreate(false);
  m_drainAbort = false;
  m_sinkCreateFailed = false;


  /* store our stream hints */
  m_streaminfo = hints;

  /* update codec information from what codec gave out, if any */
  int channelsFromCodec   = m_pAudioCodec->GetFormat().m_channelLayout.Count();
  int samplerateFromCodec = m_pAudioCodec->GetFormat().m_sampleRate;

  if (channelsFromCodec > 0)
    m_streaminfo.channels = channelsFromCodec;
  if (samplerateFromCodec > 0)
    m_streaminfo.samplerate = samplerateFromCodec;

  /* check if we only just got sample rate, in which case the previous call
   * to CreateAudioCodec() couldn't have started passthrough */
  if (hints.samplerate != m_streaminfo.samplerate)
    SwitchCodecIfNeeded();

  // LAV Audio: configure the passthrough codec's internal-clock retiming
  ConfigureLavAudioSync();

  // LAV PCM sync: for non-passthrough (decoded) audio, enable the internal
  // jitter tracker. Always on except realtime/PVR (passthrough is handled by
  // ConfigureLavAudioSync above).
  m_lavStylePcmSyncEnabled =
      m_pAudioCodec && !m_pAudioCodec->NeedPassthrough() && !m_processInfo.IsRealtimeStream();

  m_audioClock = 0;
  m_hasAudioTimestamp = false;
  m_stalled = m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET) == 0;

  m_prevsynctype = -1;
  m_synctype = SYNC_DISCON;
  if (OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK))
    m_synctype = SYNC_RESAMPLE;

  if (m_synctype == SYNC_DISCON)
    CLog::LogF(LOGINFO, "Allowing max Out-Of-Sync Value of {} ms", m_disconAdjustTimeMs);

  m_prevskipped = false;

  m_maxspeedadjust = 5.0;

  m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  m_startFirstPts = DVD_NOPTS_VALUE;

  // LAV PCM: reset jitter tracking on stream open
  if (m_lavStylePcmSyncEnabled)
  {
    m_pcmJitterTracker.Reset();
    m_pcmOutputClock = LOCAL_NOPTS;
    m_pcmResyncTimestamp = true;
  }
}

void CVideoPlayerAudio::CloseStream(bool bWaitForBuffers)
{
  bool bWait = bWaitForBuffers && m_speed > 0 && !CServiceBroker::GetActiveAE()->IsSuspended();
  m_closeDraining = bWait;
  // rp-review 12-12 player_core #6 step 3: P's segment drain state already took the tail
  const bool drainState = std::exchange(m_drainState, false);
  // rp-review 12-12 player_core #6 step 2: a hooked close's last frame ends on events (D8)
  m_closeOnEvents = bWait && (m_drainHeldHook || drainState);

  // wait until buffers are empty; a gated queue is not decoded (with the clock paused the
  // wait's budget is 30 s)
  if (bWait && !m_startGated && !drainState)
  {
    // a display mode change pauses the clock mid-drain; that is not a stall
    // a stop inside the wait: the tail is flushed, not played out
    if (m_drainHeldHook)
    {
      if (WaitDrainTail())
        bWait = m_closeDraining = false;
    }
    else
      m_messageQueue.WaitUntilEmpty([this] { return m_pClock->IsPaused(); });
  }

  // send abort message to the audio queue
  m_messageQueue.Abort();
  // and release a sink Create() waiting on a suspended engine, so stop does
  // not sit out that wait (not AbortAddPackets: that would cut off the frame a
  // draining close is still writing)
  m_audioSink.AbortCreate(true);

  CLog::Log(LOGINFO, "Waiting for audio thread to exit");

  // shut down the adio_decode thread and wait for it
  StopThread(); // will set this->m_bStop to true

  // destroy audio device
  CLog::Log(LOGINFO, "Closing audio device");
  if (bWait)
  {
    m_bStop = false;
    m_audioSink.Drain();
    m_bStop = true;
  }
  else
  {
    m_audioSink.Flush();
  }

  m_audioSink.Destroy(true);

  // uninit queue
  m_messageQueue.End();

  CLog::Log(LOGINFO, "Deleting audio codec");
  if (m_pAudioCodec)
  {
    m_pAudioCodec->Dispose();
    m_pAudioCodec.reset();
  }

  std::ostringstream s;
  SInfo info;
  info.info        = s.str();
  info.pts         = DVD_NOPTS_VALUE;
  info.passthrough = false;

  { std::unique_lock<CCriticalSection> lock(m_info_section);
    m_info = info;
  }
}

void CVideoPlayerAudio::OnStartup()
{
}

void CVideoPlayerAudio::UpdatePlayerInfo()
{
  std::ostringstream s;
  s << "aq:" << std::setw(2) << std::min(99, m_messageQueue.GetLevel()) << "% ("
    << std::setw(2) << std::min(99,m_messageQueue.GetLevel(true)) << "%, "
    << std::fixed << std::setprecision(1) << static_cast<double>(m_messageQueue.GetMaxDataSize()) / SIZE_1M << "MB)";
  s << std::fixed << std::setprecision(3) << m_messageQueue.GetTimeSize();
  s << "s, Kb/s:" << std::fixed << std::setprecision(2) << m_audioStats.GetBitrate() / 1024.0;
  s << ", ac:"   << m_processInfo.GetAudioDecoderName().c_str();
  if (!m_info.passthrough)
    s << ", chan:" << m_processInfo.GetAudioChannels().c_str();
  s << ", " << m_streaminfo.samplerate/1000 << " kHz";

  // print a/v discontinuity adjustments counter when audio is not resampled (passthrough mode)
  if (m_synctype == SYNC_DISCON)
    s << ", a/v corrections (" << m_disconAdjustTimeMs << "ms): " << m_disconAdjustCounter;

  //print the inverse of the resample ratio, since that makes more sense
  //if the resample ratio is 0.5, then we're playing twice as fast
  else if (m_synctype == SYNC_RESAMPLE)
    s << ", rr:" << std::fixed << std::setprecision(5) << 1.0 / m_audioSink.GetResampleRatio();

  SInfo info;
  info.info        = s.str();
  info.pts         = m_audioSink.GetPlayingPts();
  info.passthrough = m_pAudioCodec && m_pAudioCodec->NeedPassthrough();

  {
    std::unique_lock lock(m_info_section);
    m_info = info;
  }

  m_processInfo.SetAudioLiveBitRate(m_audioStats.GetBitrate());
  m_processInfo.SetAudioQueueLevel(std::min(99, m_messageQueue.GetLevel()));
  m_processInfo.SetAudioQueueDataLevel(std::min(99, m_messageQueue.GetLevel(true)));

  std::string dialNorm;
  if (info.passthrough)
  {
    const CAEStreamInfo& streamInfo = m_pAudioCodec->GetFormat().m_streamInfo;
    if (streamInfo.m_hasDialNorm)
    {
      dialNorm = StringUtils::Format("{} dB", streamInfo.m_dialNorm);
      if (streamInfo.m_dialNormApplied != streamInfo.m_dialNorm)
        dialNorm += StringUtils::Format(" (applied {} dB)", streamInfo.m_dialNormApplied);
    }
  }
  m_processInfo.SetAudioDialNorm(dialNorm);
}

void CVideoPlayerAudio::Process()
{
  OUTPUT::SetThreadRole("A");
  CLog::Log(LOGINFO, "running thread: CVideoPlayerAudio::Process()");

  DVDAudioFrame audioframe;
  audioframe.nb_frames = 0;
  audioframe.framesOut = 0;
  m_audioStats.Start();
  m_disconAdjustCounter = 0;

  bool onlyPrioMsgs = false;

  if (m_worker)
  {
    m_wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m_wakeFd < 0)
      m_worker = false;
    else
    {
      m_messageQueue.SetWakeFd(m_wakeFd);
      m_audioSink.SetNonBlocking(true, m_wakeFd);
      if (const int rt = SetStreamWorkerScheduling(true))
        CLog::Log(LOGWARNING, "CVideoPlayerAudio - real-time scheduling refused: {}",
                  strerror(rt));
    }
  }
  m_padPending = false;
  m_startOnPartial = false;
  m_pendingSync.reset();

  while (!m_bStop)
  {
    std::shared_ptr<CDVDMsg> pMsg;
    // the worker: a frame (or its pad) the sink has not taken whole
    const bool pending = m_worker && (m_padPending || audioframe.framesOut < audioframe.nb_frames);
    if (m_worker && m_pendingSync && m_pendingSync->Wait(0ms, SYNCSOURCE_AUDIO))
    {
      CLog::Log(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_SYNCHRONIZE");
      m_pendingSync.reset();
    }
    auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::duration<double, std::ratio<1>>(m_audioSink.GetCacheTime()));

    // read next packet and return -1 on error
    int priority = 1;
    //Do we want a new audio frame?
    if (m_syncState == IDVDStreamPlayer::SYNC_STARTING ||              /* when not started */
        m_processInfo.IsTempoAllowed(static_cast<float>(m_speed)/DVD_PLAYSPEED_NORMAL) ||
        m_speed <  DVD_PLAYSPEED_PAUSE  || /* when rewinding */
        (m_speed >  DVD_PLAYSPEED_NORMAL && m_audioClock < m_pClock->GetClock())) /* when behind clock in ff */
      priority = 0;

    if (m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
      priority = 1;

    if (m_paused || m_startGated)
      priority = 1;

    if (onlyPrioMsgs)
    {
      priority = 1;
      timeout = 0ms;
    }

    // no packet while a frame is pending (its data is the codec's) or a barrier is
    if (pending || (m_worker && m_pendingSync))
      priority = 1;

    MsgQueueReturnCode ret = m_worker ? WorkerGet(pMsg, timeout, priority, onlyPrioMsgs, pending)
                                      : m_messageQueue.Get(pMsg, timeout, priority);

    onlyPrioMsgs = false;

    if (MSGQ_IS_ERROR(ret))
    {
      if (!m_messageQueue.ReceivedAbortRequest())
        CLog::Log(LOGERROR, "MSGQ_IS_ERROR returned true ({})", ret);

      // a closing stream keeps the frame the blocking write would have finished
      if (m_worker)
        WorkerFinishPending(audioframe);
      break;
    }
    else if (ret == MSGQ_TIMEOUT)
    {
      if (ProcessDecoderOutput(audioframe))
      {
        onlyPrioMsgs = true;
        continue;
      }

      // if we only wanted priority messages, this isn't a stall
      if (priority)
        continue;

      if (m_processInfo.IsTempoAllowed(static_cast<float>(m_speed)/DVD_PLAYSPEED_NORMAL) &&
          !m_stalled && m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
      {
        // while AE sync is active, we still have time to fill buffers
        if (m_syncTimer.IsTimePast())
        {
          CLog::Log(LOGINFO, "CVideoPlayerAudio::Process - stream stalled");
          m_stalled = true;
        }
      }
      if (timeout == 0ms && !m_worker)
        CThread::Sleep(10ms);

      continue;
    }

    // handle messages
    if (pMsg->IsType(CDVDMsg::GENERAL_SYNCHRONIZE))
    {
      if (std::static_pointer_cast<CDVDMsgGeneralSynchronize>(pMsg)->Wait(
              m_worker ? 0ms : 100ms, SYNCSOURCE_AUDIO))
        CLog::Log(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_SYNCHRONIZE");
      else if (m_worker)
        m_pendingSync = std::static_pointer_cast<CDVDMsgGeneralSynchronize>(pMsg);
      else
        m_messageQueue.Put(pMsg, 1); // push back as prio message, to process other prio messages
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESYNC))
    { //player asked us to set internal clock
      double pts = std::static_pointer_cast<CDVDMsgDouble>(pMsg)->m_value;
      CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayerAudio - CDVDMsg::GENERAL_RESYNC({:.3f} level: {:d} cache:{:.3f}",
                pts / DVD_TIME_BASE, m_messageQueue.GetLevel(), m_audioSink.GetDelay() / DVD_TIME_BASE);

      double delay = m_audioSink.GetDelay();
      // delayed audio starts with the sound from before pts
      const double early = std::max(0.0, -m_pClock->GetAudioOffset());
      const bool flushed = pts > m_audioClock - delay + 0.5 * DVD_TIME_BASE + early;
      if (flushed)
      {
        m_audioSink.Flush();
        // a frame not yet taken whole belongs to the flushed audio
        if (m_worker)
        {
          audioframe.nb_frames = 0;
          audioframe.framesOut = 0;
          m_padPending = false;
          m_startOnPartial = false;
        }
      }
      // the content the codec labels was broken (queued audio flushed here, or
      // packets dropped before it)
      const bool reseed = flushed || m_packetsDropped;
      m_packetsDropped = false;
      m_audioClock = pts + delay;

      // LAV PCM: reset jitter tracking on a resync that broke the content
      // (the same reason as the passthrough re-seed below: re-seeding an
      // unbroken stream from one demuxer pts steps the labels already queued)
      if (m_lavStylePcmSyncEnabled && reseed)
      {
        m_pcmJitterTracker.Reset();
        m_pcmOutputClock = LOCAL_NOPTS;
        m_pcmResyncTimestamp = true;
      }

      // LAV Audio: rebase the passthrough codec's internal clock to the
      // coordinated A/V clock (pts + delay). ResetLavSyncState() must run first
      // to clear the jitter tracker before adopting the new baseline.
      //
      // Only when the audio queued so far was flushed. A start's RESYNC comes
      // after audio has been decoded and queued, and the content runs on
      // unbroken: re-seeding then labels the rest of it from one demuxer pts,
      // which on MKV TrueHD is up to ~9 ms off the labels already queued
      // (block timestamps against 20 ms MAT frames). A start scheduled on the
      // clock lands on the queued labels and then saw the rest step by that
      // much (design §15, step 2.2: Aladdin, -8.9 ms at the re-seed).
      if (reseed && m_pAudioCodec && m_pAudioCodec->NeedPassthrough())
      {
        auto* passthroughCodec = dynamic_cast<CDVDAudioCodecPassthrough*>(m_pAudioCodec.get());
        if (passthroughCodec && passthroughCodec->IsLavStyleSyncEnabled())
        {
          passthroughCodec->ResetLavSyncState();
          passthroughCodec->SyncToResyncPts(pts + delay);
        }
      }

      if (m_speed != DVD_PLAYSPEED_PAUSE && !HeldForDisplay())
        m_audioSink.Resume();
      m_syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_syncTimer.Set(3000ms);
      m_disconSettleTimer.Set(6000ms);
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESET))
    {
      ClearDisplayHoldFrom();
      if (m_pAudioCodec)
        m_pAudioCodec->Reset();
      m_labelling = false;
      m_audioSink.Flush();
      m_stalled = true;
      m_audioClock = 0;
      m_hasAudioTimestamp = false;
      audioframe.nb_frames = 0;
      m_padPending = false;
      m_startOnPartial = false;
      m_syncState = IDVDStreamPlayer::SYNC_STARTING;
      m_startFirstPts = DVD_NOPTS_VALUE;

      // LAV PCM: reset jitter tracking on reset
      if (m_lavStylePcmSyncEnabled)
      {
        m_pcmJitterTracker.Reset();
        m_pcmOutputClock = LOCAL_NOPTS;
        m_pcmResyncTimestamp = true;
      }
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH))
    {
      bool sync = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;
      ClearDisplayHoldFrom();
      m_audioSink.Flush();
      m_audioSink.AbortCreate(false);
      // a Create() the flush cut short may wait again for the new position
      m_sinkCreateFailed = false;
      m_stalled = true;
      m_audioClock = 0;
      m_hasAudioTimestamp = false;
      audioframe.nb_frames = 0;
      m_padPending = false;
      m_startOnPartial = false;
      // the frames it recorded are gone, resync or not
      m_startFirstPts = DVD_NOPTS_VALUE;

      // LAV PCM: reset jitter tracking on flush
      if (m_lavStylePcmSyncEnabled)
      {
        m_pcmJitterTracker.Reset();
        m_pcmOutputClock = LOCAL_NOPTS;
        m_pcmResyncTimestamp = true;
      }

      if (sync)
      {
        m_syncState = IDVDStreamPlayer::SYNC_STARTING;
        m_audioSink.Pause();
      }

      if (m_pAudioCodec)
        m_pAudioCodec->Reset();
      m_labelling = false;
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_EOF))
    {
      CLog::Log(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_EOF");
    }
    else if (pMsg->IsType(CDVDMsg::AUDIO_DRAIN))
    {
      // rp-review 12-12 player_core #6: a draining close's tail marker; every message before it
      // is taken (a frame the sink has not taken whole finishes in WorkerFinishPending)
      m_drainTail.Set();
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SETSPEED))
    {
      double speed = std::static_pointer_cast<CDVDMsgInt>(pMsg)->m_value;
      CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayerAudio - CDVDMsg::PLAYER_SETSPEED: {:f} last: {:d}", speed, m_speed);

      if (m_processInfo.IsTempoAllowed(static_cast<float>(speed)/DVD_PLAYSPEED_NORMAL))
      {
        if (speed != m_speed)
        {
          // From one playing speed to another the stream was never paused: a resume
          // makes the sink write a period of silence into the running audio, which
          // then plays that much late for the rest of the stream
          if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC && IsPlayingSpeed(m_speed) &&
              aml_presentation_validated())
          {
            m_stalled = false;
            CLog::Log(LOGINFO,
                      "CVideoPlayerAudio: speed {} -> {} between playing speeds, the sink "
                      "is not resumed",
                      m_speed, static_cast<int>(speed));
          }
          else if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
          {
            // a lost display's hold resumes at the return
            if (!HeldForDisplay())
              m_audioSink.Resume();
            m_stalled = false;
            // nothing could be taken while paused: a gap's pad kept the wait long
            if (m_worker && m_boundaryEnabled && m_speed == DVD_PLAYSPEED_PAUSE)
              m_pendingProgressAt = std::chrono::steady_clock::now();

            // Resuming re-runs the ENTIRE AE start-sync: CActiveAE's
            // RESUMESTREAM sets the stream back to SYNC_START, and if the pause
            // outlived the sink keep-alive the sink is torn down and reopened
            // too, so alignment happens against a freshly emptied buffer. That
            // is the same transient the settle window exists for - but this
            // path never re-armed it, unlike SYNC_INSYNC (above) and the sink
            // rebuild in ProcessDecoderOutput.
            //
            // Measured on am9pro 2026-08-09 (DTS-HD MA, 3 pause/resume cycles,
            // 200s each): the landing moved -49.0, -14.5 and -12.9 ms - random
            // magnitude but ALWAYS the same direction, so repeated pause/resume
            // walks A/V one way until it reaches the 50ms gate and buys a
            // visible whole-frame correction. `settle:past` throughout all
            // three, i.e. the gate was live across every transient.
            m_disconSettleTimer.Set(6000ms);
            CLog::Log(LOGDEBUG, LOGAUDIO,
                      "CVideoPlayerAudio - resume: DISCON settle re-armed");
          }
        }
      }
      else
      {
        m_audioSink.Pause();
        // the worker: in FF/RW the paused sink will not take the pending frame,
        // whose audio is dropped at that speed anyway (a pause keeps it)
        if (m_worker && speed != DVD_PLAYSPEED_PAUSE)
        {
          audioframe.nb_frames = 0;
          audioframe.framesOut = 0;
          m_padPending = false;
          m_startOnPartial = false;
        }
      }
      m_speed = (int)speed;
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_STREAMCHANGE))
    {
      auto msg = std::static_pointer_cast<CDVDMsgAudioCodecChange>(pMsg);
      OpenStream(msg->m_hints, std::move(msg->m_codec));
      msg->m_codec = NULL;
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_DISPLAY_LOST))
    {
      // design §18.18: the output keeps writing through the mode change, so
      // what it has not played comes back (from the picture on screen, at 1x)
      // and lands when the display is back
      m_displayHold = KeepsOutput();
      const bool held = m_displayHold && m_syncState == IDVDStreamPlayer::SYNC_INSYNC &&
                        IsPlayingSpeed(m_speed);
      m_paused = true;
      if (held)
      {
        m_displayHoldTaken = true;
        const double pts = std::static_pointer_cast<CDVDMsgDouble>(pMsg)->m_value;
        m_pClock->SetHoldFrom(m_speed == DVD_PLAYSPEED_NORMAL && pts != DVD_NOPTS_VALUE ? pts
                                                                                       : 0.0);
        m_audioSink.Pause();
      }
      CLog::Log(LOGINFO, "CVideoPlayerAudio: display lost, output {}",
                held ? "paused" : "left as it is");
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_PAUSE))
    {
      // a lost display's hold ends only at the display reset
      m_paused = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value || m_displayHold;
      CLog::Log(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_PAUSE: {}", m_paused);
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_REQUEST_STATE))
    {
      SStateMsg msg;
      msg.player = VideoPlayer_AUDIO;
      msg.syncState = m_syncState;
      m_messageParent.Put(
          std::make_shared<CDVDMsgType<SStateMsg>>(CDVDMsg::PLAYER_REPORT_STATE, msg));
    }
    else if (pMsg->IsType(CDVDMsg::DEMUXER_PACKET))
    {
      DemuxPacket* pPacket = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacket();
      bool bPacketDrop = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacketDrop();

      if (bPacketDrop)
      {
        // the codec does not see the dropped packets: once it has labelled
        // content, its clock must re-seed. Drops before its first frame (a new
        // track's packets up to the sync point) leave its own seed exact.
        if (m_labelling)
          m_packetsDropped = true;
        if (m_syncState != IDVDStreamPlayer::SYNC_STARTING)
        {
          m_audioSink.Drain();
          m_audioSink.Flush();
          audioframe.nb_frames = 0;
          m_padPending = false;
          m_startOnPartial = false;
        }
        m_hasAudioTimestamp = false;
        m_syncState = IDVDStreamPlayer::SYNC_STARTING;
        m_startFirstPts = DVD_NOPTS_VALUE;
        continue;
      }

      if (!m_processInfo.IsTempoAllowed(static_cast<float>(m_speed) / DVD_PLAYSPEED_NORMAL) &&
          m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
      {
        continue;
      }

      // a glided seam's correction is not a step of this stream
      const double correction =
          pPacket->m_ptsOffsetCorrection - pPacket->m_seamOffsetCorrection;
      if (m_haveOffsetCorrection && correction != m_lastOffsetCorrection)
        m_boundaryMarkPending = true;
      m_lastOffsetCorrection = correction;
      m_haveOffsetCorrection = true;
      if (m_boundaryMarkPending && pPacket->pts != DVD_NOPTS_VALUE)
      {
        m_boundaryPts = pPacket->pts;
        m_boundaryMarkPending = false;
      }

      if (!m_pAudioCodec->AddData(*pPacket))
      {
        m_messageQueue.PutBack(pMsg);
        onlyPrioMsgs = true;
        continue;
      }

      m_audioStats.AddSampleBytes(pPacket->iSize);
      UpdatePlayerInfo();

      if (ProcessDecoderOutput(audioframe))
      {
        onlyPrioMsgs = true;
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_AUDIO_RELAND))
    {
      // a new audio offset, as a player's audio delay: what the output has not
      // played comes back (from the pts heard now), and the audio lands anew
      // at a vblank on the running clock with the offset
      const double offset = std::static_pointer_cast<CDVDMsgDouble>(pMsg)->m_value;
      const double old = m_pClock->GetAudioOffset();
      // not playing in sync (a pause or seek came first, or the display is
      // lost): its start lands it
      if (m_syncState != IDVDStreamPlayer::SYNC_INSYNC || m_speed != DVD_PLAYSPEED_NORMAL ||
          HeldForDisplay())
        m_pClock->SetAudioOffset(offset);
      else
      {
        m_pClock->SetHoldFrom(m_pClock->GetClock() + old);
        m_audioSink.Pause();
        m_pClock->SetAudioOffset(offset);
        int64_t startNs = 0;
        double startClock = 0.0;
        const bool joined = m_pClock->ScheduleJoin(0.35, startNs, startClock);
        m_audioSink.Resume();
        // no correction against an offset that has not landed
        m_disconSettleTimer.Set(6000ms);
        CLog::Log(LOGINFO, "CVideoPlayerAudio: audio offset {:+.0f} -> {:+.0f} ms, {}",
                  old * 1000.0 / DVD_TIME_BASE, offset * 1000.0 / DVD_TIME_BASE,
                  joined ? "landing at a vblank" : "not scheduled, start sync");
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_DISPLAY_RESET))
    {
      if (m_displayHold)
      {
        // sent after the clock's resume was scheduled: the audio lands on it
        m_displayHold = false;
        m_paused = false;
        if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC && IsPlayingSpeed(m_speed))
          m_audioSink.Resume();
        ClearDisplayHoldFrom();
      }
      m_displayReset = true;
      // the engine reopened the sink and restarts its start-sync (ActiveAE
      // suspend exit) - the transient the settle window exists for
      m_disconSettleTimer.Set(6000ms);
      CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayerAudio - display reset: DISCON settle re-armed");
    }
  }

  if (m_wakeFd >= 0)
  {
    // the writers stop under their own locks before the fd goes
    m_messageQueue.SetWakeFd(-1);
    m_audioSink.SetNonBlocking(false, -1);
    close(m_wakeFd);
    m_wakeFd = -1;
  }
}

double CVideoPlayerAudio::BeginDrainState()
{
  // rp-review 12-12 player_core #6 step 3: P's segment drain state. The AUDIO_DRAIN queued behind
  // the segment's last packet is the tail marker; P keeps running and reads it (DrainStateTail),
  // then closes with a drain (the sink's own play-out) or a flush. The drain flag makes A take
  // the tail whatever it asks for, as the waits did; a pause still holds it (priority only)
  m_drainTail.Reset();
  m_drainState = true;
  m_messageQueue.SetDrain(true);
  m_messageQueue.Put(std::make_shared<CDVDMsg>(CDVDMsg::AUDIO_DRAIN), 0);
  m_drainStateSince = std::chrono::steady_clock::now();
  m_drainStateQueued = m_messageQueue.GetTimeSize();
  CLog::Log(LOGINFO, "CVideoPlayerAudio::CloseStream - drain begins, {:.2f}s queued, {} bytes",
            m_drainStateQueued, m_messageQueue.GetDataSize());
  return m_drainStateQueued;
}

bool CVideoPlayerAudio::DrainStateTail()
{
  return m_drainTail.Signaled();
}

void CVideoPlayerAudio::EndDrainState(const char* why)
{
  m_messageQueue.SetDrain(false);
  CLog::Log(LOGINFO,
            "CVideoPlayerAudio::CloseStream - drain ended ({}) after {} ms, {:.2f}s queued", why,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - m_drainStateSince)
                .count(),
            m_drainStateQueued);
}

bool CVideoPlayerAudio::WaitDrainTail()
{
  // rp-review 12-12 player_core #6: a hooked drain (a real loss path session) ends on events, not
  // timers. The AUDIO_DRAIN queued behind the segment's last packet is the end marker; the sink's
  // own drain (the engine's STREAMDRAINED) follows in CloseStream. A paused clock (a display hold)
  // holds A, and so this wait, until RESUME (run by P's hook), a stop or a next file (the hook's
  // ABORT). The wait also ends when the queue is aborted, A's thread ends, or the engine suspends
  // (its sink takes nothing more). The drain flag makes A take the tail whatever it asks for, as
  // WaitUntilEmpty's did. \return true when the hook answered ABORT
  m_drainTail.Reset();
  m_messageQueue.SetDrain(true);
  m_messageQueue.Put(std::make_shared<CDVDMsg>(CDVDMsg::AUDIO_DRAIN), 0);
  const auto since = std::chrono::steady_clock::now();
  const double queued = m_messageQueue.GetTimeSize();
  CLog::Log(LOGINFO, "CVideoPlayerAudio::CloseStream - drain begins, {:.2f}s queued, {} bytes", queued,
            m_messageQueue.GetDataSize());
  const char* why = nullptr;
  bool aborted = false;
  while (!m_drainTail.Wait(20ms))
  {
    if (m_messageQueue.ReceivedAbortRequest())
      why = "stop";
    else if (!IsRunning())
      why = "the audio thread ended";
    else if (IAE* ae = CServiceBroker::GetActiveAE(); ae && ae->IsSuspended())
      why = "the engine suspended";
    else if (const EDrainHeld hooked = m_drainHeldHook(); hooked == EDrainHeld::END)
      why = "hook END";
    else if (hooked == EDrainHeld::ABORT)
    {
      why = "hook ABORT";
      aborted = true;
    }
    if (why)
      break;
  }
  m_messageQueue.SetDrain(false);
  CLog::Log(LOGINFO,
            "CVideoPlayerAudio::CloseStream - drain ended ({}) after {} ms, {:.2f}s queued",
            why ? why : "tail reached",
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                  since)
                .count(),
            queued);
  return aborted;
}

MsgQueueReturnCode CVideoPlayerAudio::WorkerGet(std::shared_ptr<CDVDMsg>& pMsg,
                                                std::chrono::milliseconds timeout,
                                                int& priority,
                                                bool immediate,
                                                bool pending)
{
  using namespace std::chrono;
  // an event since the last poll is still pending, and wakes the next one;
  // each poll's events are consumed before the state is read again
  uint64_t events = 0;
  m_messageQueue.SetWakePriority(priority);
  MsgQueueReturnCode ret = m_messageQueue.Get(pMsg, 0ms, priority);
  if (ret != MSGQ_TIMEOUT || immediate)
    return ret;

  if (pending)
  {
    // a buffer back since the last write is already space: write again;
    // otherwise the next one back wakes the poll
    if (!m_audioSink.ArmSpaceWake())
      return MSGQ_TIMEOUT;
    // today's write gives up after the sink's delay + the frame + 2 s: log it
    // the same way (not while paused), keep the frame, and start the count again
    const auto now = steady_clock::now();
    // the sink's delay only past the least limit: it is a call into the engine.
    // A gap's pad drains the delay while nothing can be added: the write's
    // limit is the delay when it started, so keep the first reading.
    double delay = 0.0;
    if (now - m_pendingProgressAt > 2100ms)
    {
      delay = m_audioSink.GetDelay();
      if (m_boundaryEnabled)
      {
        if (m_pendingDelayFor != m_pendingProgressAt)
        {
          m_pendingDelayFor = m_pendingProgressAt;
          m_pendingDelay = delay;
        }
        delay = std::max(delay, m_pendingDelay);
      }
    }
    if (now - m_pendingProgressAt > 2100ms &&
        now - m_pendingProgressAt > duration<double>(delay / DVD_TIME_BASE + 2.0 + 0.1))
    {
      if (m_speed != DVD_PLAYSPEED_PAUSE)
        CLog::Log(LOGERROR, "CDVDAudio::AddPacketsRenderer - timeout adding data to renderer");
      m_pendingProgressAt = now;
      // a start whose frame the sink cannot take whole (a frame longer than the
      // cache's room) starts on the part written, as the blocking write's give-up did
      if (m_syncState == IDVDStreamPlayer::SYNC_STARTING)
        m_startOnPartial = true;
    }
    // a pending frame waits for a buffer to come back (armed above); the
    // backstop is the blocking write's 200 ms, not the sink's buffer period
    struct pollfd fd = {m_wakeFd, POLLIN, 0};
    poll(&fd, 1, m_pendingSync ? 10 : 200);
    [[maybe_unused]] ssize_t n = read(m_wakeFd, &events, sizeof(events));
    return m_messageQueue.Get(pMsg, 0ms, priority);
  }

  // nothing pending: a timeout means no message for the whole timeout, as a
  // blocking Get (the stall test reads it so); a buffer back wakes the poll
  // and is waited past
  const auto end = steady_clock::now() + (timeout > 0ms ? timeout : milliseconds(10));
  for (;;)
  {
    auto left = duration_cast<milliseconds>(end - steady_clock::now());
    if (left <= 0ms)
      return MSGQ_TIMEOUT;
    if (m_pendingSync)
      left = std::min(left, milliseconds(10));
    struct pollfd fd = {m_wakeFd, POLLIN, 0};
    poll(&fd, 1, static_cast<int>(left.count()) + 1);
    [[maybe_unused]] ssize_t n = read(m_wakeFd, &events, sizeof(events));
    ret = m_messageQueue.Get(pMsg, 0ms, priority);
    if (ret != MSGQ_TIMEOUT || m_pendingSync || m_bStop)
      return ret;
  }
}

void CVideoPlayerAudio::WorkerFinishPending(DVDAudioFrame& audioframe)
{
  // a stop (not a draining close) flushes it right after, as today's write never held it
  if (!m_closeDraining || (!m_padPending && audioframe.framesOut >= audioframe.nb_frames))
    return;
  if (m_closeOnEvents)
  {
    WorkerFinishPendingOnEvents(audioframe);
    return;
  }
  // one deadline, not re-armed: a stopped sink cannot hold the close
  const auto end = std::chrono::steady_clock::now() +
                   std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                       std::chrono::duration<double>(m_audioSink.GetDelay() / DVD_TIME_BASE +
                                                     audioframe.duration / DVD_TIME_BASE + 2.0));
  while (std::chrono::steady_clock::now() < end)
  {
    if (m_padPending)
    {
      m_padFrame.framesOut += m_audioSink.AddPackets(m_padFrame);
      if (m_padFrame.framesOut >= m_padFrame.nb_frames)
        m_padPending = false;
    }
    if (!m_padPending && audioframe.framesOut < audioframe.nb_frames)
      audioframe.framesOut += m_audioSink.AddPackets(audioframe);
    if (!m_padPending && audioframe.framesOut >= audioframe.nb_frames)
      return;
    uint64_t events = 0;
    [[maybe_unused]] ssize_t n = read(m_wakeFd, &events, sizeof(events));
    struct pollfd fd = {m_wakeFd, POLLIN, 0};
    poll(&fd, 1, m_audioSink.ArmSpaceWake() ? 50 : 1);
  }
  CLog::Log(LOGWARNING, "CVideoPlayerAudio - close: the last frame not taken by the sink in time");
}

void CVideoPlayerAudio::WorkerFinishPendingOnEvents(DVDAudioFrame& audioframe)
{
  // rp-review 12-12 player_core #6 step 2 (D8): a hooked draining close's last frame ends on the
  // sink's events, not on a deadline: the sink takes it (a buffer back wakes the fd), the engine
  // suspends, the sink has no stream, a stop (AbortDrain), or the clock is held (a display hold:
  // its RESUME is P's, and P waits for this thread). The old deadline is kept as a log only.
  // The poll's 50 ms reads the states that have no fd of their own
  using namespace std::chrono;
  const auto since = steady_clock::now();
  const auto limit = duration_cast<steady_clock::duration>(duration<double>(
      m_audioSink.GetDelay() / DVD_TIME_BASE + audioframe.duration / DVD_TIME_BASE + 2.0));
  bool lateLogged = false;
  const char* why = nullptr;
  for (;;)
  {
    if (m_padPending)
    {
      m_padFrame.framesOut += m_audioSink.AddPackets(m_padFrame);
      if (m_padFrame.framesOut >= m_padFrame.nb_frames)
        m_padPending = false;
    }
    if (!m_padPending && audioframe.framesOut < audioframe.nb_frames)
      audioframe.framesOut += m_audioSink.AddPackets(audioframe);
    if (!m_padPending && audioframe.framesOut >= audioframe.nb_frames)
      return;
    if (m_drainAbort)
      why = "stop";
    else if (m_audioSink.IsEngineSuspended())
      why = "the engine suspended";
    else if (!m_audioSink.HasStream())
      why = "the sink has no stream";
    else if (m_pClock->IsPaused())
      why = "the clock is held";
    if (why)
      break;
    if (!lateLogged && steady_clock::now() - since > limit)
    {
      lateLogged = true;
      CLog::Log(LOGWARNING,
                "CVideoPlayerAudio - close: the last frame not taken by the sink in time (the "
                "sink's delay + the frame + 2 s, {} ms), still writing",
                duration_cast<milliseconds>(limit).count());
    }
    uint64_t events = 0;
    [[maybe_unused]] ssize_t n = read(m_wakeFd, &events, sizeof(events));
    struct pollfd fd = {m_wakeFd, POLLIN, 0};
    poll(&fd, 1, m_audioSink.ArmSpaceWake() ? 50 : 1);
  }
  CLog::Log(LOGINFO, "CVideoPlayerAudio - close: the last frame's write ended ({}) after {} ms",
            why, duration_cast<milliseconds>(steady_clock::now() - since).count());
}

void CVideoPlayerAudio::AbortDrain()
{
  m_drainAbort = true;
}

bool CVideoPlayerAudio::ProcessDecoderOutput(DVDAudioFrame &audioframe)
{
  if (audioframe.nb_frames <= audioframe.framesOut)
  {
    audioframe.hasDownmix = false;
    audioframe.padBefore = 0;
    audioframe.labelLag = 0;

    m_pAudioCodec->GetData(audioframe);
    m_pendingProgressAt = std::chrono::steady_clock::now();

    if (audioframe.nb_frames == 0)
    {
      return false;
    }
    m_labelling = true;

    audioframe.hasTimestamp = true;
    if (audioframe.pts == DVD_NOPTS_VALUE)
    {
      audioframe.pts = m_audioClock;
      audioframe.hasTimestamp = false;
    }
    else
    {
      m_audioClock = audioframe.pts;
      m_hasAudioTimestamp = true;
    }

    // LAV PCM jitter tracking (non-passthrough only). Runs after baseline PTS
    // handling and may adjust audioframe.pts. Derived from LAV Filters.
    if (m_lavStylePcmSyncEnabled && !audioframe.passthrough && audioframe.hasTimestamp)
    {
      double inputPts = audioframe.pts;
      bool inputPtsValid = IsValidPts(inputPts);

      if (m_pcmResyncTimestamp && inputPtsValid)
      {
        m_pcmOutputClock = inputPts;
        m_pcmResyncTimestamp = false;
        m_pcmJitterTracker.Reset();
        m_pcmStepRun = 0;
        // an exact seed: nothing before it to be continuous with
        m_boundaryPts = DVD_NOPTS_VALUE;
        m_boundaryTrim = 0;
        m_lastPcmJitter = 0.0;
      }
      else if (IsValidPts(m_pcmOutputClock) && inputPtsValid)
      {
        // jitter: our running output clock vs the demuxer input PTS
        double jitter = m_pcmOutputClock - inputPts;
        // The frame the boundary packet decoded to: present by label, as a
        // player does. An overlap trims the head already played; a gap is
        // silence before the frame (an M3GAN menu loop wrap: -6.167 ms).
        if (m_boundaryPts != DVD_NOPTS_VALUE &&
            std::abs(inputPts - m_boundaryPts) < DVD_MSEC_TO_TIME(1))
        {
          m_boundaryPts = DVD_NOPTS_VALUE;
          const double step = m_lastPcmJitter - jitter;
          const double rate = audioframe.format.m_sampleRate;
          const bool realise = m_boundaryEnabled && rate > 0 && audioframe.framesize > 0 &&
                               audioframe.framesOut == 0 &&
                               std::abs(step) >= DVD_MSEC_TO_TIME(1) &&
                               std::abs(step) <= DVD_MSEC_TO_TIME(100);
          if (realise && step < 0)
            m_boundaryTrim = static_cast<unsigned int>(std::llround(-step * rate / DVD_TIME_BASE));
          else if (realise)
          {
            audioframe.padBefore = step;
            // the content goes on at the standing jitter after the silence
            m_pcmOutputClock = inputPts + m_lastPcmJitter;
            jitter = m_lastPcmJitter;
          }
          CLog::Log(LOGINFO, "CVideoPlayerAudio: timeline step {:+.3f} ms at label {:.3f} ms{}",
                    step / 1000.0, inputPts / 1000.0,
                    realise ? (step < 0 ? fmt::format(": {} samples trimmed", m_boundaryTrim)
                                        : fmt::format(": {:.3f} ms padded", step / 1000.0))
                            : std::string(" left"));
        }
        if (m_boundaryTrim > 0 && audioframe.framesOut == 0)
        {
          // an overlap: the head already played goes, across frames if longer
          const unsigned int trim = std::min(m_boundaryTrim, audioframe.nb_frames);
          m_boundaryTrim -= trim;
          if (trim == audioframe.nb_frames)
          {
            audioframe.nb_frames = 0;
            return false;
          }
          const double rate = audioframe.format.m_sampleRate;
          for (unsigned int i = 0; i < audioframe.planes; i++)
            audioframe.data[i] += trim * audioframe.framesize / audioframe.planes;
          audioframe.nb_frames -= trim;
          audioframe.duration = audioframe.nb_frames * DVD_TIME_BASE / rate;
          inputPts += trim * DVD_TIME_BASE / rate;
          // the content goes on at the standing jitter from here
          m_pcmOutputClock = inputPts + m_lastPcmJitter;
          jitter = m_lastPcmJitter;
        }
        m_pcmJitterTracker.Sample(jitter);
        m_lastPcmJitter = jitter;
        double absMinJitter = m_pcmJitterTracker.AbsMinimum();
        double thresholdDvdTime = PCM_JITTER_THRESHOLD * DVD_TIME_BASE / 1000000.0;

        // genuine mid-size pts step (a 100-900ms discontinuity: concatenated
        // TS, HLS boundary, edit list): every recent sample far beyond the
        // jitter threshold with ONE sign is a step, not jitter - resync now
        // instead of chasing it through the 64-frame window and landing it
        // on the sink as one large late jump (review finding)
        const bool stepCandidate = std::abs(jitter) > 8.0 * thresholdDvdTime &&
                                   std::abs(jitter) <= DVD_TIME_BASE;
        if (stepCandidate && (m_pcmStepRun == 0 || (jitter > 0) == m_pcmStepPositive))
        {
          m_pcmStepPositive = jitter > 0;
          ++m_pcmStepRun;
        }
        else
          m_pcmStepRun = 0;

        if (std::abs(jitter) > DVD_TIME_BASE)
        {
          // large jump - resync instead of correcting
          m_pcmOutputClock = inputPts;
          m_pcmJitterTracker.Reset();
          m_pcmStepRun = 0;
          CLog::Log(LOGDEBUG,
                    "CVideoPlayerAudio::ProcessDecoderOutput: LAV PCM resync, large jump ({:.2f}s)",
                    jitter / DVD_TIME_BASE);
        }
        else if (m_pcmStepRun >= 8)
        {
          m_pcmOutputClock = inputPts;
          m_pcmJitterTracker.Reset();
          m_pcmStepRun = 0;
          CLog::Log(LOGDEBUG,
                    "CVideoPlayerAudio::ProcessDecoderOutput: LAV PCM resync, sustained pts "
                    "step ({:.1f}ms)", jitter / DVD_TIME_BASE * 1000.0);
        }
        else if (std::abs(absMinJitter) > thresholdDvdTime)
        {
          m_pcmOutputClock -= absMinJitter;
          m_pcmJitterTracker.OffsetValues(-absMinJitter);
          CLog::Log(LOGDEBUG,
                    "CVideoPlayerAudio::ProcessDecoderOutput: LAV PCM jitter correction {:.2f}ms",
                    absMinJitter / DVD_TIME_BASE * 1000.0);
        }

        audioframe.pts = m_pcmOutputClock;
        audioframe.labelLag = m_pcmOutputClock - inputPts;
      }
    }

    if (audioframe.format.m_sampleRate && m_streaminfo.samplerate != (int) audioframe.format.m_sampleRate)
    {
      // The sample rate has changed or we just got it for the first time
      // for this stream. See if we should enable/disable passthrough due
      // to it.
      m_streaminfo.samplerate = audioframe.format.m_sampleRate;
      if (SwitchCodecIfNeeded())
      {
        audioframe.nb_frames = 0;
        return false;
      }
    }

    // Display reset event has occurred
    // See if we should enable passthrough
    if (m_displayReset)
    {
      if (SwitchCodecIfNeeded())
      {
        audioframe.nb_frames = 0;
        return false;
      }
    }

    // demuxer reads metatags that influence channel layout
    if (m_streaminfo.codec == AV_CODEC_ID_FLAC && m_streaminfo.channellayout)
      audioframe.format.m_channelLayout = CAEUtil::GetAEChannelLayout(m_streaminfo.channellayout);

    // we have successfully decoded an audio frame, setup renderer to match
    if (!m_audioSink.IsValidFormat(audioframe))
    {
      // Still no device after a Create() that already waited: drop frames
      // until the engine is back instead of rebuilding a sink per frame.
      if (m_sinkCreateFailed && m_audioSink.IsEngineSuspended())
      {
        audioframe.nb_frames = 0;
        m_pcmResyncTimestamp = true;
        return false;
      }

      if (m_speed)
        m_audioSink.Drain();

      m_audioSink.Destroy(false);

      if (!m_audioSink.Create(audioframe, m_streaminfo.codec, m_synctype == SYNC_RESAMPLE))
      {
        // Drop this frame so the next one tries again. Keeping it would
        // retry OutputPacket on it forever against a sink that has no stream
        // (AddPackets returns 0), so no later frame is ever decoded, the sink
        // is never recreated, and the audio queue fills until the demuxer
        // starves video too.
        if (!m_sinkCreateFailed)
          CLog::Log(LOGERROR, "{} - failed to create audio renderer", __FUNCTION__);
        m_sinkCreateFailed = true;
        audioframe.nb_frames = 0;
        m_pcmResyncTimestamp = true;
        return false;
      }
      if (m_sinkCreateFailed)
        CLog::Log(LOGINFO, "{} - audio renderer created after earlier failures", __FUNCTION__);
      m_sinkCreateFailed = false;
      // the write's give-up runs from the new sink (Create waits through a mode change)
      m_pendingProgressAt = std::chrono::steady_clock::now();

      m_prevsynctype = -1;

      if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC && !HeldForDisplay())
        m_audioSink.Resume();

      // a sink rebuild reproduces the start-sync transient (skip/insert +
      // swinging delay estimate) the settle window exists for - re-arm it,
      // or a mid-stream format change takes an ErrorAdjust on garbage
      // immediately (review finding)
      m_disconSettleTimer.Set(6000ms);
      CLog::Log(LOGDEBUG, LOGAUDIO,
                "CVideoPlayerAudio::ProcessDecoderOutput - sink rebuilt, DISCON settle re-armed");
    }

    m_audioSink.SetDynamicRangeCompression(
        static_cast<long>(m_processInfo.GetVideoSettings().m_VolumeAmplification * 100));

    SetSyncType(audioframe.passthrough);

    // downmix
    double clev = audioframe.hasDownmix ? audioframe.centerMixLevel : M_SQRT1_2;
    double curDB = 20 * log10(clev);
    audioframe.centerMixLevel = pow(10, (curDB + m_processInfo.GetVideoSettings().m_CenterMixLevel) / 20);
    audioframe.hasDownmix = true;
  }

  // Hold clock corrections until the post-resync settle window
  // (m_disconSettleTimer, armed at SYNC_INSYNC) has passed: right after a
  // stream (re)open the AE start-sync is still skipping/inserting frames and
  // the sink delay estimate swings tens of ms per second, so an ErrorAdjust
  // taken now acts on garbage and parks the shared A/V clock a whole video
  // frame off for the rest of the stream (observed as a per-BD-playitem random
  // 1-4 frame lipsync offset; with per-playitem display resets the transient
  // still measured 40-80ms at the 3s mark, hence the longer window).
  // Periodic sync-error trace. GetSyncError() is the smoothed metric the gate
  // below actually acts on, but it is otherwise only ever written to the log at
  // the instant a correction fires - so an error that parks BELOW the gate is
  // completely invisible, which is precisely the post-sink-reopen landing
  // defect. Deliberately logged OUTSIDE the settle-timer gate: the settle
  // window is when a landing is decided, so that is the interesting part.
  // Rate-limited to ~1/s; OutputPacket runs ~50/s.
  if (m_synctype == SYNC_DISCON && m_syncErrorLogTimer.IsTimePast())
  {
    m_syncErrorLogTimer.Set(1000ms);
    CLog::Log(LOGDEBUG, LOGAUDIO,
              "CVideoPlayerAudio:: syncerror:{:.1f}ms settle:{} level:{:d}",
              m_audioSink.GetSyncError() / 1000.0,
              m_disconSettleTimer.IsTimePast() ? "past" : "armed", GetLevel());
  }

  if (m_synctype == SYNC_DISCON && m_disconSettleTimer.IsTimePast())
  {
    double syncerror = m_audioSink.GetSyncError();

    // The outer gate MUST stay wider than ErrorAdjust's correction step.
    // On the vsync-clock path ErrorAdjust answers a tripped gate with a WHOLE
    // video frame (m_frameTime; 41.7ms at 23.976) - see CDVDClock::ErrorAdjust.
    // So a gate narrower than a frame leaves the residual sitting next to the
    // OPPOSITE edge and the loop can never settle.
    //
    // b10c7e9eb7 tightened this to +20/-27ms and produced exactly that: a
    // permanent sawtooth on DTS passthrough - error walks to -27ms, takes
    // -41.7ms to +14.7ms, walks to +20ms, takes +41.7ms back to -21.7ms, for
    // ~12 corrections/hour, each one a visible frame of A/V desync. Measured
    // on-box 2026-08-03 over a 50-minute title.
    //
    // Upstream and CE21 (avdvplus, pannal) use this plain 50ms gate and do NOT
    // show the defect: 50 - 41.7 = 8.3ms residual, i.e. it lands near zero and
    // the next correction is a whole drift-cycle away. DTS is the codec that
    // exposes it because TrueHD gets sub-frame accuracy from the MAT packer's
    // sample offset and AC3/E-AC3 errors stay small.
    //
    // DO NOT narrow this below m_frameTime again without re-testing a DTS title
    // end to end. The audio-behind drift that b10c7e9eb7 set out to shorten is
    // the lesser evil: it is static, whereas the sawtooth is visible motion.
    if (std::abs(syncerror) > DVD_MSEC_TO_TIME(m_disconAdjustTimeMs))
    {
      double correction = m_pClock->ErrorAdjust(syncerror, "CVideoPlayerAudio::OutputPacket");
      if (correction != 0)
      {
        m_audioSink.SetSyncErrorCorrection(-correction);
        m_disconAdjustCounter++;
        CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayerAudio:: sync error correctiom:{:.3f}", correction / DVD_TIME_BASE);
      }
    }
  }
  CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayerAudio::OutputPacket: pts:{:.3f} curr_pts:{:.3f} clock:{:.3f} level:{:d}",
    audioframe.pts / DVD_TIME_BASE, m_info.pts / DVD_TIME_BASE, m_pClock->GetClock() / DVD_TIME_BASE, GetLevel());

  if (audioframe.padBefore > 0 && !audioframe.passthrough && audioframe.framesOut == 0)
  {
    // a gap in the labels at a timeline correction: silence before the frame
    DVDAudioFrame silence = audioframe;
    const double rate = audioframe.format.m_sampleRate;
    silence.nb_frames = static_cast<unsigned int>(std::llround(audioframe.padBefore * rate / DVD_TIME_BASE));
    silence.duration = silence.nb_frames * DVD_TIME_BASE / rate;
    silence.pts = audioframe.pts - silence.duration;
    silence.padBefore = 0;
    m_boundarySilence.assign(static_cast<size_t>(silence.nb_frames) * audioframe.framesize, 0);
    for (unsigned int i = 0; i < silence.planes; i++)
      silence.data[i] = m_boundarySilence.data();
    if (silence.nb_frames && m_worker)
    {
      // written ahead of the frame, across wakes
      silence.framesOut = 0;
      m_padFrame = silence;
      m_padPending = true;
    }
    else if (silence.nb_frames)
      m_audioSink.AddPackets(silence);
    audioframe.padBefore = 0;
  }
  if (m_padPending)
  {
    const unsigned int written = m_audioSink.AddPackets(m_padFrame);
    m_padFrame.framesOut += written;
    if (written)
      m_pendingProgressAt = std::chrono::steady_clock::now();
    if (m_padFrame.framesOut < m_padFrame.nb_frames)
      return written > 0;
    m_padPending = false;
  }

  int framesOutput = m_audioSink.AddPackets(audioframe);
  if (m_syncState == IDVDStreamPlayer::SYNC_STARTING && m_startFirstPts == DVD_NOPTS_VALUE &&
      framesOutput > 0 && audioframe.hasTimestamp)
    m_startFirstPts = audioframe.pts;

  // guess next pts
  m_audioClock += audioframe.duration * ((double)framesOutput / audioframe.nb_frames);

  // LAV PCM: advance the output clock by the actual duration output
  if (m_lavStylePcmSyncEnabled && !audioframe.passthrough && IsValidPts(m_pcmOutputClock))
  {
    double durationOutput =
        audioframe.duration * (static_cast<double>(framesOutput) / audioframe.nb_frames);
    m_pcmOutputClock += durationOutput;
  }

  audioframe.framesOut += framesOutput;
  if (framesOutput > 0)
    m_pendingProgressAt = std::chrono::steady_clock::now();

  // signal to our parent that we have initialized (the worker at a frame's
  // end, where the blocking write always is: the start pts and cache agree)
  if (m_syncState == IDVDStreamPlayer::SYNC_STARTING &&
      (!m_worker || audioframe.framesOut >= audioframe.nb_frames || m_startOnPartial))
  {
    m_startOnPartial = false;
    double cachetotal = m_audioSink.GetCacheTotal();
    double cachetime = m_audioSink.GetCacheTime();
    if (cachetime >= cachetotal * 0.75)
    {
      m_syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
      m_stalled = false;
      SStartMsg msg;
      msg.player = VideoPlayer_AUDIO;
      msg.cachetotal = m_audioSink.GetMaxDelay() * DVD_TIME_BASE;
      msg.cachetime = m_audioSink.GetDelay();
      msg.timestamp =
          (audioframe.hasTimestamp || m_hasAudioTimestamp) ? audioframe.pts : DVD_NOPTS_VALUE;
      msg.firstTimestamp = m_startFirstPts;
      m_messageParent.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, msg));

      m_streaminfo.channels = audioframe.format.m_channelLayout.Count();
      m_processInfo.SetAudioChannels(audioframe.format.m_channelLayout);
      m_processInfo.SetAudioSampleRate(audioframe.format.m_sampleRate);
      m_processInfo.SetAudioBitsPerSample(audioframe.bits_per_sample);
      m_processInfo.SetAudioDecoderName(m_pAudioCodec->GetName());
      m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));
    }
  }

  // the worker: no progress when the sink took nothing (it waits for a buffer)
  return !m_worker || framesOutput > 0;
}

void CVideoPlayerAudio::SetSyncType(bool passthrough)
{
  if (passthrough && m_synctype == SYNC_RESAMPLE)
    m_synctype = SYNC_DISCON;

  //if SetMaxSpeedAdjust returns false, it means no video is played and we need to use clock feedback
  double maxspeedadjust = 0.0;
  if (m_synctype == SYNC_RESAMPLE)
    maxspeedadjust = m_maxspeedadjust;

  m_pClock->SetMaxSpeedAdjust(maxspeedadjust);

  if (m_synctype != m_prevsynctype)
  {
    const char *synctypes[] = {"clock feedback", "resample", "invalid"};
    int synctype = (m_synctype >= 0 && m_synctype <= 1) ? m_synctype : 2;
    CLog::Log(LOGDEBUG, "CVideoPlayerAudio:: synctype set to {}: {}", m_synctype,
              synctypes[synctype]);
    m_prevsynctype = m_synctype;
    if (m_synctype == SYNC_RESAMPLE)
      m_audioSink.SetResampleMode(1);
    else
      m_audioSink.SetResampleMode(0);
  }
}

void CVideoPlayerAudio::OnExit()
{
#ifdef TARGET_WINDOWS
  CoUninitialize();
#endif

  CLog::Log(LOGINFO, "thread end: CVideoPlayerAudio::OnExit()");
}

bool CVideoPlayerAudio::KeepsOutput()
{
  IAE* ae = CServiceBroker::GetActiveAE();
  return ae && ae->KeepsOutputAcrossDisplayReset();
}

bool CVideoPlayerAudio::HeldForDisplay() const
{
  return m_displayHold;
}

void CVideoPlayerAudio::ClearDisplayHoldFrom()
{
  if (!m_displayHoldTaken)
    return;
  m_displayHoldTaken = false;
  m_pClock->SetHoldFrom(0.0);
}

bool CVideoPlayerAudio::IsPlayingSpeed(int speed)
{
  return speed != DVD_PLAYSPEED_PAUSE &&
         m_processInfo.IsTempoAllowed(static_cast<float>(speed) / DVD_PLAYSPEED_NORMAL);
}

void CVideoPlayerAudio::SetSpeed(int speed)
{
  if(m_messageQueue.IsInited())
    m_messageQueue.Put(std::make_shared<CDVDMsgInt>(CDVDMsg::PLAYER_SETSPEED, speed), 1);
  else
    m_speed = speed;
}

void CVideoPlayerAudio::Flush(bool sync)
{
  // Before the Put: the audio thread releases this when it handles the
  // GENERAL_FLUSH, and an idle thread can do that before a later store lands,
  // which would leave the abort set for the rest of the session.
  m_audioSink.AbortCreate(true);
  m_messageQueue.Flush();
  m_messageQueue.Put(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_FLUSH, sync), 1);

  m_audioSink.AbortAddPackets();
}

bool CVideoPlayerAudio::AcceptsData() const
{
  bool full = m_messageQueue.IsFull();
  return !full;
}

bool CVideoPlayerAudio::SwitchCodecIfNeeded()
{
  if (m_displayReset)
    CLog::Log(LOGINFO, "CVideoPlayerAudio: display reset occurred, checking for passthrough");
  else
    CLog::Log(LOGDEBUG, "CVideoPlayerAudio: stream props changed, checking for passthrough");

  m_displayReset = false;

  bool allowpassthrough = !OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK);
  if (m_synctype == SYNC_RESAMPLE)
    allowpassthrough = false;

  CAEStreamInfo::DataType streamType = m_audioSink.GetPassthroughStreamType(
      m_streaminfo.codec, m_streaminfo.samplerate, m_streaminfo.profile);
  std::unique_ptr<CDVDAudioCodec> codec = CDVDFactoryCodec::CreateAudioCodec(
      m_streaminfo, m_processInfo, allowpassthrough, m_processInfo.AllowDTSHDDecode(), streamType);

  if (!codec || codec->NeedPassthrough() == m_pAudioCodec->NeedPassthrough())
  {
    // passthrough state has not changed
    return false;
  }

  m_pAudioCodec = std::move(codec);
  m_hasAudioTimestamp = false;

  // LAV Audio: configure sync on the freshly created codec (passthrough only)
  ConfigureLavAudioSync();
  // ...and the PCM jitter tracker, decided at OpenStream from the codec that
  // was open then: a stream that opened as passthrough and a display reset
  // switched to decoded PCM would otherwise play without it. The new codec's
  // clock starts from the next valid timestamp.
  m_lavStylePcmSyncEnabled =
      !m_pAudioCodec->NeedPassthrough() && !m_processInfo.IsRealtimeStream();
  m_pcmResyncTimestamp = true;

  return true;
}

void CVideoPlayerAudio::ConfigureLavAudioSync()
{
  if (!m_pAudioCodec || !m_pAudioCodec->NeedPassthrough())
    return;

  auto* passthroughCodec = dynamic_cast<CDVDAudioCodecPassthrough*>(m_pAudioCodec.get());
  if (!passthroughCodec)
    return;

  // LAV Audio is always on in this build, but its internal-clock model is not
  // appropriate for realtime/live streams (e.g. live PVR): those keep stock
  // passthrough behavior. Kodi already steers realtime audio to the resample
  // path and disables passthrough in SwitchCodecIfNeeded(), so a realtime
  // passthrough codec should not normally reach here - this check is a guard to
  // make sure the LAV path is never enabled for a realtime stream regardless.
  const bool enable = !m_processInfo.IsRealtimeStream();
  passthroughCodec->SetLavStyleSyncEnabled(enable);
  if (!enable)
    return;

  CLog::LogF(LOGDEBUG, "LAV Audio passthrough internal-clock retiming active");

  // If the codec is (re)created while playback is already in sync (e.g. a
  // display reset that flips passthrough), rebase its internal clock to the
  // master clock now so it does not latch onto a stale demuxer PTS.
  if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC && m_pClock)
    passthroughCodec->SyncToResyncPts(m_pClock->GetClock() + m_audioSink.GetDelay());
}

std::string CVideoPlayerAudio::GetPlayerInfo()
{
  std::unique_lock lock(m_info_section);
  return m_info.info;
}

int CVideoPlayerAudio::GetAudioChannels()
{
  return m_streaminfo.channels;
}

bool CVideoPlayerAudio::IsPassthrough() const
{
  std::unique_lock lock(m_info_section);
  return m_info.passthrough;
}
