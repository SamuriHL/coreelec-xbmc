/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDClock.h"
#include "DVDCodecs/Video/DVDVideoCodec.h"
#include "DVDMessageQueue.h"
#include "DVDOverlayContainer.h"
#include "DVDStreamInfo.h"
#include "IVideoPlayer.h"
#include "PTSTracker.h"
#include "cores/VideoPlayer/VideoRenderers/RenderManager.h"
#include "threads/Event.h"
#include "threads/Thread.h"
#include "utils/BitstreamStats.h"

#include <atomic>
#include <deque>
#include <mutex>

#define DROP_DROPPED 1
#define DROP_VERYLATE 2
#define DROP_BUFFER_LEVEL 4

class CDemuxStreamVideo;

class CDroppingStats
{
public:
  void Reset();
  void AddOutputDropGain(double pts, int frames);
  struct CGain
  {
    int frames;
    double pts;
  };
  std::deque<CGain> m_gain;
  int m_totalGain;
  double m_lastPts;
};

class CVideoPlayerVideo : public CThread, public IDVDStreamPlayerVideo
{
public:
  CVideoPlayerVideo(CDVDClock* pClock,
                    CDVDOverlayContainer* pOverlayContainer,
                    CDVDMessageQueue& parent,
                    CRenderManager& renderManager,
                    CProcessInfo& processInfo,
                    double messageQueueTimeSize);
  ~CVideoPlayerVideo() override;

  bool OpenStream(CDVDStreamInfo hint) override;
  void CloseStream(bool bWaitForBuffers) override;
  void Flush(bool sync) override;
  bool AcceptsData() const override;
  bool HasData() const override;
  double GetQueuedSeconds() const override { return m_messageQueue.GetTimeSize(); }
  bool IsEnding() const override { return m_ending; }
  void HoldLastPicture() override { m_holdLast = true; }
  bool IsInited() const override;
  bool IsPlayerRunning() const override { return CThread::IsRunning(); }
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override;
  void FlushMessages() override;

  void EnableSubtitle(bool bEnable) override { m_bRenderSubs = bEnable; }
  bool IsSubtitleEnabled() override { return m_bRenderSubs; }
  double GetSubtitleDelay() override { return m_iSubtitleDelay; }
  void SetSubtitleDelay(double delay) override { m_iSubtitleDelay = delay; }
  // issue 27: a held starvation picture is a stall to P, as the still repeats it replaces were
  bool IsStalled() const override { return m_stalled || m_stillHeld; }
  void SetStartHeld(bool held) override { m_startHeld = held; }
  int64_t LastDecoderFlushNs() const override { return m_lastDecoderFlushNs.load(); }
  void SetTxNoPicture(int64_t untilNs) override { m_txNoPictureUntilNs = untilNs; }
  void BeginDrain() override;
  //! 5.E2-7 (R5): P's held predicate for its next draining close (empty: the clock's pause)
  void SetDrainHeldHook(std::function<EDrainHeld()> hook) { m_drainHeldHook = std::move(hook); }
  void AbortDrain() override;
  //! rp-review 12-12 player_core #6 step 3: P's segment drain state (all three called on P):
  //! start the tail (BeginDrain) with the drain flag; the tail drained; the state's end (logged)
  double BeginDrainState(); //!< \return the seconds queued
  bool DrainStateTail();
  void EndDrainState(const char* why);
  bool IsRewindStalled() const override { return m_rewindStalled; }
  bool IsFlushQueued() const override { return m_flushesQueued > 0; }
  double GetCurrentPts() override;
  double GetOutputDelay() override; /* returns the expected delay, from that a packet is put in queue */
  std::string GetPlayerInfo() override;
  int GetVideoBitrate() override;
  void SetSpeed(int iSpeed) override;
  bool SupportsExtention() const override { return m_pVideoCodec && m_pVideoCodec->SupportsExtention(); }

  int  GetDataLevel() const { return m_messageQueue.GetLevel(true); }
  void SetMaxDataSize(int iMaxDataSize) { m_messageQueue.SetMaxDataSize(iMaxDataSize); }
  void SetMaxTimeSize(double sec) { m_messageQueue.SetMaxTimeSize(sec); }
  int GetMaxDataSize() const { return m_messageQueue.GetMaxDataSize(); }

  // classes
  CDVDOverlayContainer* m_pOverlayContainer;
  CDVDClock* m_pClock;

protected:

  enum EOutputState
  {
    OUTPUT_NORMAL,
    OUTPUT_ABORT,
    OUTPUT_DROPPED,
    OUTPUT_AGAIN
  };

  void OnExit() override;
  void Process() override;

  bool ProcessDecoderOutput(double &frametime, double &pts);
  void UpdatePlayerInfo();
  void SendMessageBack(const std::shared_ptr<CDVDMsg>& pMsg, int priority = 0);
  MsgQueueReturnCode GetMessage(std::shared_ptr<CDVDMsg>& pMsg,
                                std::chrono::milliseconds timeout,
                                int& priority);

  EOutputState OutputPicture(const VideoPicture* src);
  bool PrepareOutput(const VideoPicture* src);

  // Stream worker (design 17, validated SoCs): the same loop and handlers, with
  // no wait that holds the output on the input side. The one wait is a poll on
  // m_wakeFd (queue puts, freed render buffers, the forced start picture taken)
  // and, right after a picture was taken, the decoder's picture fd, until the
  // decoder's next poll or a duty is due.
  MsgQueueReturnCode WorkerGetMessage(std::shared_ptr<CDVDMsg>& pMsg,
                                      std::chrono::milliseconds timeout,
                                      int& priority,
                                      bool noData);
  void WorkerDuties();
  void WorkerDrainStep(double& frametime, double& pts);
  void BeginInputEnd(const CDVDMsg& msg);
  int DrainControl() const;
  void WorkerCancelStart();
  //! frame (5.V2-7): collect the picture's overlays there instead of adding them
  void ProcessOverlays(const VideoPicture* pSource, double pts, OVERLAY::FrameOverlays* frame);
  void OpenStream(CDVDStreamInfo& hint, std::unique_ptr<CDVDVideoCodec> codec, bool hwDecoder);

  void ResetFrameRateCalc();
  void CalcFrameRate();
  int CalcDropRequirement(double pts);

  double m_iSubtitleDelay;

  int m_retryProgressive = 0;
  std::string m_vfmt;
  //! the stream's own decoder is a hardware one (the factory's answer for its codec): the HW
  //! deinterlacer's frame format is read only for it
  bool m_streamHwDecoder = false;
  int m_iLateFrames;
  int m_iDroppedFrames;
  int m_iDroppedRequest;

  double m_fFrameRate;       //framerate of the video currently playing
  double m_fStableFrameRate; //place to store calculated framerates
  int m_iFrameRateCount;     //how many calculated framerates we stored in m_fStableFrameRate
  bool m_bAllowDrop;         //we can't drop frames until we've calculated the framerate
  int m_iFrameRateErr;       //how many frames we couldn't calculate the framerate, we give up after a while
  int m_iFrameRateLength;    //how many seconds we should measure the framerate
                             //this is increased exponentially from CVideoPlayerVideo::CalcFrameRate()

  bool m_bFpsInvalid;        // needed to ignore fps (e.g. dvd stills)
  bool m_reclockArm = false; //!< the open's first Configure arms the render manager's re-clock
  bool m_bRenderSubs;
  float m_fForcedAspectRatio;
  //! the speed the decoder is given: the stream's, or PAUSE in a display hold
  int CodecSpeed() const;
  //! 5.E2-6: an engaged gate accepted the start picture (D3, D5, D10)
  void TxStartPictureAccepted(double pts, const char* why);
  //! 5.E2-6 (r2 M1): a re-accept outside SYNC_STARTING: re-sent before the sync, logged after
  void ReportTxReaccept(const VideoPicture& picture);
  bool m_txAcceptedNow = false; //!< V: the picture just output was the accepted start picture
  double m_txAcceptedPts = DVD_NOPTS_VALUE; //!< its pts as RM accepted it
  bool m_txDecoderHeld = false; //!< V applied the gate's decoder hold
  bool m_codecSpeedFix = false; //!< 5.C, latched at OpenStream (codecspeed_off)
  int m_speed;
  std::atomic_bool m_stalled = false;
  //! issue 27: a starvation's last picture held, no still repeats (until a packet or a flush)
  std::atomic_bool m_stillHeld = false;
  bool PlainReadBlocked(std::chrono::milliseconds timeout) const;
  bool StarveHoldsPicture(std::chrono::milliseconds timeout);
  void SetStillHeld(bool held);
  void LogStillEntry(std::chrono::milliseconds timeout);
  void LogStallFrames(const char* at);
  std::atomic_bool m_startHeld = false;
  std::atomic<int64_t> m_lastDecoderFlushNs{0}; //!< 5.E2-9c D2
  //! 5.E2-9c D6 (transaction_nopicture)
  std::atomic<int64_t> m_txNoPictureUntilNs{0};
  int m_txNoPictureDrops = 0;
  std::chrono::steady_clock::time_point m_txNoPictureNext{};
  bool TxNoPictureDrops();
  CEvent m_drained{true, true}; //!< the last VIDEO_DRAIN has run to its end
  std::atomic_bool m_drainStarted{false};
  std::function<EDrainHeld()> m_drainHeldHook; //!< set and called on P only
  std::atomic_bool m_drainAbort{false};
  std::atomic_bool m_drainFlushed{false}; //!< a flush is queued: the drained stream is gone
  std::chrono::steady_clock::time_point m_drainStateSince; //!< P only
  double m_drainStateQueued = 0.0; //!< P only
  int m_vcNoneRun = 0; //!< E1/phase 0: consecutive VC_NONE from the decoder

  // written by V at a codec change, read by P's Flush
  std::atomic<bool> m_worker{false};
  //! 5.V3-4: V applies the decoder side (its worker, the renderer on the path)
  bool m_decoderSideOnV = false;
  unsigned int m_decoderSettingsSeen = 0;
  int m_wakeFd = -1;
  bool m_workerOutputDue = false; //!< a wake: try the output once
  bool m_workerTimedOut = false; //!< the stall timeout passed (not an output wake)
  bool m_armPicture = false; //!< a picture was just taken: wake when the next is ready
  CDVDVideoCodec::VCReturn m_lastDecoderState = CDVDVideoCodec::VC_NONE;
  std::chrono::steady_clock::time_point m_idleSince;
  bool m_dropping = false; //!< from a packet to drop to the first picture kept (a seek's target)
  std::chrono::steady_clock::time_point m_feedBlockedUntil; //!< after a refused packet
  std::chrono::steady_clock::time_point m_collectHoldoffUntil; //!< rewind throttle, paused drain
  std::chrono::steady_clock::time_point m_outputRetryAt; //!< no-GUI discard at the clock
  //! 5.V3-1 (log only, V): a timed wake's lateness, for waits not already past their due
  //! (poll's timeout > 0): against the due, which includes poll's round-up to whole ms, and
  //! against the timeout poll was given. 50 us bins to 20 ms (the last bin: later); logged at
  //! the thread's end
  static constexpr int WAKE_LATE_BINS = 401;
  static constexpr int WAKE_LATE_BIN_US = 50;
  struct SWakeLateness
  {
    uint32_t bins[WAKE_LATE_BINS] = {};
    int64_t maxUs = 0;
    void Add(int64_t us);
    std::string Format(uint64_t& n) const;
  };
  SWakeLateness m_diagWakeLateDue;
  SWakeLateness m_diagWakeLatePoll;
  void LogWakeLateness();
  //! start DQBUF latency: picture fd ready to the picture, for a start's first frames once the
  //! clock runs, sampled only when the first GetPicture after the fd's wake returns it (the
  //! fill gate open)
  static constexpr int START_FRAMES = 5;
  std::chrono::steady_clock::time_point m_diagPictureReady{};
  int m_diagStartFrames = START_FRAMES; //!< frames taken since the start; START_FRAMES: done
  int64_t m_diagStartUs[START_FRAMES] = {}; //!< -1: no fd wake whose first call took it
  int m_diagStartGated = 0; //!< fd wakes whose first GetPicture returned no picture
  void DiagStart();
  bool DiagStartHeld(); //!< not in sync yet, the start hold or its lead: the clock not running
  int m_forceGenCounter = 0;
  int m_startPendingGen = -1; //!< the forced start picture not yet taken by a tick
  std::chrono::steady_clock::time_point m_startPendingSince;
  std::shared_ptr<CDVDMsg> m_startPendingMsg; //!< its PLAYER_STARTED
  std::shared_ptr<CDVDMsgGeneralSynchronize> m_pendingSync;
  std::atomic_bool m_ending{false}; //!< the end-of-file drain is queued or running
  std::atomic_bool m_holdLast{false};
  bool m_inputEnded = false; //!< the drain that runs, or ran last, is that one
  bool m_draining = false;
  std::atomic_bool m_rewindStalled;
  std::atomic<int> m_flushesQueued{0}; // worker only
  CVideoBuffer* m_heldBuffer = nullptr; // the worker's held picture, prepared
  double m_heldPts = 0.0;
  bool m_paused;
  /* diagnostics only: last keep-alive stamp already reported as expired, so
   * the expiry is logged once per composition instead of once per frame */
  int64_t m_lastExpiredKeepAliveTick{0};
  IDVDStreamPlayer::ESyncState m_syncState;
  std::atomic_bool m_bAbortOutput;

  BitstreamStats m_videoStats;

  CDVDMessageQueue m_messageQueue;
  CDVDMessageQueue& m_messageParent;
  CDVDStreamInfo m_hints;
  std::unique_ptr<CDVDVideoCodec> m_pVideoCodec;
  // P's Flush aborts the codec while V may swap it at a codec change: the swap and the
  // abort hold this; the old decoder is destroyed (its long close) outside it
  std::mutex m_codecSwapLock;
  CPtsTracker m_ptsTracker;
  // A container with millisecond timestamps (Matroska) rounds each frame's pts
  // to the ms: 23.976 frames read 41/42 ms apart and the picture wanders up to
  // 1 ms against the sound (P4-23). The pts are put back on the frame rate's
  // cadence, its phase the mean of the rounding.
  struct SCadence
  {
    double phase = 0.0;
    double duration = 0.0;
    int count = 0;
  };
  SCadence m_cadence;
  bool m_cadenceSnap = false;
  double SnapToCadence(double pts);
  // Matroska VC-1 without a pts (VfW): the first two pictures after a segment
  // join share the second one's time. The first belongs one frame earlier.
  struct SSharedDts
  {
    double lastPacket = DVD_NOPTS_VALUE;
    double lastPicture = DVD_NOPTS_VALUE;
    std::deque<double> shared;
  };
  SSharedDts m_sharedDts;
  void NoteSharedDts(const DemuxPacket& packet);
  double SplitSharedDts(double pts);
  std::list<DVDMessageListItem> m_packets;
  CDroppingStats m_droppingStats;
  CRenderManager& m_renderManager;
  VideoPicture m_picture;

  EOutputState m_outputSate{OUTPUT_NORMAL};
};
