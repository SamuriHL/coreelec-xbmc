/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/Interfaces/AE.h"
#include "cores/AudioEngine/Interfaces/AEStream.h"
#include "cores/AudioEngine/Utils/AEChannelInfo.h"
#include "threads/CriticalSection.h"

#include <atomic>
#include <mutex>

#include "PlatformDefs.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

typedef struct stDVDAudioFrame DVDAudioFrame;

class CDVDClock;

class CAudioSinkAE : IAEClockCallback
{
public:
  explicit CAudioSinkAE(CDVDClock *clock);
  ~CAudioSinkAE() override;

  void SetVolume(float fVolume);
  void SetDynamicRangeCompression(long drc);
  void Pause();
  void Resume();
  bool Create(const DVDAudioFrame &audioframe, AVCodecID codec, bool needresampler);
  bool IsValidFormat(const DVDAudioFrame &audioframe);
  void Destroy(bool finish);
  unsigned int AddPackets(const DVDAudioFrame &audioframe);
  //! a stream worker (design 17): AddPackets copies what fits and returns, and
  //! the fd is written when the stream frees a buffer (-1 clears)
  void SetNonBlocking(bool on, int wakeFd);
  //! false: there is space now; true: a buffer back wakes the worker's fd
  bool ArmSpaceWake();
  double GetPlayingPts();
  double GetCacheTime();
  double GetCacheTotal(); // returns total time a stream can buffer
  double GetMaxDelay(); // returns total time of audio in AE for the stream
  double GetDelay(); // returns the time it takes to play a packet if we add one at this time
  double GetSyncError();
  void SetSyncErrorCorrection(double correction);

  /*!
   * \brief Returns the resample ratio, or 0.0 if unknown/invalid
   */
  double GetResampleRatio();

  void SetResampleMode(int mode);
  void Flush();
  void Drain();
  void AbortAddPackets();
  //! Stop (true), or allow again (false), Create() waiting on a suspended engine.
  //! Separate from the AddPackets abort, which Create/AddPackets clear on entry and
  //! which must not cut a draining close short.
  void AbortCreate(bool abort);
  bool IsEngineSuspended() const;
  //! false: nothing can take a frame (no stream, e.g. a failed re-create)
  bool HasStream();

  double GetClock() override;
  double GetClockSpeed() override;
  bool IsClockPhasePending() override;
  double GetClockPhase() override;
  bool GetScheduledStart(int64_t& startNs, double& startClockMs, unsigned int& epoch) override;
  void ScheduledStartDone(unsigned int epoch) override;
  void ScheduledStartTaken(unsigned int epoch) override;
  void ScheduledStartReleased(unsigned int epoch) override;
  double GetHoldFrom() override;

  CAEStreamInfo::DataType GetPassthroughStreamType(AVCodecID codecId, int samplerate, int profile);

protected:
  IAE::StreamPtr m_pAudioStream;
  bool m_nonBlocking = false;
  int m_wakeFd = -1;
  double m_playingPts;
  double m_timeOfPts;
  double m_syncError;
  unsigned int m_syncErrorTime;
  double m_resampleRatio = 0.0; // invalid
  CCriticalSection m_critSection;

  AEDataFormat m_dataFormat;
  unsigned int m_sampleRate;
  int m_iBitsPerSample;
  bool m_bPassthrough;
  CAEChannelInfo m_channelLayout;
  CAEStreamInfo::DataType m_dataType;
  bool m_bPaused;

  std::atomic_bool m_bAbort;
  // a Create() wait for a suspended engine ran out; don't block again until it resumes
  bool m_suspendWaitExpired = false;
  unsigned int m_dtsFrameSamples = 0;
  std::atomic_bool m_abortCreate{false};
  CDVDClock *m_pClock;
};
