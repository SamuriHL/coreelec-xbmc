/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "AudioSinkAE.h"
#include "DVDClock.h"
#include "DVDCodecs/Audio/DVDAudioCodec.h"
#include "DVDCodecs/Audio/FloatingAverage.h"
#include "DVDMessageQueue.h"
#include "DVDStreamInfo.h"
#include "IVideoPlayer.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "threads/Event.h"
#include "threads/SystemClock.h"
#include "threads/Thread.h"
#include "utils/BitstreamStats.h"

#include <atomic>
#include <list>
#include <mutex>
#include <utility>
#include <vector>


class CVideoPlayer;
class CDVDAudioCodec;
class CDVDAudioCodec;

class CVideoPlayerAudio : public CThread, public IDVDStreamPlayerAudio
{
public:
  CVideoPlayerAudio(CDVDClock* pClock,
                    CDVDMessageQueue& parent,
                    CProcessInfo& processInfo,
                    double messageQueueTimeSize);
  ~CVideoPlayerAudio() override;

  bool OpenStream(CDVDStreamInfo hints) override;
  void CloseStream(bool bWaitForBuffers) override;
  //! 5.E2-7 (R5): P's held predicate for its next draining close (empty: the clock's pause)
  void SetDrainHeldHook(std::function<EDrainHeld()> hook) { m_drainHeldHook = std::move(hook); }

  void SetSpeed(int speed) override;
  void Flush(bool sync) override;

  // waits until all available data has been rendered
  bool AcceptsData() const override;
  bool HasData() const override { return m_messageQueue.GetDataSize() > 0; }
  int  GetLevel() const override { return m_messageQueue.GetLevel(); }
  bool IsInited() const override { return m_messageQueue.IsInited(); }
  bool IsPlayerRunning() const override { return CThread::IsRunning(); }
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override
  {
    m_messageQueue.Put(pMsg, priority);
  }
  void FlushMessages() override { m_messageQueue.Flush(); }
  void SetStartGated(bool gated) override { m_startGated = gated; }
  //! rp-review 12-12 player_core #6 step 2: a stop ends a draining close's last write (main)
  void AbortDrain() override;
  //! rp-review 12-12 player_core #6 step 3: P's segment drain state (all three called on P):
  //! queue the tail marker; the marker taken; the state's end (logged). A CloseStream after
  //! BeginDrainState does not wait for the tail again
  double BeginDrainState(); //!< \return the seconds queued
  bool DrainStateTail();
  void EndDrainState(const char* why);

  void SetDynamicRangeCompression(long drc) override { m_audioSink.SetDynamicRangeCompression(drc); }
  float GetDynamicRangeAmplification() const override { return 0.0f; }

  std::string GetPlayerInfo() override;
  int GetAudioChannels() override;

  double GetCurrentPts() override
  {
    std::unique_lock lock(m_info_section);
    return m_info.pts;
  }

  bool IsStalled() const override { return m_stalled;  }
  bool IsPassthrough() const override;

  int  GetDataLevel() const { return m_messageQueue.GetLevel(true); }
  void SetMaxDataSize(int iMaxDataSize) { m_messageQueue.SetMaxDataSize(iMaxDataSize); }
  void SetMaxTimeSize(double sec) { m_messageQueue.SetMaxTimeSize(sec); }
  int GetMaxDataSize() const { return m_messageQueue.GetMaxDataSize(); }
  bool IsOverFull(int64_t maxBytes, double maxSecs) const override
  {
    return m_messageQueue.IsOverFull(maxBytes, maxSecs);
  }
  void GetQueueFill(int& dataSize,
                    int& maxDataSize,
                    double& timeSize,
                    double& timeCap,
                    bool& timeFull) const override
  {
    m_messageQueue.GetFill(dataSize, maxDataSize, timeSize, timeCap, timeFull);
  }

protected:

  void OnStartup() override;
  void OnExit() override;
  void Process() override;

  bool ProcessDecoderOutput(DVDAudioFrame &audioframe);
  void UpdatePlayerInfo();
  void OpenStream(CDVDStreamInfo& hints, std::unique_ptr<CDVDAudioCodec> codec);
  //! Switch codec if needed. Called when the sample rate gotten from the
  //! codec changes, in which case we may want to switch passthrough on/off.
  bool SwitchCodecIfNeeded();
  void SetSyncType(bool passthrough);
  /*!
   * \brief Enable LAV-style A/V sync on the current codec if it is a passthrough
   * codec, rebasing its internal clock when already in sync.
   *
   * Always on for normal passthrough playback; a no-op for decoded audio and
   * realtime/live streams (excluded via !IsRealtimeStream()). The passthrough
   * A/V sync model is derived from LAV Filters by Hendrik Leppkes (Nevcairiel).
   */
  void ConfigureLavAudioSync();

  //! design §18.18: the engine keeps its output across a display reset
  bool KeepsOutput();
  //! paused for a lost display while the engine keeps writing
  bool HeldForDisplay() const;
  //! the hold took the output's audio back: its hold point ends with it
  void ClearDisplayHoldFrom();
  bool IsPlayingSpeed(int speed);

  CDVDMessageQueue m_messageQueue;
  CDVDMessageQueue& m_messageParent;

  // holds stream information for current playing stream
  CDVDStreamInfo m_streaminfo;

  double m_audioClock;
  bool m_hasAudioTimestamp{false};

  CAudioSinkAE m_audioSink; // audio output device
  // the last sink Create() failed; the next decoded frame retries it
  bool m_sinkCreateFailed = false;
  CDVDClock* m_pClock; // dvd master clock
  std::unique_ptr<CDVDAudioCodec> m_pAudioCodec; // audio codec
  BitstreamStats m_audioStats;

  int m_speed;
  bool m_stalled;
  bool m_paused;
  std::atomic_bool m_startGated{false}; //!< the player's start gate: Open/Close/Flush leave it
  bool m_displayHold = false;
  bool m_displayHoldTaken = false;
  IDVDStreamPlayer::ESyncState m_syncState;
  double m_startFirstPts = DVD_NOPTS_VALUE; // the first frame queued for this start
  XbmcThreads::EndTime<> m_syncTimer;
  // Longer settle for the SYNC_DISCON correction gate: post-resync sink
  // transients can still measure 40-80ms at the 3s stall-timer mark (BD wrap
  // churn with per-playitem display resets); corrections taken on them walk
  // the clock a whole video frame at a time.
  XbmcThreads::EndTime<> m_disconSettleTimer;
  // Rate limiter for the periodic sync-error trace (LOGAUDIO).
  XbmcThreads::EndTime<> m_syncErrorLogTimer;

  int m_synctype;
  int m_prevsynctype;

  bool   m_prevskipped;
  double m_maxspeedadjust;

  struct SInfo
  {
    std::string      info;
    double           pts = DVD_NOPTS_VALUE;
    bool             passthrough = false;
  };

  mutable CCriticalSection m_info_section;
  SInfo            m_info;

  bool m_displayReset = false;
  //! packets were dropped since the last resync: the passthrough labels re-seed
  bool m_packetsDropped = false;
  bool m_labelling = false; // the codec has emitted a frame since it was opened or reset
  unsigned int m_disconAdjustTimeMs = 50; // maximum sync-off before adjusting
  int m_disconAdjustCounter = 0;

  //============================================================================
  // LAV jitter tracking for PCM / decoded (non-passthrough) audio. Always on
  // except realtime/PVR. Derived from LAV Filters by Hendrik Leppkes (Nevcairiel).
  //============================================================================
  bool m_lavStylePcmSyncEnabled{false};
  static constexpr size_t PCM_JITTER_WINDOW_SIZE = 64;
  static constexpr double PCM_JITTER_THRESHOLD = 10000.0; // 10 ms in DVD_TIME_BASE units
  CFloatingAverage<double, PCM_JITTER_WINDOW_SIZE> m_pcmJitterTracker;
  double m_pcmOutputClock{0.0}; // running output timestamp (LAV's m_rtStart)
  bool m_pcmResyncTimestamp{true}; // resync on next valid PTS (LAV's m_bResyncTimestamp)
  // sustained same-sign over-threshold run = a genuine mid-size pts step
  // (100-900ms discontinuity) -> resync instead of window-chasing it
  int m_pcmStepRun{0};
  // A timeline correction (a Blu-ray seam or menu loop wrap), marked by a
  // change in the packets' total offset: its step against the decoded content
  // is realised on the PCM it opens (see DVDAudioCodecPassthrough for bitstreams)
  double m_lastOffsetCorrection{0.0};
  bool m_haveOffsetCorrection{false};
  bool m_boundaryMarkPending{false};
  bool m_boundaryEnabled{true};
  double m_boundaryPts{DVD_NOPTS_VALUE};
  unsigned int m_boundaryTrim{0}; // overlapped samples still to trim
  double m_lastPcmJitter{0.0};
  std::vector<uint8_t> m_boundarySilence;

  // Stream worker (design 17, validated SoCs): the same loop and handlers; the
  // sink is written without waiting, the rest of a frame (and of its silence
  // pad) stays pending, and the one wait is a poll on m_wakeFd (queue puts, a
  // stream buffer back).
  MsgQueueReturnCode WorkerGet(std::shared_ptr<CDVDMsg>& pMsg,
                               std::chrono::milliseconds timeout,
                               int& priority,
                               bool immediate,
                               bool pending);
  void WorkerFinishPending(DVDAudioFrame& audioframe);
  void WorkerFinishPendingOnEvents(DVDAudioFrame& audioframe);
  bool m_worker = false;
  int m_wakeFd = -1;
  bool m_padPending = false;
  std::atomic_bool m_closeDraining{false};
  std::atomic_bool m_closeOnEvents{false}; //!< a hooked close: the last write ends on events
  std::atomic_bool m_drainAbort{false}; //!< the player stops (main's AbortDrain)
  std::function<EDrainHeld()> m_drainHeldHook; //!< set and called on P only
  //! rp-review 12-12 player_core #6: a hooked draining close waits for its tail marker (P)
  bool WaitDrainTail();
  CEvent m_drainTail{true, true}; //!< A took the last AUDIO_DRAIN
  bool m_drainState = false; //!< P's segment drain state is on (P only)
  std::chrono::steady_clock::time_point m_drainStateSince; //!< P only
  double m_drainStateQueued = 0.0; //!< P only
  bool m_startOnPartial = false;
  DVDAudioFrame m_padFrame;
  std::shared_ptr<CDVDMsgGeneralSynchronize> m_pendingSync;
  std::chrono::steady_clock::time_point m_pendingProgressAt;
  // the sink's delay read once past the least limit of that pending span
  std::chrono::steady_clock::time_point m_pendingDelayFor;
  double m_pendingDelay = 0.0;
  bool m_pcmStepPositive{false};
};

