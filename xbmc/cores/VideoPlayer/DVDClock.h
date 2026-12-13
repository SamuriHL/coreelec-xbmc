/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "threads/CriticalSection.h"

#include <atomic>
#include <memory>
#include <stdint.h>

class CVideoReferenceClock;

class CDVDClock
{
public:

  CDVDClock();
  ~CDVDClock();

  double GetClock(bool interpolated = true);
  double GetClock(double& absolute, bool interpolated = true);

  double ErrorAdjust(double error, const char* log);
  void Discontinuity(double clock, double absolute);
  void Discontinuity(double clock = 0LL)
  {
    Discontinuity(clock, GetAbsoluteClock());
  }

  void Reset();
  void SetSpeed(int iSpeed);
  void SetSpeedAdjust(double adjust);
  double GetSpeedAdjust() const;

  double GetClockSpeed()
      const; /**< get the current speed of the clock relative normal system time */

  /* tells clock at what framerate video is, to  *
   * allow it to adjust speed for a better match */
  int UpdateFramerate(double fps, double* interval = NULL);

  void SetMaxSpeedAdjust(double speed);

  double GetAbsoluteClock(bool interpolated = true);
  double GetFrequency() { return (double)m_systemFrequency ; }

  bool GetClockInfo(int& MissedVblanks, double& ClockSpeed, double& RefreshRate) const;
  //! phaseGeneration: GetVsyncPhaseGeneration() when the phase was measured
  void SetVsyncAdjust(double adjustment, unsigned int phaseGeneration);
  double GetVsyncAdjust();
  //! renderer reset: no phase, and the display's phase is still to come
  void ResetVsyncAdjust();
  //! no phase; settled = none is coming either (clock sync is off)
  void ClearVsyncAdjust(bool settled);
  //! the display is lost: no phase, and the returning display's is to come
  void LoseVsyncAdjust();
  //! the renderer was reset and has not published this display's phase yet
  bool IsVsyncAdjustPending() const;
  //! changes whenever the phase is dropped, reset or carried across a pause:
  //! samples measured under an older generation belong to a phase that no
  //! longer holds. hasPhase: a phase is held (carried, or not yet dropped).
  unsigned int GetVsyncPhaseGeneration(bool& hasPhase) const;
  //! no phase is coming soon (no frame is being played): stop waiting for one
  void SettleVsyncAdjust();
  //! A scheduled (re)start that lands on a vblank publishes its phase, 0, at
  //! the instant instead of waiting for the renderer to measure it; whole-frame
  //! steps go by the longer of a frame and a vblank (design 16.29, rev 3a)
  void SetGridPhase(bool enabled);
  //! the renderer's clock sync: a phase exists only while it runs
  void SetClockSyncEnabled(bool enabled);
  //! the phase published by a grid landing, while its generation holds
  bool GetGridLanding(unsigned int phaseGeneration, double& phase) const;

  void Pause(bool pause);
  bool IsPaused() const;
  //! Issue 27: the player's read blocks and the outputs ran dry. The presentation coordinator
  //! freezes the clock at `clock` without the clock's lock (token: the read's start, never 0);
  //! readers see it at `clock` and paused until the player ends the freeze
  void StarveFreeze(int64_t token, double clock);
  //! the coordinator: the read returned before the freeze took; withdrawn if still `token`'s
  //! true: withdrawn here (false: none, or the player ended it first)
  bool StarveWithdraw(int64_t token);
  //! the player, after each read: a freeze becomes a pause at its clock (never past the clock as
  //! it ran). false: none
  bool EndStarveFreeze(double& clock, double& ranOn);
  //! ISS27-D2: a starvation's pause (its freeze, or P's stall under V's held picture) until the
  //! resume or a withdraw: the paused selection keeps no display latency (the frames after the
  //! held clock were never out). Lock-free
  bool StarveHold() const { return m_starveHold.load(std::memory_order_acquire); }
  void SetStarveHold() { m_starveHold.store(true, std::memory_order_release); }
  void ClearStarveHold() { m_starveHold.store(false, std::memory_order_release); }
  //! ISS27-D2: the audio offset plus the vsync adjustment (DVD time), lock-free for the coordinator
  double AudioLead() const { return m_audioLeadPub.load(std::memory_order_relaxed); }
  //! a paused clock moved to `clock`: not under the display hold's Pause(), a scheduled resume or
  //! a freeze. A user pause (speed 0) after a stall keeps the stall's resume, so its play moves
  //! the clock the same way
  bool MoveHeldClock(double clock);
  void Advance(double time);

  //! Resume the clock held at speed 0 at a scheduled instant instead of now
  //! (design §15, step 2.2): it stays paused for `lead` seconds, then runs at
  //! iSpeed anchored exactly at that instant, so the audio output can land its
  //! first sample there. Any other writer before then cancels the schedule,
  //! except SetSpeed at the scheduled speed, which it already applies.
  //! startNs: the instant (CLOCK_MONOTONIC); startClock: the clock there.
  //! false (the clock resumed now) if it was not held at speed 0.
  //! atFrame: the held clock is a frame's pts (not the first audio's)
  bool ScheduleResume(int iSpeed, double lead, int64_t& startNs, double& startClock,
                      bool atFrame = false);
  //! A user resume as a scheduled start (design §16.21): the clock held at
  //! speed 0 resumes at normal speed reading `clock` at the vblank `lead`
  //! seconds from now. false (nothing changed) unless held, with the vblank
  //! grid known and `clock` ahead of the held clock by at most maxStep.
  bool ScheduleResumeAt(double clock, double maxStep, double lead, int64_t& startNs,
                        double& startClock);
  //! Ends a Pause(true) as ScheduleResumeAt when it was taken at normal
  //! speed; otherwise, or off the grid, resumes at once as Pause(false).
  bool UnpauseAt(double clock, double maxStep, double lead, int64_t& startNs, double& startClock);
  //! 5.E2-7: the speed a resume resumes to, in one locked read: the speed recorded during a
  //! Pause(true) (m_speedAfterPause is current only then), else the caller's
  int GetResumeSpeed(int callerSpeed) const;
  //! 5.E2-7 (unused until E2-9): resume from where the clock stands, on the grid, `lead` seconds
  //! from now; a Pause(true) is first turned into a speed hold without letting the clock run
  bool ScheduleResumeInPlace(double lead, int64_t& startNs, double& startClock);
  //! A start on the running clock for a stream that joins it (an audio track
  //! switch, design 15.34): the audio output lands its first sample at a vblank
  //! `lead` seconds from now. false if the clock is held or a resume pending.
  bool ScheduleJoin(double lead, int64_t& startNs, double& startClock);
  //! the scheduled resume, while no writer has changed the clock since and it is current
  //! (IsScheduleCurrentLocked)
  bool GetScheduledStart(int64_t& startNs, double& startClock, unsigned int& epoch) const;
  //! the BD-J release: the instant of the start this timeline began with (the schedule, while no
  //! writer has changed the clock since; one no stream took only for 2 s past it)
  bool GetStartInstant(int64_t& startNs) const;
  //! ActiveAE: the scheduled start `epoch` committed, was cancelled, or did not land
  void ScheduledStartDone(unsigned int epoch);
  //! ActiveAE: a stream took the scheduled start `epoch`; it reports its verdict (Done) or
  //! gives it back (Released)
  void ScheduledStartTaken(unsigned int epoch);
  //! ActiveAE: the stream that took `epoch` was flushed before its verdict
  void ScheduledStartReleased(unsigned int epoch);
  //! the player: its audio stream closed, so no taker of the schedule is left
  void ScheduledStartTakerGone();
  //! player_core #7 (validated SoCs): the schedule's fate by events (taken, verdict), not by
  //! the 2 s bound
  void SetScheduleByEvents(bool on);
  //! a scheduled start the audio has not committed or given up yet, while ActiveAE can still take
  //! it (IsScheduleCurrentLocked); a speed change now would cancel it
  bool IsScheduledStartOpen() const;
  //! the player holds the clock for a start (it then resumes or schedules it)
  void SetStartHeld(bool held);
  //! a user pause: the pts of the first frame not yet released, from which the
  //! audio output keeps what it has not played (design §16.22); 0: none
  void SetHoldFrom(double pts);
  double GetHoldFrom() const;
  //! The user's audio offset as the audio output plays it (positive: audio
  //! earlier), changed only where the audio lands anew
  void SetAudioOffset(double offset);
  double GetAudioOffset() const;
  //! a start the clock has yet to make: held for it (startNs 0), or scheduled
  //! and not yet reached (startNs its CLOCK_MONOTONIC instant). startClock is
  //! the clock it starts from. A frame shown before then is shown into a clock
  //! that has not started, so selection must use the clock on screen then.
  bool GetPendingStart(int64_t& startNs, double& startClock);

protected:
  //! caller holds m_critSection
  void DropVsyncPhase(bool settled);
  //! a phase reduced to one frame, on the side of the phase held (or last held)
  double ReduceVsyncAdjust(double adjustment) const;
  //! caller holds m_critSection
  void Rebase(double clock, double absolute);
  //! caller holds m_critSection
  void SetSpeedAt(int iSpeed, int64_t current);
  //! caller holds m_critSection: resume now if the scheduled instant has come
  void ApplyScheduledResume(int64_t current);
  //! caller holds m_critSection
  void CancelScheduledResume();
  //! caller holds m_critSection: a frame, or a vblank when that is longer
  double StepTime() const;
  double SystemToAbsolute(int64_t system) const;
  int64_t AbsoluteToSystem(double absolute) const;
  double SystemToPlaying(int64_t system);
  //! caller holds m_critSection: the reference-clock time of the vblank at
  //! least `lead` seconds from `current`; sets m_scheduleNs to it
  int64_t ScheduleInstant(int64_t current, double lead, bool* onGrid = nullptr);
  static unsigned int NextScheduleEpoch();
  //! caller holds m_critSection: the schedule is still the current start; the one rule for
  //! ActiveAE and P. Today's: valid, its instant + 2 s not past. By events: valid, no verdict,
  //! and taken (a dead output's bound: SCHEDULE_TAKEN_PEER_NS) or not taken and the instant
  //! + 2 s not past. `expired`: the bound that ended it, the first time for its epoch
  bool IsScheduleCurrentLocked(const char*& expired) const;
  //! RPTIMEOUT for a bound IsScheduleCurrentLocked found passed (called after the lock)
  static void LogScheduleExpired(const char* expired, unsigned int epoch);
  //! a taken start's bound past its instant: ActiveAE's last verdict is the first buffer's
  //! landing (at most 5 s past the instant) + 1 s; only a dead output reaches this
  static constexpr int64_t SCHEDULE_TAKEN_PEER_NS = 8000000000LL;

  mutable CCriticalSection m_critSection;
  //! issue 27: the starvation freeze (written lock-free by the coordinator; 0: none)
  std::atomic<int64_t> m_starveToken{0};
  std::atomic<double> m_starveClock{0.0};
  double m_holdFrom = 0.0;
  int64_t m_systemUsed;
  int64_t m_startClock;
  int64_t m_pauseClock;
  double m_iDisc;
  bool m_bReset;
  bool m_paused;
  int m_speedAfterPause;
  std::unique_ptr<CVideoReferenceClock> m_videoRefClock;

  int64_t m_systemFrequency;
  int64_t m_systemOffset;
  CCriticalSection m_systemsection;

  int64_t m_systemAdjust;
  int64_t m_lastSystemTime;
  double m_speedAdjust;
  double m_vSyncAdjust;
  bool m_vSyncAdjustPending = false;
  bool m_vSyncAdjustHasPhase = false;
  double m_vSyncAdjustHint = 0.0; // the phase last held before a drop
  bool m_vSyncAdjustHintValid = false;
  double m_audioOffset = 0.0;
  std::atomic<double> m_audioLeadPub{0.0}; //!< m_audioOffset + m_vSyncAdjust, published
  std::atomic<bool> m_starveHold{false};
  void PublishAudioLead();
  unsigned int m_vSyncPhaseGeneration = 0;
  double m_frameTime;
  double m_vblankTime = 0.0;
  bool m_gridPhase = false;
  bool m_clockSyncEnabled = false;
  bool m_scheduleOnGrid = false;
  bool m_gridLanded = false;
  double m_gridLandingPhase = 0.0;
  unsigned int m_gridLandingGeneration = 0;

  double m_maxspeedadjust;
  CCriticalSection m_speedsection;

  int64_t m_resumeAt = 0; // reference-clock time of a pending scheduled resume
  bool m_startHeld = false;
  int m_resumeSpeed = 0;
  bool m_scheduleValid = false;
  int64_t m_scheduleNs = 0;
  double m_scheduleClock = 0.0;
  unsigned int m_scheduleEpoch = 0;
  unsigned int m_scheduleDoneEpoch = 0;
  bool m_scheduleByEvents = false; //!< player_core #7 (validated SoCs)
  unsigned int m_scheduleTakenEpoch = 0; //!< the epoch an ActiveAE stream holds (0: none)
  mutable unsigned int m_scheduleExpiredLogged = 0; //!< the epoch whose RPTIMEOUT was logged
};
