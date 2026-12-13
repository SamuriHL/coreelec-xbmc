/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DVDClock.h"

#include "VideoReferenceClock.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "utils/MathUtils.h"
#include "utils/TimeUtils.h"
#include "utils/log.h"

#include <atomic>
#include <cmath>
#include <time.h>
#include <inttypes.h>
#include <math.h>
#include <memory>
#include <mutex>

CDVDClock::CDVDClock()
{
  std::unique_lock lock(m_systemsection);

  m_pauseClock = 0;
  m_bReset = true;
  m_paused = false;
  m_speedAfterPause = DVD_PLAYSPEED_PAUSE;
  m_iDisc = 0;
  m_maxspeedadjust = 5.0;
  m_systemAdjust = 0;
  m_speedAdjust = 0;
  m_startClock = 0;
  m_vSyncAdjust = 0;
  m_frameTime = DVD_TIME_BASE / 60.0;

  m_videoRefClock = std::make_unique<CVideoReferenceClock>();
  m_lastSystemTime = m_videoRefClock->GetTime();
  m_systemOffset = m_videoRefClock->GetTime();
  m_systemFrequency = CurrentHostFrequency();
  m_systemUsed = m_systemFrequency;
}

CDVDClock::~CDVDClock() = default;

// Returns the current absolute clock in units of DVD_TIME_BASE (usually microseconds).
double CDVDClock::GetAbsoluteClock(bool interpolated /*= true*/)
{
  std::unique_lock lock(m_systemsection);

  int64_t current;
  current = m_videoRefClock->GetTime(interpolated);

  return SystemToAbsolute(current);
}

double CDVDClock::GetClock(bool interpolated /*= true*/)
{
  std::unique_lock lock(m_critSection);

  int64_t current = m_videoRefClock->GetTime(interpolated);
  ApplyScheduledResume(current);
  m_systemAdjust += m_speedAdjust * (current - m_lastSystemTime);
  m_lastSystemTime = current;

  const double playing = SystemToPlaying(current);
  if (m_starveToken.load())
    return std::min(playing, m_starveClock.load());
  return playing;
}

void CDVDClock::StarveFreeze(int64_t token, double clock)
{
  m_starveClock.store(clock);
  m_starveHold.store(true);
  m_starveToken.store(token);
}

bool CDVDClock::StarveWithdraw(int64_t token)
{
  if (!m_starveToken.compare_exchange_strong(token, 0))
    return false;
  m_starveHold.store(false);
  return true;
}

bool CDVDClock::EndStarveFreeze(double& clock, double& ranOn)
{
  if (!m_starveToken.load())
    return false;
  std::unique_lock lock(m_critSection);
  if (!m_starveToken.exchange(0))
    return false;
  // the clock as it ran on under the freeze, then paused where the freeze held it: the frames
  // and the sound after the last ones out resume from there, as from a stall caught at once
  const int64_t current = m_videoRefClock->GetTime();
  ApplyScheduledResume(current);
  m_systemAdjust += m_speedAdjust * (current - m_lastSystemTime);
  m_lastSystemTime = current;
  CancelScheduledResume();
  SetSpeedAt(DVD_PLAYSPEED_PAUSE, current);
  const double at = SystemToPlaying(current);
  const double target = std::min(at, m_starveClock.load());
  if (m_pauseClock)
    m_pauseClock += static_cast<int64_t>(
        std::llround((target - at) * static_cast<double>(m_systemUsed) / DVD_TIME_BASE));
  DropVsyncPhase(false);
  clock = target;
  ranOn = at - target;
  return true;
}

bool CDVDClock::MoveHeldClock(double clock)
{
  std::unique_lock lock(m_critSection);
  if (!m_pauseClock || m_paused || m_resumeAt || m_starveToken.load())
    return false;
  const int64_t current = m_videoRefClock->GetTime();
  const double at = SystemToPlaying(current);
  m_pauseClock += static_cast<int64_t>(
      std::llround((clock - at) * static_cast<double>(m_systemUsed) / DVD_TIME_BASE));
  DropVsyncPhase(false);
  return true;
}

double CDVDClock::GetClock(double& absolute, bool interpolated /*= true*/)
{
  int64_t current = m_videoRefClock->GetTime(interpolated);

  {
    std::unique_lock lock(m_systemsection);
    absolute = SystemToAbsolute(current);
  }

  // m_systemsection covers the absolute-clock conversion only. m_systemAdjust,
  // m_lastSystemTime, m_speedAdjust and everything SystemToPlaying() reads are
  // playing-clock state that every other accessor in this file guards with
  // m_critSection - including the single-argument GetClock() directly above,
  // which runs these same three lines under it. Holding only m_systemsection
  // here left this overload racing ErrorAdjust(), Discontinuity(), SetSpeed()
  // and its own sibling overload. The two locks are taken in sequence, never
  // nested, so this introduces no ordering constraint.
  std::unique_lock lock(m_critSection);

  ApplyScheduledResume(current);
  m_systemAdjust += m_speedAdjust * (current - m_lastSystemTime);
  m_lastSystemTime = current;

  const double playing = SystemToPlaying(current);
  if (m_starveToken.load())
    return std::min(playing, m_starveClock.load());
  return playing;
}

double CDVDClock::ReduceVsyncAdjust(double adjustment) const
{
  // ★ RenderManager derives this from fmod(renderPts - nextFramePts, frametime).
  // fmod takes the sign of its DIVIDEND, so the result spans
  // (-frametime, +frametime) - two full frame periods for a quantity that is
  // physically a sub-frame display phase. Left unreduced it parks near a whole
  // frame: measured on am9pro 2026-08-11 at -39.775ms of a 41.708ms frame, when
  // the true phase was -1.9ms.
  //
  // That matters because CAudioSinkAE::GetClock() adds this to the clock audio
  // is synced against, so audio gets aligned to a point displaced by almost a
  // full frame. And because the phase slides, the displacement slides with it:
  // over a 7.6 minute TrueHD run vsyncAdjust ramped +29.31ms while ActiveAE's
  // syncerror fell -29.31ms, their sum holding constant to within 0.01ms. That
  // is the entire "S6 TrueHD A/V drift" - ErrorAdjust then moves VIDEO a whole
  // frame to chase an error that was never physical. See
  // ../../../docs/s6_truehd_av_drift.md (samurihl work tree, NOT Kodi's docs/).
  //
  // ★ Deliberately reduced HERE rather than at the fmod in RenderManager. The
  // renderer feeds its own copy into "renderPts += frametime/2 - m_syncOffset",
  // where a whole-frame shift changes which frame is selected for display -
  // reducing it there would alter render cadence. Reducing it here cannot:
  // GetVsyncAdjust() has exactly two callers, CAudioSinkAE::GetClock() (the
  // defect) and the "!= 0" test in ErrorAdjust below, which a whole-frame shift
  // does not affect.
  //
  // fmod first so a pathological input cannot spin the range reduction.
  //
  // Near half a frame the two representatives are equally physical, and a
  // phase sitting there flips sides between windows - each flip steps the
  // clock audio is synced against by a whole frame. Keep the side already
  // published while the value stays within 3/4 of a frame (hysteresis), so
  // only a phase that really rotates on changes side.
  const double step = StepTime();
  if (step > 0.0)
  {
    adjustment = fmod(adjustment, step);
    if (adjustment > step / 2)
      adjustment -= step;
    else if (adjustment <= -step / 2)
      adjustment += step;
    // After a drop (pause, seek, display loss) the side is kept from the
    // phase last held: a resume lands on the park it measured against that
    // side, and the other would move it by a whole frame.
    if (m_vSyncAdjustHasPhase || m_vSyncAdjustHintValid)
    {
      const double previous = m_vSyncAdjustHasPhase ? m_vSyncAdjust : m_vSyncAdjustHint;
      const double other = adjustment > 0 ? adjustment - step : adjustment + step;
      if (fabs(other - previous) < fabs(adjustment - previous) &&
          fabs(other) <= step * 0.75)
        adjustment = other;
    }
  }

  return adjustment;
}

void CDVDClock::SetVsyncAdjust(double adjustment, unsigned int phaseGeneration)
{
  std::unique_lock lock(m_critSection);

  // measured before a drop that has happened since: it belongs to the old phase
  if (phaseGeneration != m_vSyncPhaseGeneration)
    return;

  m_vSyncAdjust = ReduceVsyncAdjust(adjustment);
  PublishAudioLead();
  m_vSyncAdjustHasPhase = true;
  m_vSyncAdjustPending = false;
}

void CDVDClock::ResetVsyncAdjust()
{
  std::unique_lock lock(m_critSection);
  m_vSyncAdjust = 0;
  PublishAudioLead();
  m_vSyncAdjustHasPhase = false;
  m_vSyncAdjustHintValid = false;
  m_vSyncAdjustPending = true;
  m_vSyncPhaseGeneration++;
}

void CDVDClock::ClearVsyncAdjust(bool settled)
{
  std::unique_lock lock(m_critSection);
  DropVsyncPhase(settled);
}

void CDVDClock::LoseVsyncAdjust()
{
  std::unique_lock lock(m_critSection);
  DropVsyncPhase(false);
  // pending even if no phase was held (sync was off before the display went):
  // the returning display is measured again, or settled if sync stays off
  m_vSyncAdjustPending = true;
}

void CDVDClock::DropVsyncPhase(bool settled)
{
  // A phase that is dropped while clock sync may still come back (display
  // lost, clock reset) is pending again: the renderer re-seeds it from its
  // next playing frame, and a passthrough start sync must not land before.
  if (settled)
    m_vSyncAdjustPending = false;
  else if (m_vSyncAdjustHasPhase)
    m_vSyncAdjustPending = true;
  if (m_vSyncAdjustHasPhase)
  {
    m_vSyncAdjustHint = m_vSyncAdjust;
    m_vSyncAdjustHintValid = !settled;
  }
  else if (settled)
    m_vSyncAdjustHintValid = false;
  m_vSyncAdjust = 0;
  PublishAudioLead();
  m_vSyncAdjustHasPhase = false;
  m_vSyncPhaseGeneration++;
}

void CDVDClock::SettleVsyncAdjust()
{
  std::unique_lock lock(m_critSection);
  m_vSyncAdjustPending = false;
}

void CDVDClock::SetGridPhase(bool enabled)
{
  std::unique_lock lock(m_critSection);
  m_gridPhase = enabled;
  m_clockSyncEnabled = false;
}

void CDVDClock::SetClockSyncEnabled(bool enabled)
{
  std::unique_lock lock(m_critSection);
  m_clockSyncEnabled = enabled;
}

bool CDVDClock::GetGridLanding(unsigned int phaseGeneration, double& phase) const
{
  std::unique_lock lock(m_critSection);
  if (!m_gridLanded || phaseGeneration != m_gridLandingGeneration)
    return false;
  phase = m_gridLandingPhase;
  return true;
}

double CDVDClock::StepTime() const
{
  // 50p at 25 Hz: a frame is half a vblank, and a step of one is off the grid
  if (m_gridPhase && m_vblankTime > m_frameTime)
    return m_vblankTime;
  return m_frameTime;
}

unsigned int CDVDClock::GetVsyncPhaseGeneration(bool& hasPhase) const
{
  std::unique_lock lock(m_critSection);
  hasPhase = m_vSyncAdjustHasPhase;
  return m_vSyncPhaseGeneration;
}

bool CDVDClock::IsVsyncAdjustPending() const
{
  std::unique_lock lock(m_critSection);
  return m_vSyncAdjustPending;
}

double CDVDClock::GetVsyncAdjust()
{
  std::unique_lock lock(m_critSection);
  return m_vSyncAdjust;
}

void CDVDClock::Pause(bool pause)
{
  std::unique_lock lock(m_critSection);
  CancelScheduledResume();

  if (pause && !m_paused)
  {
    if (!m_pauseClock)
      m_speedAfterPause = m_systemFrequency * DVD_PLAYSPEED_NORMAL / m_systemUsed;
    else
      m_speedAfterPause = DVD_PLAYSPEED_PAUSE;

    SetSpeed(DVD_PLAYSPEED_PAUSE);
    m_paused = true;
  }
  else if (!pause && m_paused)
  {
    m_paused = false;
    SetSpeed(m_speedAfterPause);
  }
}

bool CDVDClock::UnpauseAt(
    double clock, double maxStep, double lead, int64_t& startNs, double& startClock)
{
  std::unique_lock lock(m_critSection);
  CancelScheduledResume();
  if (!m_paused)
    return false;
  m_paused = false;
  if (m_speedAfterPause == DVD_PLAYSPEED_NORMAL &&
      ScheduleResumeAt(clock, maxStep, lead, startNs, startClock))
    return true;
  SetSpeed(m_speedAfterPause);
  return false;
}

int CDVDClock::GetResumeSpeed(int callerSpeed) const
{
  std::unique_lock lock(m_critSection);
  return m_paused ? m_speedAfterPause : callerSpeed;
}

bool CDVDClock::ScheduleResumeInPlace(double lead, int64_t& startNs, double& startClock)
{
  {
    std::unique_lock lock(m_critSection);
    if (m_paused)
    {
      // records the hold's speed (DC SetSpeedAt while m_paused), then leaves Pause(true) with the
      // clock still held at m_pauseClock: ScheduleResume refuses while m_paused
      SetSpeed(DVD_PLAYSPEED_PAUSE);
      m_paused = false;
    }
  }
  return ScheduleResume(DVD_PLAYSPEED_NORMAL, lead, startNs, startClock, true);
}

bool CDVDClock::IsPaused() const
{
  std::unique_lock lock(m_critSection);
  if (m_starveToken.load())
    return true;
  // a scheduled resume whose instant has come runs, though the next GetClock
  // applies it
  if (m_resumeAt && m_videoRefClock->GetTime() >= m_resumeAt)
    return false;
  return m_pauseClock != 0;
}

void CDVDClock::Reset()
{
  std::unique_lock lock(m_critSection);
  CancelScheduledResume();
  m_starveToken.store(0);
  m_starveHold.store(false);
  m_bReset = true;
}

bool CDVDClock::ScheduleResume(
    int iSpeed, double lead, int64_t& startNs, double& startClock, bool atFrame)
{
  std::unique_lock lock(m_critSection);
  CancelScheduledResume();
  const int64_t current = m_videoRefClock->GetTime();
  if (m_paused || !m_pauseClock || iSpeed != DVD_PLAYSPEED_NORMAL || lead <= 0.0)
  {
    SetSpeedAt(iSpeed, current);
    return false;
  }
  m_resumeAt = ScheduleInstant(current, lead, &m_scheduleOnGrid);
  m_scheduleOnGrid = m_scheduleOnGrid && atFrame;
  m_resumeSpeed = iSpeed;
  m_scheduleClock = SystemToPlaying(current);
  // whatever display phase was held belongs to a clock that started anywhere;
  // from a vblank it is nil, and the renderer measures it again once playing
  DropVsyncPhase(false);
  m_scheduleEpoch = NextScheduleEpoch();
  m_scheduleValid = true;
  startNs = m_scheduleNs;
  startClock = m_scheduleClock;
  return true;
}

unsigned int CDVDClock::NextScheduleEpoch()
{
  // unique across clocks: the audio output remembers the last start it landed
  static std::atomic<unsigned int> s_scheduleEpoch{0};
  return ++s_scheduleEpoch;
}

void CDVDClock::SetHoldFrom(double pts)
{
  std::unique_lock lock(m_critSection);
  m_holdFrom = pts;
}

void CDVDClock::SetAudioOffset(double offset)
{
  std::unique_lock lock(m_critSection);
  m_audioOffset = offset;
  PublishAudioLead();
}

void CDVDClock::PublishAudioLead()
{
  // ISS27-D2: a sample of pts p reaches the pins when clock + vsync adjust + audio offset >= p
  // (CAudioSinkAE::GetClock): the coordinator puts the sound's end on the clock with it, lock-free
  m_audioLeadPub.store(m_audioOffset + m_vSyncAdjust, std::memory_order_relaxed);
}

double CDVDClock::GetAudioOffset() const
{
  std::unique_lock lock(m_critSection);
  return m_audioOffset;
}

double CDVDClock::GetHoldFrom() const
{
  std::unique_lock lock(m_critSection);
  return m_holdFrom;
}

bool CDVDClock::ScheduleResumeAt(
    double clock, double maxStep, double lead, int64_t& startNs, double& startClock)
{
  std::unique_lock lock(m_critSection);
  if (m_paused || !m_pauseClock || m_resumeAt || lead <= 0.0)
    return false;
  const int64_t current = m_videoRefClock->GetTime();
  const double step = clock - SystemToPlaying(current);
  // a held clock already on the frame (a cancelled scheduled start: up to a few us past it) lands
  // there too; only a clock genuinely past the frame cannot
  if (step < -DVD_MSEC_TO_TIME(1) || step > maxStep)
    return false;
  bool onGrid = false;
  const int64_t at = ScheduleInstant(current, lead, &onGrid);
  if (!onGrid)
    return false;
  CancelScheduledResume();
  // the held clock moves on to `clock`: the frames up to it are already out
  m_pauseClock += static_cast<int64_t>(std::llround(step * static_cast<double>(m_systemUsed) / DVD_TIME_BASE));
  m_resumeAt = at;
  m_resumeSpeed = DVD_PLAYSPEED_NORMAL;
  m_scheduleOnGrid = true;
  m_scheduleClock = clock;
  DropVsyncPhase(false);
  m_scheduleEpoch = NextScheduleEpoch();
  m_scheduleValid = true;
  // the start's own selection (a pending start) takes the frames from here
  m_starveHold.store(false);
  startNs = m_scheduleNs;
  startClock = m_scheduleClock;
  return true;
}

int64_t CDVDClock::ScheduleInstant(int64_t current, double lead, bool* onGrid)
{
  struct timespec mono = {};
  clock_gettime(CLOCK_MONOTONIC, &mono);
  const int64_t monoNow = static_cast<int64_t>(mono.tv_sec) * 1000000000 + mono.tv_nsec;
  const int64_t leadSystem = static_cast<int64_t>(lead * m_systemFrequency);
  int64_t at = current + leadSystem;
  m_scheduleNs = monoNow + static_cast<int64_t>(lead * 1e9);

  // On a vblank: the clock then reads a frame's pts at every vblank, the
  // renderer's display phase is nil, and a frame is on screen when the clock
  // reads its pts - which is where the audio lands.
  int64_t vblankTime = 0, vblankHost = 0;
  double interval = 0.0, hostInterval = 0.0;
  if (m_videoRefClock->GetVblankGrid(vblankTime, vblankHost, interval, hostInterval) &&
      interval > 0.0 && m_systemFrequency == 1000000000)
  {
    const double k =
        std::ceil(static_cast<double>(current + leadSystem - vblankTime) / interval);
    at = vblankTime + static_cast<int64_t>(std::llround(k * interval));
    // host counter (CLOCK_MONOTONIC_RAW, ns) to CLOCK_MONOTONIC
    const int64_t hostToMono = monoNow - CurrentHostCounter();
    m_scheduleNs = vblankHost + static_cast<int64_t>(std::llround(k * hostInterval)) + hostToMono;
    if (onGrid)
      *onGrid = true;
  }
  return at;
}

bool CDVDClock::ScheduleJoin(double lead, int64_t& startNs, double& startClock)
{
  std::unique_lock lock(m_critSection);
  // a reset clock is re-anchored by its next reader: no start to place on it
  if (m_paused || m_pauseClock || m_resumeAt || m_bReset || lead <= 0.0)
    return false;
  const int64_t current = m_videoRefClock->GetTime();
  m_systemAdjust += m_speedAdjust * (current - m_lastSystemTime);
  m_lastSystemTime = current;
  const int64_t at = ScheduleInstant(current, lead);
  // the clock runs on: the start is where it will read then
  m_scheduleClock = SystemToPlaying(at);
  m_scheduleEpoch = NextScheduleEpoch();
  m_scheduleValid = true;
  startNs = m_scheduleNs;
  startClock = m_scheduleClock;
  return true;
}

bool CDVDClock::GetScheduledStart(int64_t& startNs, double& startClock, unsigned int& epoch) const
{
  const char* expired = nullptr;
  unsigned int expiredEpoch;
  {
    std::unique_lock lock(m_critSection);
    if (IsScheduleCurrentLocked(expired))
    {
      startNs = m_scheduleNs;
      startClock = m_scheduleClock;
      epoch = m_scheduleEpoch;
      return true;
    }
    expiredEpoch = m_scheduleEpoch;
  }
  LogScheduleExpired(expired, expiredEpoch);
  return false;
}

bool CDVDClock::GetStartInstant(int64_t& startNs) const
{
  std::unique_lock lock(m_critSection);
  if (!m_scheduleValid)
    return false;
  // player_core #7: a start a stream took, or that ended by its verdict, is this timeline's
  // start whenever it is asked; one no stream took stays answered for 2 s, as before
  if (!m_scheduleByEvents || (m_scheduleTakenEpoch != m_scheduleEpoch &&
                              m_scheduleDoneEpoch != m_scheduleEpoch))
  {
    struct timespec mono = {};
    clock_gettime(CLOCK_MONOTONIC, &mono);
    if (static_cast<int64_t>(mono.tv_sec) * 1000000000 + mono.tv_nsec >
        m_scheduleNs + 2000000000LL)
      return false;
  }
  startNs = m_scheduleNs;
  return true;
}

void CDVDClock::SetStartHeld(bool held)
{
  std::unique_lock lock(m_critSection);
  m_startHeld = held;
}

bool CDVDClock::GetPendingStart(int64_t& startNs, double& startClock)
{
  std::unique_lock lock(m_critSection);
  const int64_t current = m_videoRefClock->GetTime();
  if (m_resumeAt && current < m_resumeAt)
  {
    startNs = m_scheduleNs;
    startClock = m_scheduleClock;
    return true;
  }
  if (m_startHeld && m_pauseClock)
  {
    startNs = 0;
    startClock = SystemToPlaying(m_pauseClock);
    return true;
  }
  return false;
}

void CDVDClock::ScheduledStartDone(unsigned int epoch)
{
  std::unique_lock lock(m_critSection);
  m_scheduleDoneEpoch = epoch;
}

void CDVDClock::ScheduledStartTaken(unsigned int epoch)
{
  std::unique_lock lock(m_critSection);
  if (epoch == m_scheduleEpoch)
    m_scheduleTakenEpoch = epoch;
}

void CDVDClock::ScheduledStartReleased(unsigned int epoch)
{
  std::unique_lock lock(m_critSection);
  if (epoch == m_scheduleTakenEpoch)
    m_scheduleTakenEpoch = 0;
}

void CDVDClock::ScheduledStartTakerGone()
{
  std::unique_lock lock(m_critSection);
  m_scheduleTakenEpoch = 0;
}

void CDVDClock::SetScheduleByEvents(bool on)
{
  std::unique_lock lock(m_critSection);
  m_scheduleByEvents = on;
}

bool CDVDClock::IsScheduledStartOpen() const
{
  const char* expired = nullptr;
  unsigned int epoch;
  {
    std::unique_lock lock(m_critSection);
    // open while ActiveAE can still take it and has not reported it: the one rule GetScheduledStart
    // answers ActiveAE by, so P never treats as closed a start a sink is still landing
    if (m_scheduleDoneEpoch != m_scheduleEpoch && IsScheduleCurrentLocked(expired))
      return true;
    epoch = m_scheduleEpoch;
  }
  LogScheduleExpired(expired, epoch);
  return false;
}

bool CDVDClock::IsScheduleCurrentLocked(const char*& expired) const
{
  expired = nullptr;
  if (!m_scheduleValid)
    return false;
  struct timespec mono = {};
  clock_gettime(CLOCK_MONOTONIC, &mono);
  const int64_t now = static_cast<int64_t>(mono.tv_sec) * 1000000000 + mono.tv_nsec;
  // a start well past its instant landed or was abandoned: a stream starting
  // later (a reopened sink, a join that did not land) does not take it
  if (!m_scheduleByEvents)
    return now <= m_scheduleNs + 2000000000LL;
  // player_core #7: the fate, set by events. ActiveAE's verdict (committed, cancelled, did not
  // land, a pts jump) ends it; a landed or abandoned start is never taken again
  if (m_scheduleDoneEpoch == m_scheduleEpoch)
    return false;
  int64_t bound;
  if (m_scheduleTakenEpoch == m_scheduleEpoch)
  {
    // taken: ActiveAE reports every way out (its last verdict is its first buffer's landing,
    // at most 5 s past the instant, + 1 s); past that only a dead output, which nothing reports
    bound = SCHEDULE_TAKEN_PEER_NS;
    expired = "taken, no verdict from the audio output";
  }
  else
  {
    // not taken: a stream takes it at its first output sample and nothing says one never comes,
    // so the instant + 2 s stays the bound here
    bound = 2000000000LL;
    expired = "no stream took it";
  }
  if (now <= m_scheduleNs + bound)
  {
    expired = nullptr;
    return true;
  }
  if (m_scheduleExpiredLogged == m_scheduleEpoch)
    expired = nullptr;
  m_scheduleExpiredLogged = m_scheduleEpoch;
  return false;
}

void CDVDClock::LogScheduleExpired(const char* expired, unsigned int epoch)
{
  // after the lock: the coordinator reads this clock on every tick
  if (expired)
    CLog::Log(LOGWARNING, "RPTIMEOUT schedule: scheduled start {} past its bound ({})", epoch,
              expired);
}

void CDVDClock::ApplyScheduledResume(int64_t current)
{
  if (!m_resumeAt || current < m_resumeAt)
    return;
  const int64_t at = m_resumeAt;
  m_resumeAt = 0;
  // anchored at the scheduled instant, not at whenever a reader came by
  SetSpeedAt(m_resumeSpeed, at);
  // The clock reads the held frame's pts at a vblank: the phase is 0 now, not
  // after the renderer has measured it. Its first window replaces it, so a
  // phase that is not 0 after all is published as before.
  if (m_scheduleOnGrid && m_gridPhase && m_clockSyncEnabled &&
      m_resumeSpeed == DVD_PLAYSPEED_NORMAL)
  {
    m_vSyncAdjust = 0;
    PublishAudioLead();
    m_gridLandingPhase = 0;
    m_vSyncAdjustHasPhase = true;
    m_vSyncAdjustHintValid = false;
    m_vSyncAdjustPending = false;
    m_gridLandingGeneration = ++m_vSyncPhaseGeneration;
    m_gridLanded = true;
    CLog::Log(LOGINFO, "CDVDClock: grid landing at clock {:.6f}, phase 0 published",
              SystemToPlaying(at) / DVD_TIME_BASE);
  }
  else if (m_gridPhase)
    CLog::Log(LOGINFO,
              "CDVDClock: landing at clock {:.6f} left to the measurement (on a frame at a "
              "vblank {}, clock sync {})",
              SystemToPlaying(at) / DVD_TIME_BASE, m_scheduleOnGrid, m_clockSyncEnabled);
  m_scheduleOnGrid = false;
}

void CDVDClock::CancelScheduledResume()
{
  m_scheduleValid = false;
  m_scheduleOnGrid = false;
  if (!m_resumeAt)
    return;
  // the clock was going to run: run it now (or from the instant, if that has
  // come), so the writer that cancels finds it as it would have without the
  // schedule - never left at speed 0
  const int64_t at = std::min(m_videoRefClock->GetTime(), m_resumeAt);
  m_resumeAt = 0;
  SetSpeedAt(m_resumeSpeed, at);
}

void CDVDClock::Advance(double time)
{
  std::unique_lock lock(m_critSection);
  CancelScheduledResume();

  if (m_pauseClock)
  {
    m_pauseClock += time / DVD_TIME_BASE * m_systemFrequency;
  }
}

void CDVDClock::SetSpeed(int iSpeed)
{
  // this will sometimes be a little bit of due to rounding errors, ie clock might jump a bit when changing speed
  std::unique_lock lock(m_critSection);
  // the speed a scheduled resume runs at is already set for its instant: the
  // same speed again (a Play pressed, or the caching state ending, during the
  // lead) would only move the start off the vsync grid, ahead of the audio's
  // landing
  if (m_resumeAt && iSpeed == m_resumeSpeed)
    return;
  CancelScheduledResume();
  SetSpeedAt(iSpeed, m_videoRefClock->GetTime());
}

void CDVDClock::SetSpeedAt(int iSpeed, int64_t current)
{
  if (m_paused)
  {
    m_speedAfterPause = iSpeed;
    return;
  }

  if (iSpeed == DVD_PLAYSPEED_PAUSE)
  {
    if (!m_pauseClock)
      m_pauseClock = current;
    return;
  }
  // running again (a resume at once): the starvation's hold ends
  m_starveHold.store(false);

  int64_t newfreq = m_systemFrequency * DVD_PLAYSPEED_NORMAL / iSpeed;

  // Resuming from a pause shifts the clock by the pause length, and a speed
  // change rescales it: either way it now stands at another point of the
  // display's vsync cadence (measured am9pro: the phase moved 4 ms after a
  // resume, under an audio landing already made against the old one).
  if (m_pauseClock && newfreq == m_systemUsed && m_vSyncAdjustHasPhase && StepTime() > 0.0)
  {
    // A plain resume at the same speed with the phase held throughout: the
    // clock stood still for the pause while the display ran on at its fixed
    // rate, so the phase moved by exactly the pause length, modulo a frame
    // (measured am9pro, 9 pauses of 3-9 s: within 0.5 ms of the renderer's
    // own measurement). Carry it over instead of dropping it, so a resume
    // need not wait for a new one; the renderer still re-measures (the
    // generation changes) and replaces it.
    const double paused =
        static_cast<double>(current - m_pauseClock) * DVD_TIME_BASE / m_systemFrequency;
    m_vSyncAdjust = ReduceVsyncAdjust(m_vSyncAdjust + fmod(paused, StepTime()));
    PublishAudioLead();
    m_vSyncPhaseGeneration++;
  }
  else if (m_pauseClock || newfreq != m_systemUsed)
    DropVsyncPhase(false);
  if (m_pauseClock)
  {
    m_startClock += current - m_pauseClock;
    m_pauseClock = 0;
  }

  m_startClock = current - (int64_t)((double)(current - m_startClock) * newfreq / m_systemUsed);
  m_systemUsed = newfreq;
}

void CDVDClock::SetSpeedAdjust(double adjust)
{
  CLog::Log(LOGDEBUG, "CDVDClock::SetSpeedAdjust - adjusted:{:f}", adjust);

  std::unique_lock lock(m_critSection);
  m_speedAdjust = adjust;
}

double CDVDClock::GetSpeedAdjust() const
{
  std::unique_lock lock(m_critSection);
  return m_speedAdjust;
}

double CDVDClock::ErrorAdjust(double error, const char* log)
{
  std::unique_lock lock(m_critSection);

  // a starvation freeze owns the clock until P ends it (EndStarveFreeze pauses it where the
  // freeze holds it): a rebase from the capped reading would move that point
  if (m_starveToken.load())
    return 0;

  double clock, absolute, adjustment;
  clock = GetClock(absolute);

  // skip minor updates while speed adjust is active
  // -> adjusting buffer levels
  if (m_speedAdjust != 0 && error < DVD_MSEC_TO_TIME(100))
  {
    return 0;
  }

  adjustment = error;

  // a phase of exactly 0 (a grid landing) is a phase too
  if (m_vSyncAdjustHasPhase)
  {
    // Audio ahead is more noticeable then audio behind video.
    // Correct if aufio is more than 20ms ahead or more then
    // 27ms behind. In a worst case scenario we switch from
    // 20ms ahead to 21ms behind (for fps of 23.976)
    if (error > 0.02 * DVD_TIME_BASE)
      adjustment = StepTime();
    else if (error < -0.027 * DVD_TIME_BASE)
      adjustment = -StepTime();
    else
      adjustment = 0;
  }

  if (adjustment == 0)
    return 0;

  // a whole-frame step (or no phase at all): the display phase is unchanged
  CancelScheduledResume();
  Rebase(clock + adjustment, absolute);

  CLog::Log(LOGDEBUG, "CDVDClock::ErrorAdjust - {} - error:{:f}, adjusted:{:f}", log, error,
            adjustment);
  return adjustment;
}

void CDVDClock::Discontinuity(double clock, double absolute)
{
  std::unique_lock lock(m_critSection);
  CancelScheduledResume();
  m_starveToken.store(0);
  m_starveHold.store(false);
  Rebase(clock, absolute);
  // the clock now stands at an arbitrary point of the display's vsync cadence
  DropVsyncPhase(false);
}

void CDVDClock::Rebase(double clock, double absolute)
{
  m_startClock = AbsoluteToSystem(absolute);
  if(m_pauseClock)
    m_pauseClock = m_startClock;
  m_iDisc = clock;
  m_bReset = false;
  m_systemAdjust = 0;
  m_speedAdjust = 0;
}

void CDVDClock::SetMaxSpeedAdjust(double speed)
{
  std::unique_lock lock(m_speedsection);

  m_maxspeedadjust = speed;
}

//returns the refreshrate if the videoreferenceclock is running, -1 otherwise
int CDVDClock::UpdateFramerate(double fps, double* interval /*= NULL*/)
{
  //sent with fps of 0 means we are not playing video
  if(fps == 0.0)
    return -1;

  {
    // SetVsyncAdjust() and ErrorAdjust() both read m_frameTime under
    // m_critSection and divide by it; this write held no lock at all. Scoped so
    // it is released before m_speedsection is taken below - the two are never
    // held together anywhere in this file and this keeps it that way.
    std::unique_lock lock(m_critSection);
    m_frameTime = 1/fps * DVD_TIME_BASE;
  }

  //check if the videoreferenceclock is running, will return -1 if not
  double rate = m_videoRefClock->GetRefreshRate(interval);

  if (rate <= 0)
    return -1;

  {
    std::unique_lock lock(m_critSection);
    m_vblankTime = DVD_TIME_BASE / rate;
  }

  std::unique_lock lock(m_speedsection);

  double weight = (rate * 2) / fps;

  //set the speed of the videoreferenceclock based on fps, refreshrate and maximum speed adjust set by user
  if (m_maxspeedadjust > 0.05)
  {
    if (weight / MathUtils::round_int(weight) < 1.0 + m_maxspeedadjust / 100.0 &&
      weight / MathUtils::round_int(weight) > 1.0 - m_maxspeedadjust / 100.0)
      weight = MathUtils::round_int(weight);
  }
  double speed = (rate * 2.0 ) / (fps * weight);
  lock.unlock();

  m_videoRefClock->SetSpeed(speed);

  return rate;
}

bool CDVDClock::GetClockInfo(int& MissedVblanks, double& ClockSpeed, double& RefreshRate) const
{
  return m_videoRefClock->GetClockInfo(MissedVblanks, ClockSpeed, RefreshRate);
}

double CDVDClock::SystemToAbsolute(int64_t system) const
{
  return DVD_TIME_BASE * (double)(system - m_systemOffset) / m_systemFrequency;
}

int64_t CDVDClock::AbsoluteToSystem(double absolute) const
{
  return (int64_t)(absolute / DVD_TIME_BASE * m_systemFrequency) + m_systemOffset;
}

double CDVDClock::SystemToPlaying(int64_t system)
{
  int64_t current;

  if (m_bReset)
  {
    m_startClock = system;
    m_systemUsed = m_systemFrequency;
    if(m_pauseClock)
      m_pauseClock = m_startClock;
    m_iDisc = 0;
    m_systemAdjust = 0;
    m_speedAdjust = 0;
    DropVsyncPhase(false);
    m_bReset = false;
  }

  if (m_pauseClock)
    current = m_pauseClock;
  else
    current = system;

  return DVD_TIME_BASE * (double)(current - m_startClock + m_systemAdjust) / m_systemUsed + m_iDisc;
}

double CDVDClock::GetClockSpeed() const
{
  std::unique_lock lock(m_critSection);

  double speed = (double)m_systemFrequency / m_systemUsed;
  return m_videoRefClock->GetSpeed() * speed + m_speedAdjust;
}
