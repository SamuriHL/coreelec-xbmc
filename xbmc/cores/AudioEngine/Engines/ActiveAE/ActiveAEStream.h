/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/Engines/ActiveAE/ActiveAE.h"
#include "cores/AudioEngine/Engines/ActiveAE/ActiveAEBuffer.h"
#include "cores/AudioEngine/Interfaces/AEStream.h"
#include "cores/AudioEngine/Utils/AEAudioFormat.h"
#include "cores/AudioEngine/Utils/AELimiter.h"
#include "threads/Event.h"

#include <atomic>
#include <chrono>
#include <deque>

namespace ActiveAE
{
class CActiveAE;

class CSyncError
{
public:
  CSyncError()
  {
    Flush();
  }
  void Add(double error)
  {
    m_buffer += error;
    m_count++;
  }

  void Flush(std::chrono::milliseconds interval = std::chrono::milliseconds(100))
  {
    m_buffer = 0.0;
    m_lastError = 0.0;
    m_count  = 0;
    m_timer.Set(interval);
  }

  void SetErrorInterval(std::chrono::milliseconds interval = std::chrono::milliseconds(100))
  {
    m_buffer = 0.0;
    m_count = 0;
    m_timer.Set(interval);
  }

  bool Get(double& error, std::chrono::milliseconds interval = std::chrono::milliseconds(100))
  {
    if(m_timer.IsTimePast())
    {
      error = Get();
      m_lastWindowEmpty = (m_count == 0);
      Flush(interval);
      m_lastError = error;
      return true;
    }
    else
    {
      error = m_lastError;
      return false;
    }
  }

  bool LastWindowEmpty() const { return m_lastWindowEmpty; }

  double GetLastError(unsigned int &time)
  {
    time = m_timer.GetStartTime().time_since_epoch().count();
    return m_lastError;
  }

  void Correction(double correction)
  {
    m_lastError += correction;
  }

protected:
  double Get() const
  {
    if(m_count)
      return m_buffer / m_count;
    else
      return 0.0;
  }
  double m_buffer;
  double m_lastError;
  int m_count;
  bool m_lastWindowEmpty = false;
  XbmcThreads::EndTime<> m_timer;
};

class CActiveAEStreamBuffers
{
public:
  CActiveAEStreamBuffers(const AEAudioFormat& inputFormat, const AEAudioFormat& outputFormat, AEQuality quality);
  virtual ~CActiveAEStreamBuffers();
  bool Create(
      unsigned int totaltime, bool remap, bool upmix, bool normalize = true, float sublevel = 0.0f);
  void SetExtraData(int profile, enum AVMatrixEncoding matrix_encoding, enum AVAudioServiceType audio_service_type);
  bool ProcessBuffers();
  void ConfigureResampler(bool normalizelevels,
                          bool stereoupmix,
                          AEQuality quality,
                          float sublevel);
  bool HasInputLevel(int level);
  float GetDelay();
  void Flush();
  //! buffers that went on ahead and came back (a pause, design §16.22) go in
  //! front of everything the stream holds, all queued as input again
  void Prepend(std::deque<CSampleBuffer*>& older);
  //! the same for processed buffers (PCM history): in front of the output
  void PrependOutput(std::deque<CSampleBuffer*>& older);
  void SetDrain(bool drain);
  bool IsDrained();
  void SetRR(double rr, double atempoThreshold);
  double GetRR();
  void FillBuffer();
  bool DoesNormalize();
  void ForceResampler(bool force);
  bool HasWork();
  std::unique_ptr<CActiveAEBufferPool> GetResampleBuffers();
  std::unique_ptr<CActiveAEBufferPool> GetAtempoBuffers();

  bool IsAtempoActive() const;

  AEAudioFormat m_inputFormat;
  std::deque<CSampleBuffer*> m_outputSamples;
  std::deque<CSampleBuffer*> m_inputSamples;

protected:
  std::unique_ptr<CActiveAEBufferPoolResample> m_resampleBuffers;
  std::unique_ptr<CActiveAEBufferPoolAtempo> m_atempoBuffers;

private:
  CActiveAEStreamBuffers(const CActiveAEStreamBuffers&) = delete;
  CActiveAEStreamBuffers& operator=(const CActiveAEStreamBuffers&) = delete;
};

class CActiveAEStream : public IAEStream
{
protected:
  friend class CActiveAE;
  friend class CEngineStats;
  CActiveAEStream(AEAudioFormat *format, unsigned int streamid, CActiveAE *ae);
  ~CActiveAEStream() override = default;
  void FadingFinished();
  void IncFreeBuffers();
  void DecFreeBuffers();
  void ResetFreeBuffers();
  void InitRemapper();
  void RemapBuffer();
  double CalcResampleRatio(double error);
  std::chrono::milliseconds GetErrorInterval();

public:
  unsigned int GetSpace() override;
  void SetNoWait(bool noWait) override { m_noWait = noWait; }
  void SetWakeFd(int fd) override;
  bool ArmWake() override;
  unsigned int AddData(const uint8_t* const *data, unsigned int offset, unsigned int frames, ExtData *extData) override;
  double GetDelay() override;
  CAESyncInfo GetSyncInfo() override;
  bool IsBuffering() override;
  double GetCacheTime() override;
  double GetCacheTotal() override;
  double GetMaxDelay() override;

  void Pause() override;
  void Resume() override;
  void Drain(bool wait) override;
  bool IsDraining() override;
  bool IsDrained() override;
  void Flush() override;

  float GetVolume() override;
  float GetReplayGain() override;
  float GetAmplification() override;
  void SetVolume(float volume) override;
  void SetReplayGain(float factor) override;
  void SetAmplification(float amplify) override;
  void SetFFmpegInfo(int profile, enum AVMatrixEncoding matrix_encoding, enum AVAudioServiceType audio_service_type) override;

  unsigned int GetFrameSize() const override;
  unsigned int GetChannelCount() const override;

  unsigned int GetSampleRate() const override ;
  enum AEDataFormat GetDataFormat() const override;

  double GetResampleRatio() override;
  void SetResampleRatio(double ratio) override;
  void SetResampleMode(int mode) override;
  void RegisterAudioCallback(IAudioCallback* pCallback) override;
  void UnRegisterAudioCallback() override;
  void FadeVolume(float from, float to, unsigned int time) override;
  bool IsFading() override;
  void RegisterSlave(IAEStream *stream) override;

protected:

  CActiveAE *m_activeAE;
  unsigned int m_id;
  AEAudioFormat m_format;
  float m_streamVolume;
  float m_streamRgain;
  float m_streamAmplify;
  double m_streamResampleRatio;
  // Written by SetResampleMode() on the caller's thread, read by the engine thread
  // in CActiveAE::RunStages(). See m_lastPts below for why these carry their own
  // synchronisation rather than m_streamLock.
  std::atomic<int> m_streamResampleMode{0};
  unsigned int m_streamSpace;
  bool m_streamDraining;
  bool m_streamDrained;
  bool m_streamFading;
  int m_streamFreeBuffers;
  std::atomic_bool m_noWait{false};
  int m_wakeFd = -1; // m_streamLock
  bool m_wakeArmed = false; // m_streamLock
  // Set by the engine thread when a stream starts buffering and cleared by it again
  // in the serve loop, where two of the reads sit in a hot path (one is a while
  // condition) that a lock would distort; IsBuffering() reads it from the caller's
  // thread. The engine's existing m_streamLock use around the clear is left alone.
  std::atomic<bool> m_streamIsBuffering{false};
  bool m_streamIsFlushed;
  IAEStream *m_streamSlave;
  CCriticalSection m_streamLock;
  CCriticalSection m_statsLock;
  int m_leftoverBytes;
  CSampleBuffer *m_currentBuffer;
  std::unique_ptr<CSoundPacket> m_remapBuffer;
  std::unique_ptr<IAEResample> m_remapper;
  // Written by the producer thread in AddData() and re-initialised by the engine
  // thread on flush (CActiveAE::FlushStream); m_errorInterval is additionally read
  // by the engine thread through GetErrorInterval(). Nothing here is under
  // m_streamLock, so these have to carry their own synchronisation.
  std::atomic<double> m_lastPts{0.0};
  std::atomic<double> m_lastPtsJump{0.0};
  std::atomic<std::chrono::milliseconds> m_errorInterval{std::chrono::milliseconds(1000)};

  // only accessed by engine
  std::unique_ptr<CActiveAEBufferPool> m_inputBuffers;
  std::unique_ptr<CActiveAEStreamBuffers> m_processingBuffers;
  std::deque<CSampleBuffer*> m_processingSamples;
  std::unique_ptr<CActiveAEDataProtocol> m_streamPort;
  CEvent m_inMsgEvent;
  bool m_drain;
  bool m_paused;
  bool m_started;
  CAELimiter m_limiter;
  float m_volume;
  float m_rgain;
  float m_amplify;
  float m_bufferedTime;
  int m_fadingSamples;
  float m_fadingBase;
  float m_fadingTarget;
  int m_fadingTime;
  int m_profile;
  int m_resampleMode;
  double m_resampleIntegral;
  double m_clockSpeed;
  enum AVMatrixEncoding m_matrixEncoding;
  enum AVAudioServiceType m_audioServiceType;
  bool m_forceResampler;
  IAEClockCallback *m_pClock;
  CSyncError m_syncError;
  double m_lastSyncError;
  CAESyncInfo::AESyncState m_syncState;
  // Pause/resume re-runs start-sync from scratch, which lands anywhere in the
  // accept band - an independent redraw of the parked A/V offset. The viewer
  // is calibrated to the PRE-pause alignment, so the perceptual defect is the
  // step, not the park. Remember the alignment and land the resume start-sync
  // AT it instead of at a fresh draw around zero.
  //
  // The target is anchored ONCE per anchor epoch - at the first SETTLED
  // INSYNC measurement after stream start or a flush (seek) - never
  // re-snapshotted from a resume landing. Re-snapshotting would integrate the
  // walk's one-sided landing residual across pause cycles (the resume walk
  // always approaches from above, so each landing rests a few ms above its
  // aim point) and ratchet the absolute park into the player's 50ms
  // correction gate. The landing itself is provisional (measured against a
  // refilling sink); the first settled measurements confirm it and re-land
  // if it diverged (m_resumeSyncChecks bounds the re-land budget).
  double m_resumeSyncTarget;        // accumulator currency (0.45-scaled for TrueHD)
  bool m_resumeSyncTargetValid;     // set at the epoch's first landing, cleared by flush
  double m_resumeSyncTargetRefused = 0.0; // P5-97: the last update past the limit (log only)
  //! P5-97: a park jump the stream had not settled into (the target before it, and when)
  double m_resumeSyncTargetPrev = 0.0;
  std::chrono::steady_clock::time_point m_resumeSyncTargetJumpAt{};
  bool m_useResumeSyncTarget;       // armed at pause, cleared once the landing is
                                    // confirmed by a settled INSYNC measurement
  int m_resumeSyncChecks;           // re-land budget for the post-settle confirmation
  bool m_captureAfterSinkReopen;    // unarmed start-sync after a sink reopen: capture the
                                    // epoch target past the refill transient
  int m_muteWindows;                // RAW start sync: windows measured while muted
  int m_mutePhaseWindows;           // RAW start sync: windows spent waiting for the video phase
  double m_muteLastError;           // RAW start sync: previous muted window's error
  double m_muteLastPhase;           // RAW start sync: clock display phase at that window's end
  double m_mutePauseCarry;          // RAW start sync: pause time owed from whole-ms truncation
  bool m_syncWaitSilence;           // the delay walk wants silence but the pool is empty:
                                    // hold the stream's audio until a buffer returns
  bool m_padSplit;                  // RAW: the front buffer's pad is going out as pauses
  int m_padSplitBursts;             // pauses taken from it so far
  int m_padSplitSkips;              // frames the sync walk skipped out of it
  double m_padSplitMs;              // its pad when the split began
  // a start scheduled on the clock (SYNC_SCHEDULED): the clock reads
  // m_schedClockMs at CLOCK_MONOTONIC m_schedNs; the sink lands schedule m_schedEpoch
  int64_t m_schedNs = 0;
  double m_schedClockMs = 0.0;
  unsigned int m_schedEpoch = 0;
  int64_t m_schedLandNs = 0; // where the first buffer lands: later than m_schedNs on a track change
};
}

