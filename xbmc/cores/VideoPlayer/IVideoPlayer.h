/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDClock.h"
#include "Interface/TimingConstants.h"

#include <string>
#include <utility>
#include <vector>

#include <pthread.h>
#include <sched.h>

//! A stream worker (design 17) runs SCHED_FIFO below the timekeeper (45): the
//! output side outranks the demuxer, whose read bursts held a woken worker on
//! their CPU for up to 9 ms. Applies to the calling thread; returns 0 or the error.
inline int SetStreamWorkerScheduling(bool worker)
{
  constexpr int STREAM_WORKER_PRIORITY = 40;
  sched_param param = {};
  param.sched_priority = worker ? STREAM_WORKER_PRIORITY : 0;
  return pthread_setschedparam(pthread_self(), worker ? SCHED_FIFO : SCHED_OTHER, &param);
}

#define VideoPlayer_AUDIO    1
#define VideoPlayer_VIDEO    2
#define VideoPlayer_SUBTITLE 3
#define VideoPlayer_TELETEXT 4
#define VideoPlayer_RDS      5
#define VideoPlayer_ID3 6

#define SIZE_1K              (int)1024
#define SIZE_1M              (int)(SIZE_1K * 1024)

#define LvLVideoMAX          (int)(256 * SIZE_1M)
#define LvLVideoMIN          (int)(32 * SIZE_1M)

#define LvLAudioMAX          (int)(32 * SIZE_1M)
#define LvLAudioMIN          (int)(4 * SIZE_1M)

class CDVDMsg;
class CDVDStreamInfo;
class CProcessInfo;

class IVideoPlayer
{
public:
  virtual int OnDiscNavResult(void* pData, int iMessage) = 0;
  virtual void GetVideoResolution(unsigned int &width, unsigned int &height) = 0;
  virtual ~IVideoPlayer() = default;
};

class IDVDStreamPlayer
{
public:
  explicit IDVDStreamPlayer(CProcessInfo& processInfo) : m_processInfo(processInfo) {}
  virtual ~IDVDStreamPlayer() = default;
  virtual bool OpenStream(CDVDStreamInfo hint) = 0;
  virtual void CloseStream(bool bWaitForBuffers) = 0;
  virtual void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) = 0;
  virtual void FlushMessages() = 0;
  virtual bool IsInited() const = 0;
  virtual bool AcceptsData() const = 0;
  virtual bool IsStalled() const = 0;

  /*!
   * \brief Whether the player's own worker thread is still running.
   *
   * A player whose thread has exited keeps reporting IsInited(), so the
   * demuxer goes on feeding a queue that nothing drains and the player
   * deadlocks with no error anywhere. CVideoPlayer polls this to notice.
   *
   * Defaults to true for implementations that run no thread of their own -
   * they can never be dead in this sense.
   */
  virtual bool IsPlayerRunning() const { return true; }

  enum ESyncState
  {
    SYNC_STARTING,
    SYNC_WAITSYNC,
    SYNC_INSYNC
  };
protected:
  CProcessInfo &m_processInfo;
};

struct SStartMsg
{
  double timestamp;
  int player;
  double cachetime;
  double cachetotal;
  // The worker is still starting and can send an updated timestamp.
  bool timestampPending{false};
  // 5.E2-6: a re-accepted start picture's re-send; P ignores it once video has synced
  bool txReaccept{false};
  // audio: the first frame it queued for this start (timestamp is the last)
  double firstTimestamp{DVD_NOPTS_VALUE};
};

struct SStateMsg
{
  IDVDStreamPlayer::ESyncState syncState;
  int player;
};

class CDVDVideoCodec;

class IDVDStreamPlayerVideo : public IDVDStreamPlayer
{
public:
  explicit IDVDStreamPlayerVideo(CProcessInfo& processInfo) : IDVDStreamPlayer(processInfo) {}
  ~IDVDStreamPlayerVideo() override = default;
  bool OpenStream(CDVDStreamInfo hint) override = 0;
  void CloseStream(bool bWaitForBuffers) override = 0;
  virtual void Flush(bool sync) = 0;
  bool AcceptsData() const override = 0;
  virtual bool HasData() const = 0;
  bool IsInited() const override = 0;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override = 0;
  virtual void EnableSubtitle(bool bEnable) = 0;
  virtual bool IsSubtitleEnabled() = 0;
  virtual double GetSubtitleDelay() = 0;
  virtual void SetSubtitleDelay(double delay) = 0;
  bool IsStalled() const override = 0;
  virtual bool IsRewindStalled() const { return false; }
  //! a flush the stream thread has not finished yet
  virtual bool IsFlushQueued() const { return false; }
  //! real_player E1: the start is held with the clock paused; not a still
  virtual void SetStartHeld(bool held) {}
  //! 5.E2-9c D2: steady-clock ns of the decoder's last stall flush (VC_FLUSHED; 0: none)
  virtual int64_t LastDecoderFlushNs() const { return 0; }
  //! 5.E2-9c D6 (transaction_nopicture): the first pictures are dropped until this steady-clock
  //! ns (INT64_MAX: until a later call; 0: none)
  virtual void SetTxNoPicture(int64_t untilNs) {}
  //! start playing the queued segment out ahead of a draining close
  virtual void BeginDrain() {}
  //! a draining close must not wait any longer (the player is stopping)
  virtual void AbortDrain() {}
  virtual double GetCurrentPts() = 0;
  virtual double GetOutputDelay() = 0;
  virtual std::string GetPlayerInfo() = 0;
  virtual int GetVideoBitrate() = 0;
  virtual void SetSpeed(int iSpeed) = 0;
  virtual bool IsEOS() { return false; };
  //! the file has ended and its last pictures are still to come
  virtual bool IsEnding() const { return false; }
  //! the file's audio is done too: the last picture is not repeated any more
  virtual void HoldLastPicture() {}
  virtual bool SupportsExtention() const = 0;
  virtual int  GetDataLevel() const = 0;
  //! the queued packets' time in seconds
  virtual double GetQueuedSeconds() const { return 0.0; }
  virtual void SetMaxDataSize(int iMaxDataSize) {}
  virtual void SetMaxTimeSize(double sec) {}
  virtual int GetMaxDataSize() const = 0;
};

class CDVDAudioCodec;
class IDVDStreamPlayerAudio : public IDVDStreamPlayer
{
public:
  explicit IDVDStreamPlayerAudio(CProcessInfo& processInfo) : IDVDStreamPlayer(processInfo) {}
  ~IDVDStreamPlayerAudio() override = default;
  bool OpenStream(CDVDStreamInfo hints) override = 0;
  void CloseStream(bool bWaitForBuffers) override = 0;
  virtual void SetSpeed(int speed) = 0;
  virtual void Flush(bool sync) = 0;
  //! a draining close must not wait any longer (the player is stopping)
  virtual void AbortDrain() {}
  bool AcceptsData() const override = 0;
  virtual bool HasData() const = 0;
  virtual int  GetLevel() const = 0;
  bool IsInited() const override = 0;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override = 0;
  virtual void SetVolume(float fVolume) {}
  virtual void SetMute(bool bOnOff) {}
  virtual void SetDynamicRangeCompression(long drc) = 0;
  virtual std::string GetPlayerInfo() = 0;
  virtual int GetAudioChannels() = 0;
  virtual double GetCurrentPts() = 0;
  bool IsStalled() const override = 0;
  virtual bool IsPassthrough() const = 0;
  virtual float GetDynamicRangeAmplification() const = 0;
  virtual bool IsEOS() { return false; }
  //! start order design §3: while gated, only priority messages are taken (written by the
  //! player thread only)
  virtual void SetStartGated(bool gated) {}

  virtual int  GetDataLevel() const = 0;
  virtual void SetMaxDataSize(int iMaxDataSize) {}
  virtual void SetMaxTimeSize(double sec) {}
  virtual int GetMaxDataSize() const = 0;
  //! 5.E2-9c D1: the queue's data above maxBytes or its queued time above maxSecs, checked
  //! under the queue's lock
  virtual bool IsOverFull(int64_t maxBytes, double maxSecs) const = 0;
  //! 5.E2-9c D1: the queue's fill under one lock (time in seconds; timeFull: full by time)
  virtual void GetQueueFill(int& dataSize,
                            int& maxDataSize,
                            double& timeSize,
                            double& timeCap,
                            bool& timeFull) const = 0;
};
