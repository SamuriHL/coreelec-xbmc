/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "VideoPlayerVideo.h"

#include "cores/VideoPlayer/BDStageTrace.h"

#include "DVDCodecs/DVDCodecUtils.h"
#include "DVDCodecs/DVDFactoryCodec.h"
#include "DVDCodecs/Overlay/DVDOverlay.h"
#include "DVDCodecs/Video/DVDVideoCodecFFmpeg.h"
#include "ServiceBroker.h"
#include "cores/VideoPlayer/Interface/DemuxPacket.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "filesystem/File.h"
#include "utils/AMLUtils.h"
#include "utils/MathUtils.h"
#include "utils/PresentationTimeline.h"
#include "utils/StringUtils.h"
#include "utils/TimeUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"
#include "windowing/amlogic/DisplayState.h"
#include "windowing/amlogic/ThreadRole.h"

#include "platform/linux/SysfsPath.h"

#include <algorithm>
#include <iomanip>

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <iterator>
#include <memory>
#include <cstring>
#include <mutex>
#include <numeric>
#include <sstream>
#include <chrono>
#include <cmath>
#include <cstdint>

#if defined(HAS_LIBAMCODEC)
#include "windowing/amlogic/GraphicsTick.h" // GT-D15: the video path's log queue
#endif

using namespace std::chrono_literals;

class CDVDMsgVideoCodecChange : public CDVDMsg
{
public:
  CDVDMsgVideoCodecChange(const CDVDStreamInfo& hints,
                          std::unique_ptr<CDVDVideoCodec> codec,
                          bool hwDecoder)
    : CDVDMsg(GENERAL_STREAMCHANGE), m_codec(std::move(codec)), m_hints(hints), m_hwDecoder(hwDecoder)
  {}
  ~CDVDMsgVideoCodecChange() override = default;

  std::unique_ptr<CDVDVideoCodec> m_codec;
  CDVDStreamInfo  m_hints;
  bool m_hwDecoder;
};

CVideoPlayerVideo::CVideoPlayerVideo(CDVDClock* pClock,
                                     CDVDOverlayContainer* pOverlayContainer,
                                     CDVDMessageQueue& parent,
                                     CRenderManager& renderManager,
                                     CProcessInfo& processInfo,
                                     double messageQueueTimeSize)
  : CThread("VideoPlayerVideo"),
    IDVDStreamPlayerVideo(processInfo),
    m_messageQueue("video"),
    m_messageParent(parent),
    m_renderManager(renderManager)
{
  m_pClock = pClock;
  m_pOverlayContainer = pOverlayContainer;
  m_speed = DVD_PLAYSPEED_NORMAL;

  m_bRenderSubs = false;
  m_paused = false;
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  m_iSubtitleDelay = 0;
  m_iLateFrames = 0;
  m_iDroppedRequest = 0;
  m_fForcedAspectRatio = 0;

  // queue data size is dynamical changed by stream
  m_messageQueue.SetMaxDataSize(LvLVideoMIN);
  m_messageQueue.SetMaxTimeSize(messageQueueTimeSize);

  m_iDroppedFrames = 0;
  m_fFrameRate = 25;
  m_fStableFrameRate = 0.0;
  m_iFrameRateCount = 0;
  m_bAllowDrop = false;
  m_iFrameRateErr = 0;
  m_iFrameRateLength = 0;
  m_bFpsInvalid = false;
}

CVideoPlayerVideo::~CVideoPlayerVideo()
{
  m_bAbortOutput = true;
  StopThread();
}

double CVideoPlayerVideo::GetOutputDelay()
{
  double time = m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET);
  if( m_fFrameRate )
    time = (time * DVD_TIME_BASE) / m_fFrameRate;
  else
    time = 0.0;

  if( m_speed != 0 )
    time = time * DVD_PLAYSPEED_NORMAL / abs(m_speed);

  return time;
}

bool CVideoPlayerVideo::OpenStream(CDVDStreamInfo hint)
{
  if (hint.flags & AV_DISPOSITION_ATTACHED_PIC)
    return false;
  if (!hint.extradata)
  {
    // codecs which require extradata
    // clang-format off
    if (hint.codec == AV_CODEC_ID_NONE ||
        hint.codec == AV_CODEC_ID_MPEG1VIDEO ||
        hint.codec == AV_CODEC_ID_MPEG2VIDEO ||
        (hint.codec == AV_CODEC_ID_H264 && (hint.codec_tag == 0 || hint.codec_tag == MKTAG('a','v','c','1') || hint.codec_tag == MKTAG('a','v','c','2'))) ||
        hint.codec == AV_CODEC_ID_HEVC ||
        hint.codec == AV_CODEC_ID_MPEG4 ||
        hint.codec == AV_CODEC_ID_WMV3 ||
        hint.codec == AV_CODEC_ID_VC1)
    {
      CLog::LogF(LOGERROR, "Codec id {} require extradata.", hint.codec);
      return false;
    }
    // clang-format on
  }

  CLog::Log(LOGINFO, "Creating video codec: {}", avcodec_get_name(hint.codec));
  hint.pClock = m_pClock;

  if (m_messageQueue.IsInited())
  {
    if (m_pVideoCodec && !m_processInfo.IsVideoHwDecoder())
    {
      hint.codecOptions |= CODEC_ALLOW_FALLBACK;
    }

    bool hwDecoder = false;
    std::unique_ptr<CDVDVideoCodec> codec =
        CDVDFactoryCodec::CreateVideoCodec(hint, m_processInfo, &hwDecoder);
    if (!codec)
    {
      CLog::Log(LOGINFO, "CVideoPlayerVideo::OpenStream - could not open video codec");
    }

    SendMessage(std::make_shared<CDVDMsgVideoCodecChange>(hint, std::move(codec), hwDecoder), 0);
  }
  else
  {
    m_processInfo.ResetVideoCodecInfo();
    hint.codecOptions |= CODEC_ALLOW_FALLBACK;

    bool hwDecoder = false;
    std::unique_ptr<CDVDVideoCodec> codec =
        CDVDFactoryCodec::CreateVideoCodec(hint, m_processInfo, &hwDecoder);
    if (!codec)
    {
      CLog::Log(LOGERROR, "CVideoPlayerVideo::OpenStream - could not open video codec");
      return false;
    }

    OpenStream(hint, std::move(codec), hwDecoder);
    CLog::Log(LOGINFO, "Creating video thread");
    m_messageQueue.Init();
    m_flushesQueued = 0;
    m_processInfo.SetLevelVQ(0);
    Create();
  }
  return true;
}

void CVideoPlayerVideo::OpenStream(CDVDStreamInfo& hint,
                                   std::unique_ptr<CDVDVideoCodec> codec,
                                   bool hwDecoder)
{
  CLog::Log(LOGDEBUG, "CVideoPlayerVideo::OpenStream - open stream with codec: {}",
            avcodec_get_name(hint.codec));

  m_drainStarted = false;
  m_drainAbort = false;
  m_drainFlushed = false;
  m_ending = false;
  m_inputEnded = false;
  m_holdLast = false;

  m_processInfo.GetVideoBufferManager().ReleasePools();

  //reported fps is usually not completely correct
  if (hint.fpsrate && hint.fpsscale)
  {
    m_fFrameRate = DVD_TIME_BASE / CDVDCodecUtils::NormalizeFrameduration(
                                       (double)DVD_TIME_BASE * hint.fpsscale / hint.fpsrate);

    m_bFpsInvalid = false;
    m_processInfo.SetVideoFps(static_cast<float>(m_fFrameRate));
  }
  else
  {
    m_fFrameRate = 25;
    m_bFpsInvalid = true;
    m_processInfo.SetVideoFps(0);
  }

  // only a rate the stream declares: a measured one comes in after the start
  m_reclockArm = hint.reclockEligible && !m_bFpsInvalid;

  m_ptsTracker.ResetVFRDetection();
  ResetFrameRateCalc();
  m_cadence.count = 0;
  m_sharedDts = {};
  m_cadenceSnap = aml_presentation_validated();

  m_iDroppedRequest = 0;
  m_iLateFrames = 0;

  if( m_fFrameRate > 120 || m_fFrameRate < 5 )
  {
    CLog::Log(LOGERROR,
              "CVideoPlayerVideo::OpenStream - Invalid framerate {}, using forced 25fps and just "
              "trust timestamps",
              (int)m_fFrameRate);
    m_fFrameRate = 25;
  }

  // use aspect in stream if available
  if (hint.forced_aspect)
    m_fForcedAspectRatio = static_cast<float>(hint.aspect);
  else
    m_fForcedAspectRatio = 0.0f;

  if (m_pVideoCodec && m_pVideoCodec->Reconfigure(hint))
  {
    // reuse old decoder
    std::unique_lock lock(m_codecSwapLock);
    codec = std::move(m_pVideoCodec);
    hwDecoder = m_streamHwDecoder;
  }

  {
    std::unique_ptr<CDVDVideoCodec> previous;
    {
      std::unique_lock lock(m_codecSwapLock);
      previous = std::move(m_pVideoCodec);
    }
    // closes the decoder outside the lock: P's Flush never waits on it
    previous.reset();
  }

  if (!codec)
  {
    CLog::Log(LOGINFO, "Creating video codec: {}", avcodec_get_name(hint.codec));
    hint.pClock = m_pClock;
    hint.codecOptions |= CODEC_ALLOW_FALLBACK;
    codec = CDVDFactoryCodec::CreateVideoCodec(hint, m_processInfo, &hwDecoder);
    if (!codec)
    {
      CLog::Log(LOGERROR, "CVideoPlayerVideo::OpenStream - could not open video codec");
      m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_ABORT));
      StopThread();
    }
  }

  {
    std::unique_lock lock(m_codecSwapLock);
    m_pVideoCodec = std::move(codec);
  }
  // the progressive retry judges this stream on its own HW reading: nothing of the previous
  // stream's (a stale "progressive" with a stale interlace flag halved the next file's rate)
  m_streamHwDecoder = m_pVideoCodec && hwDecoder;
  m_vfmt.clear();
  // as ResetVideoCodecInfo does for a fresh open; the vfmt read sets it again
  m_processInfo.SetVideoInterlaced(false);
  m_retryProgressive = 0;
  // a decoder opened inside a pause or a display hold starts paused (P4-38)
  m_codecSpeedFix = aml_codec_speed_fix();
  if (m_pVideoCodec && m_codecSpeedFix)
    m_pVideoCodec->SetSpeed(CodecSpeed());
  // design 17: a decoder that can run without sleeping gets the stream worker
  // (a stream change on a running thread without its eventfd stays legacy)
  m_worker = m_pVideoCodec && aml_presentation_validated() &&
             !XFILE::CFile::Exists("special://profile/streamsplit_video_off") &&
             !(IsRunning() && m_wakeFd < 0) && m_pVideoCodec->SetNonBlocking(true);
  // a reused decoder left non-blocking by a previous stream must sleep again
  if (!m_worker && m_pVideoCodec)
    m_pVideoCodec->SetNonBlocking(false);
  m_hints = hint;
  m_stalled = m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET) == 0;
  SetStillHeld(false);
  m_rewindStalled = false;
  m_packets.clear();
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  m_renderManager.ShowVideo(false);
  DiagStart();
}

void CVideoPlayerVideo::CloseStream(bool bWaitForBuffers)
{
  // wait until buffers are empty
  if (bWaitForBuffers && m_speed > 0 && m_drainHeldHook)
  {
    // rp-review 12-12 player_core #6: a hooked drain (a real loss path session) ends on events,
    // not timers. The VIDEO_DRAIN BeginDrain queues behind the segment's last packet is the end
    // marker: m_drained is set once V has taken every message before it and the decoder has
    // handed out its last picture (V holds the drain itself while the clock is paused). The wait
    // also ends at a stop (AbortDrain, the queue's abort, the hook's ABORT), a next file (ABORT),
    // OnExit's real freeze (END) and V's exit. The hook runs RESUME, so it is polled. The drain
    // flag makes V take the tail whatever it asks for, as WaitUntilEmpty's did.
    BeginDrain();
    m_messageQueue.SetDrain(true);
    const auto since = std::chrono::steady_clock::now();
    const double queued = m_messageQueue.GetTimeSize();
    CLog::Log(LOGINFO, "CVideoPlayerVideo::CloseStream - drain begins, {:.2f}s queued, {} bytes", queued,
              m_messageQueue.GetDataSize());
    const char* why = nullptr;
    while (!m_drained.Wait(20ms))
    {
      if (m_drainAbort || m_messageQueue.ReceivedAbortRequest())
        why = "stop";
      else if (!IsRunning())
        why = "the video thread ended";
      else if (const EDrainHeld hooked = m_drainHeldHook(); hooked == EDrainHeld::END)
        why = "hook END";
      else if (hooked == EDrainHeld::ABORT)
        why = "hook ABORT";
      if (why)
        break;
    }
    m_messageQueue.SetDrain(false);
    if (!why)
      why = m_drainAbort ? "stop" : "drained";
    CLog::Log(LOGINFO,
              "CVideoPlayerVideo::CloseStream - drain ended ({}) after {} ms, {:.2f}s queued",
              why,
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - since)
                  .count(),
              queued);
  }
  else if (bWaitForBuffers && m_speed > 0)
  {
    BeginDrain();
    // a display mode change pauses the clock mid-drain; that is not a stall
    m_messageQueue.WaitUntilEmpty([this] { return m_pClock->IsPaused(); });

    // The queue empties when the drain message is taken, while the segment's
    // last pictures are still inside the decoder: wait for the drain itself.
    XbmcThreads::EndTime<> timer(3000ms);
    XbmcThreads::EndTime<> heldBudget(30000ms); // a display that never comes back
    while (!m_drained.Wait(20ms))
    {
      if (m_drainAbort || m_messageQueue.ReceivedAbortRequest() || !IsRunning())
        break;
      if (m_pClock->IsPaused() && !heldBudget.IsTimePast())
        timer.Set(3000ms);
      else if (timer.IsTimePast())
      {
        CLog::Log(LOGWARNING, "CVideoPlayerVideo::CloseStream - drain not finished after 3s");
        break;
      }
    }
  }
  m_drainStarted = false;

  m_messageQueue.Abort();

  // wait for decode_video thread to end
  CLog::Log(LOGINFO, "waiting for video thread to exit");

  m_bAbortOutput = true;
  StopThread();

  m_messageQueue.End();
  m_flushesQueued = 0;

  CLog::Log(LOGINFO, "deleting video codec");
  m_pVideoCodec.reset();

  if (m_picture.videoBuffer)
  {
    m_picture.videoBuffer->Release();
    m_picture.videoBuffer = nullptr;
  }
}

void CVideoPlayerVideo::BeginDrain()
{
  if (m_drainStarted.exchange(true))
    return;
  m_drained.Reset();
  SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::VIDEO_DRAIN, false), 0);
}

void CVideoPlayerVideo::AbortDrain()
{
  m_drainAbort = true;
  m_drained.Set();
}

double CVideoPlayerVideo::BeginDrainState()
{
  // rp-review 12-12 player_core #6 step 3: P's segment drain state. The VIDEO_DRAIN BeginDrain
  // queues behind the segment's last packet is the tail marker; m_drained is set once V took
  // every message before it and the decoder handed out its last picture (V holds it while the
  // clock is paused). P keeps running and reads it (DrainStateTail), then closes the stream
  BeginDrain();
  m_messageQueue.SetDrain(true);
  m_drainStateSince = std::chrono::steady_clock::now();
  m_drainStateQueued = m_messageQueue.GetTimeSize();
  CLog::Log(LOGINFO, "CVideoPlayerVideo::CloseStream - drain begins, {:.2f}s queued, {} bytes",
            m_drainStateQueued, m_messageQueue.GetDataSize());
  return m_drainStateQueued;
}

bool CVideoPlayerVideo::DrainStateTail()
{
  // a stop's AbortDrain sets it too: not a tail
  return m_drained.Signaled() && !m_drainAbort;
}

void CVideoPlayerVideo::EndDrainState(const char* why)
{
  m_messageQueue.SetDrain(false);
  CLog::Log(LOGINFO,
            "CVideoPlayerVideo::CloseStream - drain ended ({}) after {} ms, {:.2f}s queued", why,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - m_drainStateSince)
                .count(),
            m_drainStateQueued);
}

bool CVideoPlayerVideo::AcceptsData() const
{
  bool full = m_messageQueue.IsFull();
  return !full;
}

bool CVideoPlayerVideo::HasData() const
{
  bool ret;

  if (!(ret = (m_messageQueue.GetDataSize() > 0)))
  {
    if (m_pVideoCodec && m_processInfo.IsVideoHwDecoder())
      ret = m_pVideoCodec->GetDataLevel() > 0;
  }

  return ret;
}

bool CVideoPlayerVideo::IsInited() const
{
  return m_messageQueue.IsInited();
}

inline void CVideoPlayerVideo::SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority)
{
  if (pMsg->IsType(CDVDMsg::VIDEO_DRAIN) && std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value)
    m_ending = true;
  m_messageQueue.Put(pMsg, priority);
  m_processInfo.SetLevelVQ(m_messageQueue.GetLevel());
}

inline void CVideoPlayerVideo::SendMessageBack(const std::shared_ptr<CDVDMsg>& pMsg, int priority)
{
  m_messageQueue.PutBack(pMsg, priority);
  m_processInfo.SetLevelVQ(m_messageQueue.GetLevel());
}

inline void CVideoPlayerVideo::FlushMessages()
{
  m_messageQueue.Flush();
  m_processInfo.SetLevelVQ(m_messageQueue.GetLevel());
}

inline MsgQueueReturnCode CVideoPlayerVideo::GetMessage(std::shared_ptr<CDVDMsg>& pMsg,
                                                        std::chrono::milliseconds timeout,
                                                        int& priority)
{
  MsgQueueReturnCode ret = m_messageQueue.Get(pMsg, timeout, priority);
  m_processInfo.SetLevelVQ(m_messageQueue.GetLevel());
  return ret;
}

void CVideoPlayerVideo::Process()
{
  OUTPUT::SetThreadRole("V");
  CLog::Log(LOGINFO, "running thread: video_thread");

  double pts = 0;
  double frametime = (double)DVD_TIME_BASE / m_fFrameRate;

  bool bRequestDrop = false;
  int iDropDirective;
  bool onlyPrioMsgs = false;

  m_vfmt.clear();
  // every fifth packet of these asks for the format, "null" until the first frame is judged
  constexpr int VFMT_CHECK_PACKETS = 51;
  int vfmtCheckCount = 0;

  m_videoStats.Start();
  m_droppingStats.Reset();
  m_iDroppedFrames = 0;
  m_rewindStalled = false;
  m_outputSate = OUTPUT_NORMAL;

  if (aml_presentation_validated())
  {
    m_wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m_wakeFd >= 0)
    {
      m_messageQueue.SetWakeFd(m_wakeFd);
      m_renderManager.SetWorkerWakeFd(m_wakeFd);
    }
  }
  if (m_wakeFd < 0 && m_worker)
  {
    m_worker = false;
    m_pVideoCodec->SetNonBlocking(false);
  }
  m_idleSince = std::chrono::steady_clock::now();
  bool realtime = false;

  while (!m_bStop)
  {
    // a stream change can leave worker mode (and enter it again)
    if (m_worker != realtime)
    {
      realtime = m_worker;
      if (const int rt = SetStreamWorkerScheduling(realtime))
        CLog::Log(LOGWARNING, "CVideoPlayerVideo - real-time scheduling refused: {}",
                  strerror(rt));
    }
    if (m_worker)
      WorkerDuties();

    auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::duration<double, std::micro>(m_stalled ? frametime : frametime * 10));
    int iPriority = 0;

    if (m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
      iPriority = 1;

    if (m_paused)
      iPriority = 1;

    if (onlyPrioMsgs)
    {
      iPriority = 1;
      timeout = 1ms;
    }

    // the worker takes no packet, not even a replay, while a barrier, a drain
    // or the forced start picture is pending, nor until the decoder's next
    // poll after a refusal
    bool noData = false;
    if (m_worker)
    {
      const auto now = std::chrono::steady_clock::now();
      if (m_pendingSync || m_draining || m_startPendingGen >= 0 || now < m_feedBlockedUntil ||
          now < m_collectHoldoffUntil || now < m_outputRetryAt ||
          (m_outputSate == OUTPUT_AGAIN && m_picture.videoBuffer))
      {
        iPriority = 1;
        noData = true;
      }
    }

    std::shared_ptr<CDVDMsg> pMsg;
    MsgQueueReturnCode ret = m_worker ? WorkerGetMessage(pMsg, timeout, iPriority, noData)
                                      : GetMessage(pMsg, timeout, iPriority);

    onlyPrioMsgs = false;

    if (MSGQ_IS_ERROR(ret))
    {
      if (!m_messageQueue.ReceivedAbortRequest())
        CLog::Log(LOGERROR, "MSGQ_IS_ERROR returned true ({})", ret);

      break;
    }
    else if (ret == MSGQ_TIMEOUT)
    {
      if (m_worker)
      {
        const auto now = std::chrono::steady_clock::now();
        // the forced start picture first, and the duties' hold-offs
        if (m_startPendingGen >= 0 || now < m_collectHoldoffUntil || now < m_outputRetryAt)
          continue;
        if (m_draining)
        {
          WorkerDrainStep(frametime, pts);
          continue;
        }
      }
      if (m_outputSate == OUTPUT_AGAIN &&
          m_picture.videoBuffer)
      {
        m_outputSate = OutputPicture(&m_picture);
        // a picture held for a render buffer is the worker's steady state, not
        // the blocking wait's timeout
        if (m_processInfo.IsVideoHwDecoder() && !m_worker)
        {
          vfmtCheckCount = VFMT_CHECK_PACKETS;
          CLog::Log(LOGDEBUG, "CVideoPlayerVideo - OUTPUT_AGAIN - vfmt, interlace should be checked.");
        }
        if (m_outputSate == OUTPUT_AGAIN)
        {
          onlyPrioMsgs = true;
          continue;
        }
        m_idleSince = std::chrono::steady_clock::now();
      }
      // don't ask for a new frame if we can't deliver it to renderer
      else if ((m_speed != DVD_PLAYSPEED_PAUSE ||
                m_processInfo.IsFrameAdvance() ||
                m_syncState != IDVDStreamPlayer::SYNC_INSYNC) && !m_paused)
      {
        if (ProcessDecoderOutput(frametime, pts))
        {
          onlyPrioMsgs = true;
          continue;
        }
      }

      // if we only wanted priority messages, this isn't a stall
      if (iPriority)
        continue;

      // a start held for the output mode, or in its scheduled lead, has its
      // clock paused on purpose (at 50/60 fps the timeout, 10 frames, is
      // shorter than the 350 ms lead)
      int64_t startNs = 0;
      double startClock = 0.0;
      if (m_startHeld || m_pClock->GetPendingStart(startNs, startClock))
        continue;

      // 5.E2-9c D6: m_picture holds a withheld picture, which must not be shown as a still
      if (m_txNoPictureUntilNs.load() && m_syncState == IDVDStreamPlayer::SYNC_STARTING)
        continue;

      // an output wake, not the stall timeout
      if (m_worker && !m_workerTimedOut)
        continue;

      // a start whose first data is still on its way: a drain now would end it without a picture,
      // and the sound would start over a frozen one
      if (m_syncState == IDVDStreamPlayer::SYNC_STARTING && PlainReadBlocked(timeout))
      {
        m_idleSince = std::chrono::steady_clock::now();
        continue;
      }

      // issue 27: a plain input's read blocked for longer than this timeout, with a stall judged
      // and the freeze on here, is a starvation, not a still: the last picture holds, as on a
      // real player (the repeats' invented pts, 4 frames on, put the resume ahead of the real
      // frames still in the decoder). Held until the next packet or a flush.
      // at the end of a file nothing is repeated once the audio is done: until then the repeats
      // carry the subtitles
      if ((m_inputEnded && m_holdLast) ||
          (!m_stalled && (m_stillHeld || StarveHoldsPicture(timeout))))
      {
        m_idleSince = std::chrono::steady_clock::now();
        continue;
      }

      //Okey, start rendering at stream fps now instead, we are likely in a stillframe
      if (!m_stalled)
      {
        // squeeze pictures out
        while (!m_bStop && m_pVideoCodec)
        {
          m_pVideoCodec->SetCodecControl(DVD_CODEC_CTRL_DRAIN);
          if (!ProcessDecoderOutput(frametime, pts) || m_processInfo.IsVideoHwDecoder())
            break;
        }

        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - Stillframe detected, switching to forced {:f} fps",
                  m_fFrameRate);
        LogStillEntry(timeout);
        m_stalled = true;
        pts += frametime * 4;
      }

      // Waiting timed out, output last picture
      if (m_picture.videoBuffer)
      {
        m_picture.pts = pts;
        m_outputSate = OutputPicture(&m_picture);
        pts += frametime;
      }
      m_idleSince = std::chrono::steady_clock::now();

      continue;
    }

    if (pMsg->IsType(CDVDMsg::GENERAL_SYNCHRONIZE))
    {
      auto sync = std::static_pointer_cast<CDVDMsgGeneralSynchronize>(pMsg);
      // the worker registers its arrival and checks the barrier as a duty
      const bool synced = sync->Wait(m_worker ? 0ms : 100ms, SYNCSOURCE_VIDEO);
      if (synced)
      {
        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::GENERAL_SYNCHRONIZE");
      }
      else if (m_worker)
        m_pendingSync = sync;
      else
        SendMessage(pMsg, 1); /* push back as prio message, to process other prio messages */
      m_droppingStats.Reset();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESYNC))
    {
      pts = std::static_pointer_cast<CDVDMsgDouble>(pMsg)->m_value;

      m_syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_droppingStats.Reset();
      m_rewindStalled = false;
      m_renderManager.ShowVideo(true);

      CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::GENERAL_RESYNC({:f})", pts);
      if (m_processInfo.IsVideoHwDecoder())
      {
        vfmtCheckCount = VFMT_CHECK_PACKETS;
        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - OUTPUT_AGAIN - vfmt, interlace should be checked.");
      }
    }
    else if (pMsg->IsType(CDVDMsg::VIDEO_SET_ASPECT))
    {
      CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::VIDEO_SET_ASPECT");
      m_fForcedAspectRatio = static_cast<float>(*std::static_pointer_cast<CDVDMsgDouble>(pMsg));
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESET))
    {
      SetStillHeld(false);
      WorkerCancelStart();
      if(m_pVideoCodec)
        m_pVideoCodec->Reset();

      if (m_picture.videoBuffer)
      {
        m_picture.videoBuffer->Release();
        m_picture.videoBuffer = nullptr;
      }
      m_packets.clear();
      m_droppingStats.Reset();
      m_syncState = IDVDStreamPlayer::SYNC_STARTING;
      m_renderManager.ShowVideo(false);
      m_rewindStalled = false;
      DiagStart();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_SEGMENT_GEN))
    {
      m_renderManager.SetIncomingSegmentGen(
          static_cast<unsigned int>(std::static_pointer_cast<CDVDMsgInt>(pMsg)->m_value));
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_SEGMENT_RESET))
    {
      // Light counterpart of GENERAL_RESET for a seamless segment boundary:
      // drop the codec's per-segment state only. The current picture, the
      // queued packets, the sync state and the renderer are all left alone -
      // the stream runs continuously across this boundary, so releasing the
      // picture, restarting the sync handshake (SYNC_STARTING) or hiding video
      // (ShowVideo(false)) would themselves be the glitch we are avoiding.
      if (m_pVideoCodec)
        m_pVideoCodec->ResetSegmentState();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH)) // private message sent by (CVideoPlayerVideo::Flush())
    {
      bool sync = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;
      WorkerCancelStart();
      m_draining = false;
      m_dropping = false;
      m_feedBlockedUntil = {};
      m_collectHoldoffUntil = {};
      m_outputRetryAt = {};
      if(m_pVideoCodec)
        m_pVideoCodec->Reset();

      if (m_picture.videoBuffer)
      {
        m_picture.videoBuffer->Release();
        m_picture.videoBuffer = nullptr;
      }
      m_packets.clear();
      pts = 0;
      m_rewindStalled = false;

      m_ptsTracker.Flush();
      m_cadence.count = 0;
      m_sharedDts = {};
      //we need to recalculate the framerate
      //! @todo this needs to be set on a streamchange instead
      ResetFrameRateCalc();
      m_droppingStats.Reset();

      m_stalled = true;
      SetStillHeld(false);
      DiagStart();
      if (sync)
      {
        m_syncState = IDVDStreamPlayer::SYNC_STARTING;
        m_renderManager.ShowVideo(false);
      }

      m_renderManager.DiscardBuffer();
      FlushMessages();
      // FlushMessages takes only packets; the flushed stream's end-of-stream
      // drain (queued when the demuxer hit its end) goes with them
      m_messageQueue.Flush(CDVDMsg::VIDEO_DRAIN);
      m_drainStarted = false;
      m_drainFlushed = false;
      m_ending = false;
      m_inputEnded = false;
      m_holdLast = false;
      m_drained.Set();
      if (m_flushesQueued > 0)
        --m_flushesQueued;
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SETSPEED))
    {
      m_speed = std::static_pointer_cast<CDVDMsgInt>(pMsg)->m_value;
      if (m_pVideoCodec)
        m_pVideoCodec->SetSpeed(CodecSpeed());
      // 5.E2-6 (review L6): the gate's decoder hold ends with the speed START sends
      // (a pause queued before START, processed after it, is not the resume)
      if (m_txDecoderHeld && !m_renderManager.TxHoldsDecoder() &&
          CodecSpeed() != DVD_PLAYSPEED_PAUSE)
      {
        m_txDecoderHeld = false;
        CLog::Log(LOGINFO, "TXGATE codec speed resume (speed {})", m_speed);
      }

      m_droppingStats.Reset();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_STREAMCHANGE))
    {
      auto msg = std::static_pointer_cast<CDVDMsgVideoCodecChange>(pMsg);

      while (!m_bStop && m_pVideoCodec)
      {
        m_pVideoCodec->SetCodecControl(DVD_CODEC_CTRL_DRAIN);
        bool cont = ProcessDecoderOutput(frametime, pts);

        if (!cont)
          break;
        // a stream change drains in place (bounded by the decoder's drain);
        // the worker's decoder does not sleep there itself, and a picture
        // waiting for a buffer gets WaitForBuffer's 500 ms
        if (m_worker && m_lastDecoderState == CDVDVideoCodec::VC_NONE)
          CThread::Sleep(2ms);
        for (int i = 0; m_worker && m_outputSate == OUTPUT_AGAIN && m_picture.videoBuffer &&
                        i < 250 && !m_bStop;
             ++i)
        {
          CThread::Sleep(2ms);
          m_outputSate = OutputPicture(&m_picture);
        }
      }

      // a software stream's tail was armed by the new HW codec's flag: none of that count is the
      // next stream's
      if (!m_streamHwDecoder && vfmtCheckCount > 0)
      {
        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - stream change: vfmt check count {} of a software "
                  "stream dropped", vfmtCheckCount);
        vfmtCheckCount = 0;
      }
      OpenStream(msg->m_hints, std::move(msg->m_codec), msg->m_hwDecoder);
      msg->m_codec = NULL;
      if (m_picture.videoBuffer)
      {
        m_picture.videoBuffer->Release();
        m_picture.videoBuffer = nullptr;
      }
    }
    else if (pMsg->IsType(CDVDMsg::VIDEO_DRAIN) && m_worker)
    {
      // a drain is a state: one step per wake (WorkerDrainStep)
      BeginInputEnd(*pMsg);
      m_draining = true;
      m_workerOutputDue = true;
    }
    else if (pMsg->IsType(CDVDMsg::VIDEO_DRAIN))
    {
      BeginInputEnd(*pMsg);
      while (!m_bStop && m_pVideoCodec && !m_drainAbort && !m_drainFlushed)
      {
        // a paused clock (a display mode change) holds the output; the tail
        // has not ended, and the decoder is not starved
        if (m_pClock->IsPaused())
        {
          CThread::Sleep(20ms);
          continue;
        }
        // only a closing stream ends: the end-of-file path also sends VIDEO_DRAIN
        // at a transient empty read (a seek), after which input resumes
        m_pVideoCodec->SetCodecControl(DrainControl());
        if (ProcessDecoderOutput(frametime, pts))
          continue;
        // a paused clock (a display mode change) holds the tail; it has not ended
        if (m_pClock->IsPaused() && !m_drainAbort && !m_drainFlushed && !m_bStop)
        {
          CThread::Sleep(20ms);
          continue;
        }
        break;
      }
      m_ending = false;
      m_drained.Set();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_PAUSE))
    {
      m_paused = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;
      CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::GENERAL_PAUSE: {}", m_paused);
      // a display hold is a pause to the decoder too: its last-frame timer
      // must not count it (P4-38)
      if (m_pVideoCodec && m_codecSpeedFix)
        m_pVideoCodec->SetSpeed(CodecSpeed());
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_REQUEST_STATE))
    {
      SStateMsg msg;
      msg.player = VideoPlayer_VIDEO;
      msg.syncState = m_syncState;
      m_messageParent.Put(
          std::make_shared<CDVDMsgType<SStateMsg>>(CDVDMsg::PLAYER_REPORT_STATE, msg));
    }
    else if (pMsg->IsType(CDVDMsg::DEMUXER_PACKET))
    {
      DemuxPacket* pPacket = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacket();
      bool bPacketDrop = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacketDrop();

      if (m_stalled)
      {
        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - Stillframe left, switching to normal playback");
        m_stalled = false;
      }
      SetStillHeld(false);
      m_inputEnded = false;
      m_holdLast = false;
      m_dropping |= bPacketDrop;

      bRequestDrop = false;
      iDropDirective = CalcDropRequirement(pts);

      // Framerate calibration exists to avoid dropping frames during normal playback before we're
      // confident what the real framerate is. That doesn't apply during trick-play and
      // DROP_VERYlATE must not be silently disabled.
      if ((iDropDirective & DROP_VERYLATE) && (m_bAllowDrop || m_speed > DVD_PLAYSPEED_NORMAL) &&
          !bPacketDrop)
      {
        bRequestDrop = true;
      }
      if (iDropDirective & DROP_DROPPED)
      {
        m_iDroppedFrames++;
        m_ptsTracker.Flush();
      }
      if (m_messageQueue.GetDataSize() == 0 ||  m_speed < 0)
      {
        bRequestDrop = false;
        m_iDroppedRequest = 0;
        m_iLateFrames = 0;
      }

      int codecControl = 0;
      if (iDropDirective & DROP_BUFFER_LEVEL)
        codecControl |= DVD_CODEC_CTRL_HURRY;
      if (m_speed > DVD_PLAYSPEED_NORMAL)
        codecControl |= DVD_CODEC_CTRL_NO_POSTPROC;
      if (bPacketDrop)
        codecControl |= DVD_CODEC_CTRL_DROP;
      if (bRequestDrop)
        codecControl |= DVD_CODEC_CTRL_DROP_ANY;
      if (!m_renderManager.Supports(RENDERFEATURE_ROTATION))
        codecControl |= DVD_CODEC_CTRL_ROTATE;
      m_pVideoCodec->SetCodecControl(codecControl);

      if (m_pVideoCodec->AddData(*pPacket))
      {
        NoteSharedDts(*pPacket);
        // buffer packets so we can recover should decoder flush for some reason
        if (m_pVideoCodec->GetConvergeCount() > 0)
        {
          m_packets.emplace_back(pMsg, 0);
          if (m_packets.size() > m_pVideoCodec->GetConvergeCount() ||
              m_packets.size() * frametime > DVD_SEC_TO_TIME(10))
            m_packets.pop_front();
        }

        m_videoStats.AddSampleBytes(pPacket->iSize);
        UpdatePlayerInfo();

        if (ProcessDecoderOutput(frametime, pts))
        {
          onlyPrioMsgs = true;
        }

        if (vfmtCheckCount > 0 && --vfmtCheckCount % 5 == 0 && m_streamHwDecoder)
        {
          CSysfsPath frame_format{"/sys/class/deinterlace/di0/frame_format"};
          if (frame_format.Exists())
            m_vfmt = frame_format.Get<std::string>().value_or("");
          // Only update interlace state from vfmt when it gives a definitive answer.
          // For MBAFF content, the DI module transiently reports "progressive"
          // (reflecting current macroblock type), then falls back to "null".
          // Don't let a transient "progressive" clear interlace when the demuxer
          // flagged the stream as interlaced — the demuxer is authoritative for
          // the overall stream type, vfmt only for truly misidentified content.
          if (m_vfmt.size() > 4)
          {
            bool vfmtIsInterlaced = m_vfmt.compare("progressive") != 0;
            if (vfmtIsInterlaced || !m_hints.interlaced)
            {
              m_processInfo.SetVideoInterlaced(vfmtIsInterlaced);
              vfmtCheckCount = 0;
            }
          }
          CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::DEMUXER_PACKET - checking interlace vfmt: {}", m_vfmt);
        }
      }
      else
      {
        // the worker puts a refused replay back at its own priority (ahead of
        // the replays behind it) and takes no packet until the decoder's next poll
        SendMessageBack(pMsg, m_worker ? iPriority : 0);
        onlyPrioMsgs = true;
        if (m_worker)
        {
          std::chrono::microseconds retry =
              m_pVideoCodec->GetNextPoll(m_speed == DVD_PLAYSPEED_PAUSE);
          if (m_dropping)
            retry = std::min<std::chrono::microseconds>(retry, 1ms);
          m_feedBlockedUntil = std::chrono::steady_clock::now() + retry;
        }
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_DISPLAY_RESET))
    {
      CLog::Log(LOGINFO, "CVideoPlayerVideo: display reset occurred, clear skipped frames");
      m_renderManager.DisplayReset();
    }
  }

  LogWakeLateness();
  if (m_wakeFd >= 0)
  {
    // the writers stop under their own locks before the fd goes
    m_messageQueue.SetWakeFd(-1);
    m_renderManager.SetWorkerWakeFd(-1);
    WorkerCancelStart();
    close(m_wakeFd);
    m_wakeFd = -1;
  }
}

MsgQueueReturnCode CVideoPlayerVideo::WorkerGetMessage(std::shared_ptr<CDVDMsg>& pMsg,
                                                       std::chrono::milliseconds timeout,
                                                       int& priority,
                                                       bool noData)
{
  using namespace std::chrono;
  m_workerTimedOut = false;
  m_messageQueue.SetWakePriority(priority);
  for (;;)
  {
    // an event since the last poll is still pending, and wakes the next one
    MsgQueueReturnCode ret =
        noData ? m_messageQueue.GetControl(pMsg, priority) : GetMessage(pMsg, 0ms, priority);
    if (ret != MSGQ_TIMEOUT)
    {
      m_idleSince = steady_clock::now();
      return ret;
    }
    if (m_workerOutputDue)
    {
      m_workerOutputDue = false;
      return MSGQ_TIMEOUT;
    }

    // the stall timeout runs from the last message or picture (priority-only
    // waits are no stall)
    const auto now = steady_clock::now();
    auto due = now + duration_cast<steady_clock::duration>(
                         m_pVideoCodec ? m_pVideoCodec->GetNextPoll(m_speed == DVD_PLAYSPEED_PAUSE)
                                       : microseconds(40000));
    if (!priority)
    {
      const auto stall = m_idleSince + timeout;
      if (now >= stall)
      {
        // each stall wait is a full timeout, as a blocking Get is
        m_idleSince = now;
        m_workerTimedOut = true;
        return MSGQ_TIMEOUT;
      }
      due = std::min(due, stall);
    }
    // pictures dropped up to a seek's target have no frame rate to keep: the
    // decoder is fed as fast as it takes input
    else if (m_dropping && timeout <= 1ms)
      due = std::min(due, now + duration_cast<steady_clock::duration>(timeout));
    // while the output is held the decoder is not polled (as the blocking
    // loop slept or waited there): the hold's own end is the deadline
    const auto holdEnd = std::max(m_collectHoldoffUntil, m_outputRetryAt);
    if (holdEnd > now)
      due = holdEnd;
    if (m_startPendingGen >= 0)
      due = m_startPendingSince + 200ms;
    if (m_pendingSync)
      due = std::min(due, now + 10ms);
    if (m_feedBlockedUntil > now)
      due = std::min(due, m_feedBlockedUntil);

    struct pollfd fds[2] = {};
    int nfds = 0;
    fds[nfds].fd = m_wakeFd;
    fds[nfds++].events = POLLIN;
    const int pictureFd = (m_armPicture && m_outputSate != OUTPUT_AGAIN && m_startPendingGen < 0 &&
                           m_pVideoCodec)
                              ? m_pVideoCodec->GetPictureWakeFd()
                              : -1;
    if (pictureFd >= 0)
    {
      fds[nfds].fd = pictureFd;
      fds[nfds++].events = POLLIN;
    }
    const auto wait = duration_cast<microseconds>(due - now);
    const int waitMs =
        wait.count() <= 0 ? 0 : static_cast<int>((wait.count() + 999) / 1000);
    const int woken = poll(fds, nfds, waitMs);
    // 5.V3-1 (log only): a timed wake's lateness; the picture fd's wake at a start
    const auto polled = steady_clock::now();
    if (woken == 0 && waitMs > 0)
    {
      m_diagWakeLateDue.Add(duration_cast<microseconds>(polled - due).count());
      m_diagWakeLatePoll.Add(
          duration_cast<microseconds>(polled - (now + milliseconds(waitMs))).count());
    }
    else if (pictureFd >= 0 && (fds[1].revents & POLLIN) && m_diagStartFrames < START_FRAMES &&
             m_diagPictureReady == steady_clock::time_point{} && !DiagStartHeld())
      m_diagPictureReady = polled;
    // consumed before the state is read again: an event after this read wakes
    // the next poll
    uint64_t events = 0;
    [[maybe_unused]] ssize_t n = read(m_wakeFd, &events, sizeof(events));
    if (m_bStop)
      return MSGQ_TIMEOUT;
    // any wake or deadline: a message is taken first, else the output is tried once
    m_workerOutputDue = true;
    // a picture fd that woke is not armed again until a picture is taken
    m_armPicture = false;
  }
}

void CVideoPlayerVideo::SWakeLateness::Add(int64_t us)
{
  us = std::max<int64_t>(0, us);
  bins[std::min<int64_t>(us / WAKE_LATE_BIN_US, WAKE_LATE_BINS - 1)]++;
  maxUs = std::max(maxUs, us);
}

std::string CVideoPlayerVideo::SWakeLateness::Format(uint64_t& n) const
{
  n = 0;
  for (const uint32_t count : bins)
    n += count;
  const auto percentile = [&](uint64_t permille)
  {
    uint64_t below = 0;
    for (int bin = 0; bin < WAKE_LATE_BINS; bin++)
    {
      below += bins[bin];
      if (below * 1000 >= n * permille)
        return (bin + 1) * WAKE_LATE_BIN_US;
    }
    return WAKE_LATE_BINS * WAKE_LATE_BIN_US;
  };
  return StringUtils::Format("p50 <{} us p99 <{} us max {} us", percentile(500),
                             percentile(990), maxUs);
}

void CVideoPlayerVideo::LogWakeLateness()
{
  uint64_t n = 0;
  const std::string due = m_diagWakeLateDue.Format(n);
  if (!n)
    return;
  uint64_t polled = 0;
  CLog::Log(LOGINFO,
            "GEOMDIAG V wake lateness: timed wakes {}, from the due (incl. the ms round-up) {}, "
            "from poll's timeout {}",
            n, due, m_diagWakeLatePoll.Format(polled));
  m_diagWakeLateDue = {};
  m_diagWakeLatePoll = {};
}

bool CVideoPlayerVideo::DiagStartHeld()
{
  int64_t startNs = 0;
  double startClock = 0.0;
  return m_syncState != IDVDStreamPlayer::SYNC_INSYNC || m_startHeld ||
         m_pClock->GetPendingStart(startNs, startClock);
}

void CVideoPlayerVideo::DiagStart()
{
  m_diagStartFrames = 0;
  m_diagStartGated = 0;
  m_diagPictureReady = {};
}

void CVideoPlayerVideo::WorkerDuties()
{
  const auto now = std::chrono::steady_clock::now();

  // input the decoder took in part is written at every wake, packets or not
  if (m_pVideoCodec)
    m_pVideoCodec->ServiceInput();

  // 5.V3-4: the decoders C used are let go here, never on C
  if (m_decoderSideOnV)
    m_renderManager.DrainCodecsFromC();
  // 5.V3-4 (L6): a settings or view mode change, paused too
  if (m_decoderSideOnV && m_pVideoCodec &&
      m_renderManager.DecoderSettingsGen() != m_decoderSettingsSeen)
  {
    m_decoderSettingsSeen = m_renderManager.DecoderSettingsGen();
    m_pVideoCodec->ApplyDecoderSideOnV();
  }

  if (m_startPendingGen >= 0)
  {
    const bool taken = m_renderManager.ForcedPictureTaken(m_startPendingGen);
    if (taken || now - m_startPendingSince >= 200ms)
    {
      if (!taken)
      {
        m_renderManager.CancelForce(m_startPendingGen);
        CLog::Log(LOGWARNING, "CVideoPlayerVideo - timeout waiting for the start picture to render");
      }
      m_startPendingGen = -1;
      if (m_startPendingMsg)
        m_messageParent.Put(m_startPendingMsg);
      m_startPendingMsg.reset();
      m_workerOutputDue = true;
    }
  }

  if (m_pendingSync && m_pendingSync->Wait(0ms, SYNCSOURCE_VIDEO))
  {
    CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::GENERAL_SYNCHRONIZE");
    m_pendingSync.reset();
  }
}

void CVideoPlayerVideo::WorkerCancelStart()
{
  if (m_startPendingGen >= 0)
    m_renderManager.CancelForce(m_startPendingGen);
  m_startPendingGen = -1;
  m_startPendingMsg.reset();
  m_txAcceptedNow = false; // 5.E2-6 (review L1)
}

void CVideoPlayerVideo::BeginInputEnd(const CDVDMsg& msg)
{
  // input queued behind the drain means that the file went on. A close's drain
  // follows the end's and keeps it
  if (static_cast<const CDVDMsgBool&>(msg).m_value)
    m_inputEnded = m_messageQueue.GetDataSize() <= 0;
}

int CVideoPlayerVideo::DrainControl() const
{
  int control = DVD_CODEC_CTRL_DRAIN;
  if (m_drainStarted || m_inputEnded)
    control |= DVD_CODEC_CTRL_DRAIN_EOS;
  if (m_inputEnded)
    control |= DVD_CODEC_CTRL_INPUT_END;
  return control;
}

void CVideoPlayerVideo::WorkerDrainStep(double& frametime, double& pts)
{
  const auto finish = [this] {
    m_draining = false;
    m_ending = false;
    m_drained.Set();
  };
  if (m_bStop || !m_pVideoCodec || m_drainAbort || m_drainFlushed)
  {
    finish();
    return;
  }
  // a paused clock (a display mode change) holds the output; the tail has not
  // ended, and the decoder is not starved
  if (m_pClock->IsPaused())
  {
    m_collectHoldoffUntil = std::chrono::steady_clock::now() + 20ms;
    return;
  }
  // only a closing stream ends: the end-of-file path also sends VIDEO_DRAIN
  // at a transient empty read (a seek), after which input resumes
  // a picture waiting for a render buffer goes first (a freed buffer wakes us)
  if (m_outputSate == OUTPUT_AGAIN && m_picture.videoBuffer)
  {
    m_outputSate = OutputPicture(&m_picture);
    if (m_outputSate == OUTPUT_AGAIN)
      return;
  }
  m_pVideoCodec->SetCodecControl(DrainControl());
  if (ProcessDecoderOutput(frametime, pts))
  {
    if (m_lastDecoderState != CDVDVideoCodec::VC_NONE && m_outputSate != OUTPUT_AGAIN)
      m_workerOutputDue = true;
    return;
  }
  if (m_pClock->IsPaused() && !m_drainAbort && !m_drainFlushed && !m_bStop)
  {
    m_collectHoldoffUntil = std::chrono::steady_clock::now() + 20ms;
    return;
  }
  finish();
}

void CVideoPlayerVideo::UpdatePlayerInfo()
{
  m_processInfo.SetVideoLiveBitRate(GetVideoBitrate());
  m_processInfo.SetVideoQueueLevel(std::min(99, m_messageQueue.GetLevel()));
  m_processInfo.SetVideoQueueDataLevel(std::min(99, m_messageQueue.GetLevel(true)));
}

void CVideoPlayerVideo::NoteSharedDts(const DemuxPacket& packet)
{
  if (packet.pts != DVD_NOPTS_VALUE || packet.dts == DVD_NOPTS_VALUE)
  {
    m_sharedDts.lastPacket = DVD_NOPTS_VALUE;
    return;
  }
  if (packet.dts == m_sharedDts.lastPacket)
    m_sharedDts.shared.push_back(packet.dts);
  m_sharedDts.lastPacket = packet.dts;
}

double CVideoPlayerVideo::SplitSharedDts(double pts)
{
  const double last = std::exchange(m_sharedDts.lastPicture, pts);
  auto& shared = m_sharedDts.shared;
  while (!shared.empty() && shared.front() < pts - DVD_MSEC_TO_TIME(1))
    shared.pop_front();
  if (shared.empty() || shared.front() > pts + DVD_MSEC_TO_TIME(1))
    return pts;
  shared.pop_front();
  // with no gap to fill, both pictures keep the time they came with
  const double duration = DVD_TIME_BASE / m_fFrameRate;
  if (m_bFpsInvalid || last == DVD_NOPTS_VALUE || pts - last < 1.5 * duration)
    return pts;
  CLog::Log(LOGDEBUG, "CVideoPlayerVideo - segment join at {:.3f}: first picture {:.3f} ms earlier",
            pts / DVD_TIME_BASE, duration / 1000.0);
  return pts - duration;
}

double CVideoPlayerVideo::SnapToCadence(double pts)
{
  // whole milliseconds at a known, normal-speed frame rate; a pts the decoder
  // filled in is not whole, and follows a cadence already held
  if (!m_cadenceSnap || m_bFpsInvalid || m_speed != DVD_PLAYSPEED_NORMAL)
  {
    m_cadence.count = 0;
    return pts;
  }
  const double ms = pts / 1000.0;
  const bool wholeMs = std::abs(ms - std::round(ms)) <= 0.001;
  const double duration = DVD_TIME_BASE / m_fFrameRate;
  if (!wholeMs && (m_cadence.count < 2 || m_cadence.duration != duration))
  {
    m_cadence.count = 0;
    return pts;
  }
  if (m_cadence.count == 0 || m_cadence.duration != duration)
  {
    m_cadence = {pts, duration, 1};
    return pts;
  }
  const double k = std::round((pts - m_cadence.phase) / duration);
  const double residual = pts - (m_cadence.phase + k * duration);
  // half a ms of rounding plus as much in the phase: more is not rounding
  if (std::abs(residual) > DVD_MSEC_TO_TIME(1.1))
  {
    if (m_cadence.count > 1)
      CLog::Log(LOGDEBUG, "CVideoPlayerVideo - pts {:.3f} off the cadence by {:.3f} ms",
                pts / DVD_TIME_BASE, residual / 1000.0);
    m_cadence = {pts, duration, 1};
    return pts;
  }
  if (!wholeMs)
    return m_cadence.phase + k * duration;
  if (m_cadence.count == 1)
    CLog::Log(LOGDEBUG, "CVideoPlayerVideo - millisecond pts: on the {:.3f} ms cadence",
              duration / 1000.0);
  m_cadence.count = std::min(m_cadence.count + 1, 48);
  m_cadence.phase += residual / m_cadence.count;
  return m_cadence.phase + k * duration;
}

bool CVideoPlayerVideo::ProcessDecoderOutput(double &frametime, double &pts)
{
  CDVDVideoCodec::VCReturn decoderState = m_pVideoCodec->GetPicture(&m_picture);
  m_lastDecoderState = decoderState;
  m_armPicture = false;

  // 5.V3-1 (log only): start DQBUF latency, the first frames once the clock runs (one taken
  // in the hold or its scheduled lead waited at the gate). Only the first call after the fd's
  // wake is timed: one that returns no picture was held (the fill gate)
  if (m_diagStartFrames < START_FRAMES && DiagStartHeld())
    m_diagPictureReady = {};
  else if (m_diagStartFrames < START_FRAMES)
  {
    const bool woken = m_diagPictureReady != std::chrono::steady_clock::time_point{};
    if (decoderState == CDVDVideoCodec::VC_PICTURE)
    {
      m_diagStartUs[m_diagStartFrames++] =
          woken ? std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - m_diagPictureReady)
                      .count()
                : -1;
      if (m_diagStartFrames == START_FRAMES)
      {
        std::string values;
        for (const int64_t us : m_diagStartUs)
          values += us < 0 ? " -" : StringUtils::Format(" {}", us);
        CLog::Log(LOGINFO,
                  "GEOMDIAG start DQBUF latency us (picture fd ready -> picture, once the clock "
                  "runs; -: no fd wake took it):{}; gated {}",
                  values, m_diagStartGated);
      }
    }
    else if (woken)
      m_diagStartGated++;
    m_diagPictureReady = {};
  }

  // phase 0 counter (docs/real_player_disc_session_design.md 4.1): a run of
  // VC_NONE starves the priority-0 queue
  if (decoderState == CDVDVideoCodec::VC_NONE)
  {
    ++m_vcNoneRun;
    if (m_vcNoneRun == 50 || m_vcNoneRun % 1000 == 0)
      CLog::Log(LOGDEBUG, LOGREALPLAYER,
                "CVideoPlayerVideo - phase0: {} consecutive VC_NONE, {} msgs queued, speed {}",
                m_vcNoneRun, m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET), m_speed);
  }
  else
  {
    if (m_vcNoneRun >= 50)
      CLog::Log(LOGDEBUG, LOGREALPLAYER,
                "CVideoPlayerVideo - phase0: VC_NONE run ended after {} (state {})", m_vcNoneRun,
                static_cast<int>(decoderState));
    m_vcNoneRun = 0;
  }

  if (decoderState == CDVDVideoCodec::VC_BUFFER)
  {
    return false;
  }

  // if decoder was flushed, we need to seek back again to resume rendering
  if (decoderState == CDVDVideoCodec::VC_FLUSHED)
  {
    CLog::Log(LOGDEBUG, "CVideoPlayerVideo - video decoder was flushed");
    m_lastDecoderFlushNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    while (!m_packets.empty())
    {
      auto msg = std::static_pointer_cast<CDVDMsgDemuxerPacket>(m_packets.front().message);
      m_packets.pop_front();

      SendMessage(msg, 10);
    }

    m_pVideoCodec->Reset();
    m_packets.clear();
    //picture.iFlags &= ~DVP_FLAG_ALLOCATED;
    m_renderManager.DiscardBuffer();
    return false;
  }

  if (decoderState == CDVDVideoCodec::VC_REOPEN)
  {
    while (!m_packets.empty())
    {
      auto msg = std::static_pointer_cast<CDVDMsgDemuxerPacket>(m_packets.front().message);
      m_packets.pop_front();
      SendMessage(msg, 10);
    }

    m_pVideoCodec->Reopen();
    m_packets.clear();
    m_renderManager.DiscardBuffer();
    return false;
  }

  // if decoder had an error, tell it to reset to avoid more problems
  if (decoderState == CDVDVideoCodec::VC_ERROR)
  {
    CLog::Log(LOGDEBUG, "CVideoPlayerVideo - video decoder returned error");
    return false;
  }

  if (decoderState == CDVDVideoCodec::VC_EOF)
  {
    if (m_syncState == IDVDStreamPlayer::SYNC_STARTING)
    {
      m_syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
      SStartMsg msg;
      msg.player = VideoPlayer_VIDEO;
      msg.cachetime = DVD_MSEC_TO_TIME(50);
      msg.cachetotal = DVD_MSEC_TO_TIME(100);
      msg.timestamp = DVD_NOPTS_VALUE;
      msg.timestampPending = true;
      m_messageParent.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, msg));
    }
    return false;
  }

  // check for a new picture
  if (decoderState == CDVDVideoCodec::VC_PICTURE)
  {
    bool hasTimestamp = true;
    m_dropping = (m_picture.iFlags & DVP_FLAG_DROPPED) != 0;

    // Detect progressive content misidentified as interlaced: if picture
    // duration consistently equals double what the fps implies, halve fps.
    // Never override when the demuxer flagged interlaced (hint.interlaced) —
    // MBAFF streams have genuine progressive macroblocks that cause transient
    // "progressive" vfmt readings and 40ms frame durations, but the stream
    // is still interlaced overall. Only allow for runtime-detected interlace
    // (not demuxer-flagged) when hardware confirms progressive.
    if (m_processInfo.GetVideoInterlaced() &&
        !m_hints.interlaced &&
        m_vfmt == "progressive" &&
        MathUtils::FloatEquals(static_cast<float>(m_picture.iDuration), static_cast<float>(2 * DVD_TIME_BASE) / m_processInfo.GetVideoFps(), 700.0f))
    {
      if (++m_retryProgressive > 3)
      {
        float halvedFps = m_processInfo.GetVideoFps() / 2.0f;
        CLog::Log(LOGINFO, "CVideoPlayerVideo: progressive retry: fps {:.3f} -> {:.3f}",
                  m_processInfo.GetVideoFps(), halvedFps);
        m_processInfo.SetVideoFps(halvedFps);
        m_processInfo.SetVideoInterlaced(false);
        m_renderManager.TriggerUpdateResolution(halvedFps, m_hints.width, m_hints.height, m_hints.stereo_mode);
      }
    }
    else
      m_retryProgressive = 0;

    m_picture.iDuration = frametime;

    // validate picture timing,
    // if both dts/pts invalid, use pts calculated from picture.iDuration
    // if pts invalid use dts, else use picture.pts as passed
    if (m_picture.dts == DVD_NOPTS_VALUE && m_picture.pts == DVD_NOPTS_VALUE)
    {
      m_picture.pts = pts;
      hasTimestamp = false;
    }
    else if (m_picture.pts == DVD_NOPTS_VALUE)
      m_picture.pts = m_picture.dts;

    // use forced aspect if any
    if (m_fForcedAspectRatio != 0.0f)
    {
      m_picture.iDisplayWidth = (int) (m_picture.iDisplayHeight * m_fForcedAspectRatio);
      if (m_picture.iDisplayWidth > m_picture.iWidth)
      {
        m_picture.iDisplayWidth =  m_picture.iWidth;
        m_picture.iDisplayHeight = (int) (m_picture.iDisplayWidth / m_fForcedAspectRatio);
      }
    }

    // set stereo mode if not set by decoder
    if (m_picture.stereoMode.empty())
    {
      std::string stereoMode;
      switch (static_cast<RenderStereoMode>(m_processInfo.GetVideoSettings().m_StereoMode))
      {
        case RenderStereoMode::SPLIT_VERTICAL:
          stereoMode = "left_right";
          if (m_processInfo.GetVideoSettings().m_StereoInvert)
            stereoMode = "right_left";
          break;
        case RenderStereoMode::SPLIT_HORIZONTAL:
          stereoMode = "top_bottom";
          if (m_processInfo.GetVideoSettings().m_StereoInvert)
            stereoMode = "bottom_top";
          break;
        case RenderStereoMode::HARDWAREBASED:
          stereoMode = "block_lr";
          if (m_processInfo.GetVideoSettings().m_StereoInvert)
            stereoMode = "block_rl";
          break;
        default:
          stereoMode = m_hints.stereo_mode;
          break;
      }
      if (!stereoMode.empty() && stereoMode != "mono")
      {
        m_picture.stereoMode = stereoMode;
      }
    }

    // sized as a whole frame, a full packed eye is wider (sbs) or narrower (tab) than released
    // 3d films
    if (m_picture.iDisplayHeight > 0)
    {
      constexpr float MAX_SBS_EYE_ASPECT = 2.6f;
      constexpr float MIN_TAB_EYE_ASPECT = 1.3f;
      const float eyeAspect =
          static_cast<float>(m_picture.iDisplayWidth) / m_picture.iDisplayHeight;
      if ((m_picture.stereoMode == "left_right" || m_picture.stereoMode == "right_left") &&
          eyeAspect > MAX_SBS_EYE_ASPECT)
        m_picture.iDisplayWidth /= 2;
      else if ((m_picture.stereoMode == "top_bottom" || m_picture.stereoMode == "bottom_top") &&
               eyeAspect < MIN_TAB_EYE_ASPECT)
        m_picture.iDisplayHeight /= 2;
    }

    // if frame has a pts (usually originating from demux packet), use that
    if (m_picture.pts != DVD_NOPTS_VALUE)
    {
      pts = SnapToCadence(SplitSharedDts(m_picture.pts));
    }

    double extraDelay = 0.0;
    if (m_picture.iRepeatPicture)
    {
      extraDelay = m_picture.iRepeatPicture * m_picture.iDuration;
      m_picture.iDuration += extraDelay;
    }

    m_picture.pts = pts + extraDelay;
    // guess next frame pts. iDuration is always valid
    if (m_speed != 0)
      pts += m_picture.iDuration * m_speed / abs(m_speed);

    // 5.E2-9c D6: no Configure and no PLAYER_STARTED for a withheld picture
    if (TxNoPictureDrops())
    {
      m_outputSate = OUTPUT_DROPPED;
      m_armPicture = m_worker;
      m_idleSince = std::chrono::steady_clock::now();
      frametime = (double)DVD_TIME_BASE / m_fFrameRate;
      return true;
    }

    m_outputSate = OutputPicture(&m_picture);

    if (m_outputSate == OUTPUT_AGAIN)
    {
      return true;
    }
    else if (m_outputSate == OUTPUT_ABORT)
    {
      return false;
    }
    else if ((m_outputSate == OUTPUT_DROPPED) && !(m_picture.iFlags & DVP_FLAG_DROPPED))
    {
      m_iDroppedFrames++;
      m_ptsTracker.Flush();
    }
    // a picture was taken: the worker wakes for the next one as soon as it is ready
    m_armPicture = m_worker;
    m_idleSince = std::chrono::steady_clock::now();

    if (m_syncState == IDVDStreamPlayer::SYNC_STARTING &&
        m_outputSate != OUTPUT_DROPPED &&
        !(m_picture.iFlags & DVP_FLAG_DROPPED))
    {
      m_syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
      SStartMsg msg;
      msg.player = VideoPlayer_VIDEO;
      msg.cachetime = DVD_MSEC_TO_TIME(50); //! @todo implement
      msg.cachetotal = DVD_MSEC_TO_TIME(100); //! @todo implement

      // Amlogic hardware deinterlace pipeline latency compensation.
      // When interlaced content is decoded by AML hardware, the VFM pipeline
      // includes a deinterlace module (di0) that buffers multiple fields before
      // producing output (buffer_keep_count=3, start_frame_drop=2, plus post-
      // processing). Kodi captures PTS via V4L2 DQBUF *before* the DI stage,
      // so the frame appears on screen ~240ms later than Kodi's sync expects.
      // Shift the video start timestamp forward to delay audio accordingly.
      double diCompensation = 0;
      if (m_processInfo.GetVideoInterlaced() && m_processInfo.IsVideoHwDecoder() &&
          CSysfsPath{"/sys/class/deinterlace/di0/frame_format"}.Exists())
      {
        constexpr int DI_PIPELINE_FIELDS = 12;
        diCompensation = DI_PIPELINE_FIELDS * DVD_TIME_BASE / m_fFrameRate;
        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - DI pipeline latency compensation: "
                  "{:.0f}ms ({} fields at {:.1f}Hz)",
                  diCompensation / (DVD_TIME_BASE / 1000), DI_PIPELINE_FIELDS, m_fFrameRate);
      }

      msg.timestamp = hasTimestamp ? (pts + m_renderManager.GetDelay() * 1000 + diCompensation) : DVD_NOPTS_VALUE;
      // 5.E2-6 (D5): an engaged open's start is the accepted picture's own pts, not the guess
      if (std::exchange(m_txAcceptedNow, false) && hasTimestamp &&
          m_txAcceptedPts != DVD_NOPTS_VALUE)
      {
        // review L1: the accepted picture's pts as RM took it (a buffer retry outputs a later one)
        const double today = msg.timestamp;
        msg.timestamp = m_txAcceptedPts + m_renderManager.GetDelay() * 1000 + diCompensation;
        CLog::Log(LOGINFO, "TXGATE started at {:.3f} (today's value {:.3f})",
                  msg.timestamp / DVD_TIME_BASE, today / DVD_TIME_BASE);
      }
      auto started = std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, msg);
      // the worker sends it when a tick has taken the forced picture, as a
      // waiting AddVideoPicture would have returned first
      if (m_worker && m_startPendingGen >= 0)
        m_startPendingMsg = started;
      else
        m_messageParent.Put(started);
    }

    frametime = (double)DVD_TIME_BASE / m_fFrameRate;
  }

  return true;
}

void CVideoPlayerVideo::OnExit()
{
  CLog::Log(LOGINFO, "thread end: video_thread");
}

// 5.E2-9c D6 (transaction_nopicture): the start's first pictures are pulled and dropped at the
// hint's rate, so the decoder stays fed and the stream advances in real time
bool CVideoPlayerVideo::TxNoPictureDrops()
{
  int64_t until = m_txNoPictureUntilNs.load();
  if (!until)
    return false;
  if (m_syncState != IDVDStreamPlayer::SYNC_STARTING)
  {
    if (m_txNoPictureUntilNs.compare_exchange_strong(until, 0))
      CLog::Log(LOGWARNING,
                "TXTEST nopicture: {} pictures dropped, this one is the first picture (video "
                "left STARTING)",
                std::exchange(m_txNoPictureDrops, 0));
    return false;
  }
  const auto now = std::chrono::steady_clock::now();
  const int64_t nowNs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
  if (until != INT64_MAX && nowNs >= until)
  {
    if (m_txNoPictureUntilNs.compare_exchange_strong(until, 0))
      CLog::Log(LOGWARNING, "TXTEST nopicture: {} pictures dropped, this one is the first picture",
                std::exchange(m_txNoPictureDrops, 0));
    return false;
  }
  if (now < m_txNoPictureNext)
    CThread::Sleep(std::min(std::chrono::duration_cast<std::chrono::milliseconds>(
                                m_txNoPictureNext - now),
                            std::chrono::milliseconds(100)));
  const auto frame = std::chrono::microseconds(std::lround(1e6 / m_fFrameRate));
  m_txNoPictureNext = std::max(now, m_txNoPictureNext) + frame;
  ++m_txNoPictureDrops;
  return true;
}

int CVideoPlayerVideo::CodecSpeed() const
{
  // validated SoCs: a display hold (GENERAL_PAUSE) pauses the decoder as well
  if (m_paused && m_codecSpeedFix)
    return DVD_PLAYSPEED_PAUSE;
  // 5.E2-6 (D10): an engaged open's shut gate holds the decoder once its start picture is
  // accepted (the stall clock stops with it), independent of m_codecSpeedFix
  if (m_renderManager.TxHoldsDecoder())
    return DVD_PLAYSPEED_PAUSE;
  return m_speed;
}

void CVideoPlayerVideo::TxStartPictureAccepted(double pts, const char* why)
{
  m_txAcceptedNow = true;
  m_txAcceptedPts = pts;
  m_txDecoderHeld = true;
  m_startPendingGen = -1;
  if (m_pVideoCodec)
  {
    m_pVideoCodec->SetSpeed(CodecSpeed());
    CLog::Log(LOGINFO, "TXGATE codec speed {} ({})",
              CodecSpeed() == DVD_PLAYSPEED_PAUSE ? "PAUSE" : "resume", why);
  }
}

void CVideoPlayerVideo::ReportTxReaccept(const VideoPicture& picture)
{
  m_txDecoderHeld = true;
  if (m_pVideoCodec)
    m_pVideoCodec->SetSpeed(CodecSpeed());
  // r2 M3: after V took its RESYNC a re-send would make P re-sync: logged, E2-8 re-anchors
  if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
  {
    CLog::Log(LOGWARNING, "TXGATE re-accept after the sync: pts {:.3f} (re-anchor owed to E2-8)",
              picture.pts / DVD_TIME_BASE);
    return;
  }
  SStartMsg msg;
  msg.player = VideoPlayer_VIDEO;
  msg.cachetime = DVD_MSEC_TO_TIME(50);
  msg.cachetotal = DVD_MSEC_TO_TIME(100);
  // review L2: with the DI term the first send has; P ignores it if its video has synced
  double diCompensation = 0;
  if (m_processInfo.GetVideoInterlaced() && m_processInfo.IsVideoHwDecoder() &&
      CSysfsPath{"/sys/class/deinterlace/di0/frame_format"}.Exists())
    diCompensation = 12 * DVD_TIME_BASE / m_fFrameRate;
  msg.timestamp = picture.pts != DVD_NOPTS_VALUE
                      ? picture.pts + m_renderManager.GetDelay() * 1000 + diCompensation
                      : DVD_NOPTS_VALUE;
  msg.txReaccept = true;
  CLog::Log(LOGINFO, "TXGATE re-accept before the sync: started re-sent at {:.3f}",
            msg.timestamp / DVD_TIME_BASE);
  m_messageParent.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, msg));
}

void CVideoPlayerVideo::SetSpeed(int speed)
{
  if(m_messageQueue.IsInited())
    SendMessage(std::make_shared<CDVDMsgInt>(CDVDMsg::PLAYER_SETSPEED, speed), 1);
  else
    m_speed = speed;
}

void CVideoPlayerVideo::LogStillEntry(std::chrono::milliseconds timeout)
{
  // ISS27-D2 (log only): what tells a disc still from a disc stall at the still's entry: P's read
  // and the disc I/O call in it (a navigator or BD-J wait, a still, has none), lock-free
  const PRESENTATION::SPlayerReads& reads = PRESENTATION::PlayerReads();
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  const int64_t readStart = reads.readStartNs.load(std::memory_order_acquire);
  const int64_t ioStart = reads.ioStartNs.load(std::memory_order_acquire);
#if defined(HAS_LIBAMCODEC)
  GRAPHICSTICK::GTLogF(
      LOGINFO,
      "STILL repeats: read in progress {} ms, disc I/O in progress {} ms, timeout {} ms, input {}, "
      "stall-eligible {}, freeze on {}",
      readStart ? (now - readStart) / 1000000 : -1, ioStart ? (now - ioStart) / 1000000 : -1,
      timeout.count(), reads.plainInput.load(std::memory_order_relaxed) ? "plain" : "disc",
      reads.stallEligible.load(std::memory_order_relaxed) ? 1 : 0,
      reads.freezeOn.load(std::memory_order_relaxed) ? 1 : 0);
  LogStallFrames("still entry");
#else
  (void)now;
  (void)readStart;
  (void)ioStart;
#endif
}

void CVideoPlayerVideo::LogStallFrames(const char* at)
{
  // ISS27-D2 (log only): where the stalled title's frames are when the picture runs dry: demuxed
  // (P), queued to V, waiting for their BL/EL partner, in the decoder, out of it
#if defined(HAS_LIBAMCODEC)
  const PRESENTATION::SStallDiag& diag = PRESENTATION::StallDiag();
  const int head = diag.pairHead.load(std::memory_order_relaxed);
  GRAPHICSTICK::GTLogFC(
      LOGDEBUG, LOGREALPLAYER,
      "STALLDIAG {}: demuxed BL dts {:.3f} pts {:.3f}, EL dts {:.3f} pts {:.3f} | V queue {} "
      "packets {:.3f} s | pairing {} queued, head {} dts {:.3f} | decoder in {:.3f} out {:.3f} | "
      "pool in use {} of {} | clock {:.3f}",
      at, diag.demuxBlDts.load() / DVD_TIME_BASE, diag.demuxBlPts.load() / DVD_TIME_BASE,
      diag.demuxElDts.load() / DVD_TIME_BASE, diag.demuxElPts.load() / DVD_TIME_BASE,
      m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET), m_messageQueue.GetTimeSize(),
      diag.pairQueued.load(),
      head < 0 ? "-"
      : head   ? "EL"
               : "BL",
      diag.pairHeadDts.load() / DVD_TIME_BASE, diag.decoderInPts.load() / DVD_TIME_BASE,
      diag.decoderOutPts.load() / DVD_TIME_BASE, diag.poolInUse.load(), diag.poolSize.load(),
      m_pClock->GetClock() / DVD_TIME_BASE);
#else
  (void)at;
#endif
}

void CVideoPlayerVideo::SetStillHeld(bool held)
{
  m_stillHeld = held;
  PRESENTATION::PlayerReads().pictureHeldNow.store(held, std::memory_order_release);
}

bool CVideoPlayerVideo::PlainReadBlocked(std::chrono::milliseconds timeout) const
{
  const PRESENTATION::SPlayerReads& reads = PRESENTATION::PlayerReads();
  // validated hardware only, as the starvation freeze
  if (!reads.freezeOn.load(std::memory_order_relaxed) ||
      !reads.plainInput.load(std::memory_order_relaxed))
    return false;
  const int64_t readStart = reads.readStartNs.load(std::memory_order_acquire);
  return readStart && std::chrono::steady_clock::now().time_since_epoch() -
                              std::chrono::nanoseconds(readStart) >=
                          timeout;
}

bool CVideoPlayerVideo::StarveHoldsPicture(std::chrono::milliseconds timeout)
{
  // lock-free reads of P's and C's flags (I1): no wait on another thread
  const PRESENTATION::SPlayerReads& reads = PRESENTATION::PlayerReads();
  if (!reads.freezeOn.load(std::memory_order_relaxed) ||
      !reads.stallEligible.load(std::memory_order_relaxed) ||
      !PRESENTATION::ShadowActive().load(std::memory_order_relaxed))
    return false;
  const int64_t readStart = reads.readStartNs.load(std::memory_order_acquire);
  if (!readStart)
    return false;
  const int64_t ageNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count() -
                        readStart;
  const int64_t timeoutNs = std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();
  if (ageNs < timeoutNs)
    return false;
  // ISS27-D2: a disc or navigable input holds only on a stall in its I/O (the image's blocks, a
  // disc file's bytes, a DVD's sectors) as old as this timeout: a still, a navigator wait or a
  // BD-J presentation wait has no disc I/O call in progress (D2 probes v1/v2: every real still
  // -1, the stalls 10347-10903 ms)
  const bool plain = reads.plainInput.load(std::memory_order_relaxed);
  int64_t ioAgeNs = -1;
  if (!plain)
  {
    const int64_t ioStart = reads.ioStartNs.load(std::memory_order_acquire);
    if (!ioStart)
      return false;
    ioAgeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now().time_since_epoch())
                  .count() -
              ioStart;
    if (ioAgeNs < timeoutNs)
      return false;
  }
  SetStillHeld(true);
  // P is in the read: its stall check runs after it returns, when a packet may have ended the hold
  PRESENTATION::PlayerReads().pictureHeld.store(true, std::memory_order_release);
#if defined(HAS_LIBAMCODEC)
  if (plain)
    GRAPHICSTICK::GTLogF(LOGINFO, "STILL repeats held: read in progress {} ms (no invented pts)",
                         ageNs / 1000000);
  else
    GRAPHICSTICK::GTLogF(LOGINFO,
                         "STILL repeats held: read in progress {} ms, disc I/O in progress {} ms "
                         "(no invented pts)",
                         ageNs / 1000000, ioAgeNs / 1000000);
  LogStallFrames("hold");
#endif
  return true;
}

void CVideoPlayerVideo::Flush(bool sync)
{
  /* flush using message as this gets called from VideoPlayer thread */
  /* and any demux packet that has been taken out of queue need to */
  /* be disposed of before we flush */
  // Before the message, which queues behind whatever the video thread is already
  // doing - a hardware decoder can be deep into retrying a write of a packet
  // this flush will discard.
  {
    std::unique_lock lock(m_codecSwapLock);
    if (m_pVideoCodec)
      m_pVideoCodec->Abort();
  }

  // The flush discards the stream a drain is playing out. A drain in progress
  // holds while the clock is paused, and a seek or the next file keeps the clock
  // paused until this player starts again: without this the two wait on each
  // other until the player's start timeout.
  m_drainFlushed = true;
  if (m_worker)
    ++m_flushesQueued;
  SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_FLUSH, sync), 1);
  m_bAbortOutput = true;
}

void CVideoPlayerVideo::ProcessOverlays(const VideoPicture* pSource,
                                        double pts,
                                        OVERLAY::FrameOverlays* frame)
{
  // match at mid-frame so a start rounded just past the frame pts binds to it
  const double matchPts = pts + pSource->iDuration / 2;

  // remove any overlays that are out of time
  if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
    m_pOverlayContainer->CleanUp(matchPts - m_iSubtitleDelay);

  VecOverlays overlays;
  std::vector<int> depths;

  {
    std::unique_lock lock(*m_pOverlayContainer);

    VecOverlays* pVecOverlays = m_pOverlayContainer->GetOverlays();
    auto it = pVecOverlays->begin();

    //Check all overlays and render those that should be rendered, based on time and forced
    //Both forced and subs should check timing
    while (it != pVecOverlays->end())
    {
      std::shared_ptr<CDVDOverlay>& pOverlay = *it++;
      if(!pOverlay->bForced && !m_bRenderSubs)
        continue;

      // picked up at presentation time by the overlay renderer instead
      if (pOverlay->m_presentLatest)
        continue;

      // Keep-alive expiry (BD-J ARGB compositions maintained by continuous
      // re-posts, see CDVDOverlay::m_keepAliveTick): once the re-posts stop the
      // composition was abandoned - the disc sends no clear event - so stop
      // rendering it shortly after the stamp goes stale. Wall-clock by design
      // (render pts free-runs during stills; the player clock is title-offset).
      // Suspended while paused: the Xlet's repaint loop may pause with playback
      // and a visible subtitle must not vanish under a paused frame. The group
      // stays in the container untouched - the next re-post replaces it, and
      // menu-domain/decoder state is unaffected.
      if (pOverlay->m_keepAliveTick != 0 && m_speed != DVD_PLAYSPEED_PAUSE && !m_paused)
      {
        constexpr int64_t KEEPALIVE_TTL_MS = 1000;
        const int64_t stale = CurrentHostCounter() - pOverlay->m_keepAliveTick;
        if (stale > CurrentHostFrequency() * KEEPALIVE_TTL_MS / 1000)
        {
          // Diagnostics: logged once per distinct composition, not per
          // rendered frame. Expiry is meant for an abandoned BD-J self-drawn
          // subtitle, but the qualifying test is repaint cadence rather than
          // content - a BD-J menu that repaints fast enough to earn the stamp
          // and then goes static would be dropped here and simply vanish. If a
          // vanished-menu report ever arrives, this line names the culprit.
          if (m_lastExpiredKeepAliveTick != pOverlay->m_keepAliveTick)
          {
            m_lastExpiredKeepAliveTick = pOverlay->m_keepAliveTick;
            CLog::Log(LOGDEBUG,
                      "CVideoPlayerVideo::ProcessOverlays - keep-alive overlay expired "
                      "after {:.0f}ms without a re-post: dropping composition",
                      static_cast<double>(stale) * 1000.0 /
                          static_cast<double>(CurrentHostFrequency()));
          }
          continue;
        }
      }

      double pts2 = pOverlay->bForced ? matchPts : matchPts - m_iSubtitleDelay;

      const bool inTime = pOverlay->iPTSStartTime <= pts2 &&
                          (pOverlay->iPTSStopTime > pts2 || pOverlay->iPTSStopTime == 0LL);
      if (!inTime && pOverlay->m_isDiscMenu)
        CLog::Log(LOGDEBUG, LOGREALPLAYER,
                  "CVideoPlayerVideo::ProcessOverlays - menu overlay {:.3f}..{:.3f} not shown "
                  "with the picture at {:.3f}",
                  pOverlay->iPTSStartTime / DVD_TIME_BASE, pOverlay->iPTSStopTime / DVD_TIME_BASE,
                  pts2 / DVD_TIME_BASE);
      if (inTime)
      {
        if(pOverlay->IsOverlayType(DVDOVERLAY_TYPE_GROUP))
          overlays.insert(overlays.end(),
                          static_cast<CDVDOverlayGroup&>(*pOverlay).m_overlays.begin(),
                          static_cast<CDVDOverlayGroup&>(*pOverlay).m_overlays.end());
        else
          overlays.push_back(pOverlay);

        // a disc menu stays at the screen plane
        depths.resize(overlays.size(),
                      pOverlay->m_isDiscMenu ? 0 : pSource->m_3dSubtitleDepth);
      }
    }

    for (size_t i = 0; i < overlays.size(); i++)
    {
      double pts2 = overlays[i]->bForced ? pts : pts - m_iSubtitleDelay;
      if (frame)
        frame->push_back({overlays[i], pts2, depths[i]});
      else
        m_renderManager.AddOverlay(overlays[i], pts2, depths[i]);
    }
  }
}

bool CVideoPlayerVideo::PrepareOutput(const VideoPicture* pPicture)
{
  if (m_processInfo.GetVideoStereoMode() != pPicture->stereoMode)
  {
    m_processInfo.SetVideoStereoMode(pPicture->stereoMode);
    // signal about changes in video parameters
    m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));
  }

  double config_framerate = m_bFpsInvalid ?
    static_cast<double>(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS()) :
    m_fFrameRate;
  if (m_bFpsInvalid && aml_displaystate_on())
  {
    const auto shadow = DISPLAYSTATE::BeginModeShadow();
    DISPLAYSTATE::CountMode(shadow, "fps@vpv-configure", config_framerate,
                            shadow.state ? shadow.state->fps : 0.0f,
                            DISPLAYSTATE::FracHeld(shadow, static_cast<float>(config_framerate)));
    // 5.B2-3: the committed mode's
    DISPLAYSTATE::ModeTiming committed;
    if (DISPLAYSTATE::CommitTimingOn() &&
        DISPLAYSTATE::CommittedTiming(committed, "fps@vpv-configure"))
      config_framerate = committed.fps;
  }
  if (m_processInfo.GetVideoInterlaced())
  {
    if (MathUtils::FloatEquals(config_framerate, 25.0, 0.02))
      config_framerate = 50.0;
    else if (MathUtils::FloatEquals(config_framerate, 29.97, 0.02))
      config_framerate = 59.94;
  }

  int sorient = m_processInfo.GetVideoSettings().m_Orientation;
  int orientation = sorient != 0 ? (sorient + m_hints.orientation) % 360
                                 : m_hints.orientation;

  if (m_reclockArm)
  {
    m_reclockArm = false;
    m_renderManager.ArmContentReclock(false);
  }
  if (!m_renderManager.Configure(*pPicture,
                                static_cast<float>(config_framerate),
                                orientation,
                                m_pVideoCodec->GetAllowedReferences()))
  {
    // E214-1: a configure held for the coordinator is retried, not a failure
    if (!m_renderManager.TxConfigureHeld())
      CLog::Log(LOGERROR, "{} - failed to configure renderer", __FUNCTION__);
    return false;
  }
  // 5.V3-4: per picture, as the decoder or the renderer can change
  const bool decoderSideOnV = m_worker && m_renderManager.GeometryTickRenderer();
  m_pVideoCodec->SetDecoderSideOnV(decoderSideOnV);
  // RM's too: its UnInit clears it for a reused player
  m_renderManager.SetDecoderSideOnV(decoderSideOnV);
  if (decoderSideOnV != m_decoderSideOnV)
  {
    m_decoderSideOnV = decoderSideOnV;
    m_decoderSettingsSeen = m_renderManager.DecoderSettingsGen();
    CLog::Log(LOGINFO, "GEOMDIAG decoder side on {}", decoderSideOnV ? "V" : "the render thread");
  }

  //try to calculate the framerate
  m_ptsTracker.Add(pPicture->pts);
  if (!m_stalled)
    CalcFrameRate();

  // signal to clock what our framerate is, it may want to adjust it's
  // speed to better match with our video renderer's output speed
  m_pClock->UpdateFramerate(m_fFrameRate);
  return true;
}

CVideoPlayerVideo::EOutputState CVideoPlayerVideo::OutputPicture(const VideoPicture* pPicture)
{
  m_bAbortOutput = false;

  // a worker's retry of a held picture: it was prepared when first offered
  const bool retry =
      m_worker && pPicture->videoBuffer == m_heldBuffer && pPicture->pts == m_heldPts;
  m_heldBuffer = nullptr;
  if (!retry && !PrepareOutput(pPicture))
  {
    // E214-1: the worker keeps the picture and its messages, and offers it again
    if (m_renderManager.TakeTxConfigureHeld() && m_worker)
    {
      m_outputRetryAt = std::chrono::steady_clock::now() + 50ms;
      return OUTPUT_AGAIN;
    }
    return OUTPUT_ABORT;
  }

  // calculate the time we need to delay this picture before displaying
  double iPlayingClock, iCurrentClock;

  iPlayingClock = m_pClock->GetClock(iCurrentClock, false); // snapshot current clock

  if (m_speed < 0)
  {
    double renderPts;
    int queued, discard;
    int lateframes;
    double inputPts = m_droppingStats.m_lastPts;
    m_renderManager.GetStats(lateframes, renderPts, queued, discard);
    if (pPicture->pts > renderPts || queued > 0)
    {
      if (inputPts >= renderPts)
      {
        m_rewindStalled = true;
        // the worker holds its collection for the same 50 ms instead
        if (m_worker)
          m_collectHoldoffUntil = std::chrono::steady_clock::now() + 50ms;
        else
          CThread::Sleep(50ms);
      }
      return OUTPUT_DROPPED;
    }
    else if (pPicture->pts < iPlayingClock)
    {
      return OUTPUT_DROPPED;
    }
  }

  if ((pPicture->iFlags & DVP_FLAG_DROPPED))
  {
    m_droppingStats.AddOutputDropGain(pPicture->pts, 1);
    CLog::Log(LOGDEBUG, "{} - dropped in output", __FUNCTION__);
    return OUTPUT_DROPPED;
  }

  auto timeToDisplay = std::chrono::milliseconds(DVD_TIME_TO_MSEC(pPicture->pts - iPlayingClock));

  // make sure waiting time is not negative
  std::chrono::milliseconds maxWaitTime = std::min(std::max(timeToDisplay + 500ms, 50ms), 500ms);
  // don't wait when going ff
  if (m_speed > DVD_PLAYSPEED_NORMAL)
    maxWaitTime = std::max(timeToDisplay, 0ms);

  const bool framed = m_renderManager.OverlaysTravel();
  int buffer;
  if (m_worker)
  {
    // no wait: a freed buffer wakes the worker, and with the GUI not
    // rendering the discard is retried at the clock
    std::chrono::milliseconds retryIn{0};
    buffer = m_renderManager.TryGetBuffer(retryIn, !framed);
    if (buffer < 0 && retryIn > 0ms)
      m_outputRetryAt = std::chrono::steady_clock::now() + retryIn;
  }
  else
    buffer = m_renderManager.WaitForBuffer(m_bAbortOutput, maxWaitTime, !framed);
  if (!retry || buffer >= 0)
  {
#if defined(HAS_LIBAMCODEC)
    // GT-D15: per frame on V, through the video path's log queue (no I/O on V)
    GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGREALPLAYER,
                          "CVideoPlayerVideo::{} - ttd:{:d}ms pts:{:.3f} Clock:{:.3f} Level:{:d}",
                          __FUNCTION__, timeToDisplay.count(), pPicture->pts / DVD_TIME_BASE,
                          static_cast<double>(iPlayingClock) / DVD_TIME_BASE, buffer);
#else
    CLog::Log(LOGDEBUG, LOGREALPLAYER,
              "CVideoPlayerVideo::{} - ttd:{:d}ms pts:{:.3f} Clock:{:.3f} Level:{:d}", __FUNCTION__,
              timeToDisplay.count(), pPicture->pts / DVD_TIME_BASE,
              static_cast<double>(iPlayingClock) / DVD_TIME_BASE, buffer);
#endif
  }
  // Only once we are actually due and have a buffer: that is the first frame the
  // viewer sees for this segment.
  if (timeToDisplay.count() <= 0 && buffer >= 0)
    BDSTAGE::PictureShown();

  if (buffer < 0)
  {
    // The render buffer pool can fill up in trick-play FF, with more new pictures decoded than
    // are taken out at the display rate.
    // Drop the picture to let the renderer naturally drain the pool and make room for next iteration.
    // It will receive the most current new picture instead of whatever was decoded first (likely stale)
    if (m_speed > DVD_PLAYSPEED_NORMAL)
    {
      m_droppingStats.AddOutputDropGain(pPicture->pts, 1);
      return OUTPUT_DROPPED;
    }

    // a worker holds the picture until a buffer frees: no timeout
    if (m_speed != DVD_PLAYSPEED_PAUSE && !m_worker)
      CLog::Log(LOGWARNING, "{} - timeout waiting for buffer", __FUNCTION__);

    m_heldBuffer = pPicture->videoBuffer;
    m_heldPts = pPicture->pts;
    return OUTPUT_AGAIN;
  }

  OVERLAY::FrameOverlays overlays;
  ProcessOverlays(pPicture, pPicture->pts, framed ? &overlays : nullptr);

  EINTERLACEMETHOD deintMethod = EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE;
  deintMethod = m_processInfo.GetVideoSettings().m_InterlaceMethod;
  if (!m_processInfo.Supports(deintMethod))
    deintMethod = m_processInfo.GetDeinterlacingMethodDefault();

  bool pictureAdded;
  if (m_worker && m_syncState == ESyncState::SYNC_STARTING)
  {
    // the start picture is forced without waiting; a tick that takes it
    // releases PLAYER_STARTED (WorkerDuties)
    const int gen = ++m_forceGenCounter;
    bool txAccepted = false;
    pictureAdded = m_renderManager.AddVideoPicture(*pPicture, m_bAbortOutput, deintMethod, false,
                                                   gen, framed ? &overlays : nullptr, &txAccepted);
    // 5.E2-6 (D3): an engaged gate took no force; PLAYER_STARTED goes now, with the accepted
    // picture's own pts (ProcessDecoderOutput), and the decoder holds (D10)
    if (pictureAdded && txAccepted)
      TxStartPictureAccepted(pPicture->pts, "start picture");
    else if (pictureAdded)
    {
      m_startPendingGen = gen;
      m_startPendingSince = std::chrono::steady_clock::now();
    }
  }
  else
  {
    bool txAccepted = false;
    pictureAdded = m_renderManager.AddVideoPicture(*pPicture, m_bAbortOutput, deintMethod,
                                                   (m_syncState == ESyncState::SYNC_STARTING), -1,
                                                   framed ? &overlays : nullptr, &txAccepted);
    // 5.E2-6 (r2 M1, D9): a re-accept outside SYNC_STARTING (after a second Configure)
    if (pictureAdded && txAccepted)
      ReportTxReaccept(*pPicture);
  }
  if (!pictureAdded)
  {
    m_droppingStats.AddOutputDropGain(pPicture->pts, 1);
    return OUTPUT_DROPPED;
  }
  // 5.V3-4: at each output picture (vadj1 retried until it takes)
  if (m_decoderSideOnV)
    m_pVideoCodec->ApplyDecoderSideOnV();

  return OUTPUT_NORMAL;
}

std::string CVideoPlayerVideo::GetPlayerInfo()
{
  std::ostringstream s;
  int width, height;
  m_processInfo.GetVideoDimensions(width, height);
  s << "vq:" << std::setw(2) << std::min(99, m_messageQueue.GetLevel()) << "% (" << std::setw(2) << std::min(99, m_messageQueue.GetLevel(true));
  if (m_pVideoCodec && m_processInfo.IsVideoHwDecoder())
    s << "%/" << std::setw(2) << std::min(99, m_pVideoCodec->GetDataLevel());
  s << "%, " << std::setw(3) << m_messageQueue.GetMaxDataSize() / SIZE_1M << "MB)";
  s << std::fixed << std::setprecision(3) << m_messageQueue.GetTimeSize();
  s << "s, Mb/s:" << std::fixed << std::setprecision(2)
    << static_cast<double>(GetVideoBitrate()) / (1024.0 * 1024.0);
  s << ", dc:"   << m_processInfo.GetVideoDecoderName().c_str();
  s << ", " << width << "x" << height << (m_processInfo.GetVideoInterlaced() ? "i" : "p")
    << " [" << std::setprecision(2) << m_processInfo.GetVideoDAR()
    << "]@" << std::fixed << std::setprecision(3) << m_processInfo.GetVideoFps()
    << ", deint:" << m_processInfo.GetVideoDeintMethod();
  s << ", drop:" << m_iDroppedFrames;
  s << ", skip:" << m_renderManager.GetSkippedFrames();

  int pc = m_ptsTracker.GetPatternLength();
  if (pc > 0)
    s << ", pc:" << pc;
  else
    s << ", pc:none";

  return s.str();
}

int CVideoPlayerVideo::GetVideoBitrate()
{
  return (int)m_videoStats.GetBitrate();
}

void CVideoPlayerVideo::ResetFrameRateCalc()
{
  m_fStableFrameRate = 0.0;
  m_iFrameRateCount = 0;
  m_iFrameRateLength = 1;
  m_iFrameRateErr = 0;
  m_bAllowDrop = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoFpsDetect == 0;
}

double CVideoPlayerVideo::GetCurrentPts()
{
  double renderPts;
  int sleepTime;
  int queued, discard;

  // get render stats
  m_renderManager.GetStats(sleepTime, renderPts, queued, discard);

  if (renderPts == DVD_NOPTS_VALUE)
    return DVD_NOPTS_VALUE;
  else if (m_stalled)
    return DVD_NOPTS_VALUE;
  else if (m_speed == DVD_PLAYSPEED_NORMAL)
  {
    if (renderPts < 0)
      renderPts = 0;
  }
  return renderPts;
}

#define MAXFRAMERATEDIFF   0.01
#define MAXFRAMESERR    1000

void CVideoPlayerVideo::CalcFrameRate()
{
  if (m_iFrameRateLength >= 128 || CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoFpsDetect == 0)
    return; //don't calculate the fps

  if (!m_ptsTracker.HasFullBuffer())
    return; //we can only calculate the frameduration if m_pullupCorrection has a full buffer

  //see if m_pullupCorrection was able to detect a pattern in the timestamps
  //and is able to calculate the correct frame duration from it
  double frameduration = m_ptsTracker.GetFrameDuration();
  if (m_ptsTracker.VFRDetection())
    frameduration = m_ptsTracker.GetMinFrameDuration();

  if ((frameduration==DVD_NOPTS_VALUE) ||
      ((CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoFpsDetect == 1) && ((m_ptsTracker.GetPatternLength() > 1) && !m_ptsTracker.VFRDetection())))
  {
    //reset the stored framerates if no good framerate was detected
    m_fStableFrameRate = 0.0;
    m_iFrameRateCount = 0;
    m_iFrameRateErr++;

    if (m_iFrameRateErr == MAXFRAMESERR && m_iFrameRateLength == 1)
    {
      CLog::Log(LOGDEBUG,
                "{} counted {} frames without being able to calculate the framerate, giving up",
                __FUNCTION__, m_iFrameRateErr);
      m_bAllowDrop = true;
      m_iFrameRateLength = 128;
    }
    return;
  }

  double framerate = DVD_TIME_BASE / frameduration;

  //store the current calculated framerate if we don't have any yet
  if (m_iFrameRateCount == 0)
  {
    m_fStableFrameRate = framerate;
    m_iFrameRateCount++;
  }
  //check if the current detected framerate matches with the stored ones
  else if (fabs(m_fStableFrameRate / m_iFrameRateCount - framerate) <= MAXFRAMERATEDIFF)
  {
    m_fStableFrameRate += framerate; //store the calculated framerate
    m_iFrameRateCount++;

    //if we've measured m_iFrameRateLength seconds of framerates,
    if (m_iFrameRateCount >= MathUtils::round_int(framerate) * m_iFrameRateLength)
    {
      //store the calculated framerate if it differs too much from m_fFrameRate
      if (fabs(m_fFrameRate - (m_fStableFrameRate / m_iFrameRateCount)) > MAXFRAMERATEDIFF || m_bFpsInvalid)
      {
        double calculated = m_fStableFrameRate / m_iFrameRateCount;
        // For demuxer-flagged interlaced content (e.g. MBAFF), don't let the
        // calculated frame rate halve the field rate just because progressive
        // sections dominate the measurement window — the stream is still
        // interlaced overall, and halving m_fFrameRate to 25 makes the
        // renderer and DI output path behave as if it were 25fps progressive.
        bool skipHalving = m_processInfo.GetVideoInterlaced() &&
                           calculated > 0 &&
                           fabs(m_fFrameRate - 2.0 * calculated) < MAXFRAMERATEDIFF;
        if (skipHalving)
        {
          CLog::Log(LOGDEBUG, "{} skipping halve: interlaced stream, keeping fps {:f} (measured {:f})",
                    __FUNCTION__, m_fFrameRate, calculated);
        }
        else
        {
          CLog::Log(LOGDEBUG, "{} framerate was:{:f} calculated:{:f}", __FUNCTION__, m_fFrameRate,
                    calculated);
          m_fFrameRate = calculated;
          m_bFpsInvalid = false;
          m_processInfo.SetVideoFps(static_cast<float>(m_fFrameRate));
        }
      }

      //reset the stored framerates
      m_fStableFrameRate = 0.0;
      m_iFrameRateCount = 0;
      m_iFrameRateLength *= 2; //double the length we should measure framerates

      //we're allowed to drop frames because we calculated a good framerate
      m_bAllowDrop = true;
    }
  }
  else //the calculated framerate didn't match, reset the stored ones
  {
    m_fStableFrameRate = 0.0;
    m_iFrameRateCount = 0;
  }
}

int CVideoPlayerVideo::CalcDropRequirement(double pts)
{
  int result = 0;
  int lateframes;
  double iDecoderPts, iRenderPts;
  int iSkippedPicture = -1;
  int iDroppedFrames = -1;
  int iBufferLevel;
  int queued, discard;

  m_droppingStats.m_lastPts = pts;

  // get decoder stats
  if (!m_pVideoCodec->GetCodecStats(iDecoderPts, iDroppedFrames, iSkippedPicture))
    iDecoderPts = pts;
  if (iDecoderPts == DVD_NOPTS_VALUE)
    iDecoderPts = pts;

  // get render stats
  m_renderManager.GetStats(lateframes, iRenderPts, queued, discard);
  iBufferLevel = queued + discard;

  if (iBufferLevel < 0)
    result |= DROP_BUFFER_LEVEL;
  else if (iBufferLevel < 2)
  {
    result |= DROP_BUFFER_LEVEL;
    CLog::Log(LOGDEBUG, LOGVIDEO, "CVideoPlayerVideo::CalcDropRequirement - hurry: {}",
              iBufferLevel);
  }

  if (m_bAllowDrop)
  {
    if (iSkippedPicture > 0)
    {
      CDroppingStats::CGain gain;
      gain.frames = iSkippedPicture;
      gain.pts = iDecoderPts;
      m_droppingStats.m_gain.push_back(gain);
      m_droppingStats.m_totalGain += gain.frames;
      result |= DROP_DROPPED;
      CLog::Log(LOGDEBUG, LOGVIDEO,
                "CVideoPlayerVideo::CalcDropRequirement - dropped pictures, lateframes: {}, "
                "Bufferlevel: {}, dropped: {}",
                lateframes, iBufferLevel, iSkippedPicture);
    }
    if (iDroppedFrames > 0)
    {
      CDroppingStats::CGain gain;
      gain.frames = iDroppedFrames;
      gain.pts = iDecoderPts;
      m_droppingStats.m_gain.push_back(gain);
      m_droppingStats.m_totalGain += iDroppedFrames;
      result |= DROP_DROPPED;
      CLog::Log(LOGDEBUG, LOGVIDEO,
                "CVideoPlayerVideo::CalcDropRequirement - dropped in decoder, lateframes: {}, "
                "Bufferlevel: {}, dropped: {}",
                lateframes, iBufferLevel, iDroppedFrames);
    }
  }

  // subtract gains
  while (!m_droppingStats.m_gain.empty() &&
         iRenderPts >= m_droppingStats.m_gain.front().pts)
  {
    m_droppingStats.m_totalGain -= m_droppingStats.m_gain.front().frames;
    m_droppingStats.m_gain.pop_front();
  }

  // calculate lateness
  int lateness = lateframes - m_droppingStats.m_totalGain;

  if (lateness > 0 && m_speed)
  {
    result |= DROP_VERYLATE;
  }
  return result;
}

void CDroppingStats::Reset()
{
  m_gain.clear();
  m_totalGain = 0;
}

void CDroppingStats::AddOutputDropGain(double pts, int frames)
{
  CDroppingStats::CGain gain;
  gain.frames = frames;
  gain.pts = pts;
  m_gain.push_back(gain);
  m_totalGain += frames;
}
