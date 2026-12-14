/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DisplayState.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Phase 5 step 5.B1: W, the one writer of link and DV state (design §2 I3, §4.1, §5). Jobs run
// one at a time, highest lane first, never preempted inside a job. A caller either waits for its
// job (Run) or posts it (Post). special://profile/outputworker_off runs every job inline on its
// caller, which is today's code.
//
// The write accounting logs each (target, thread) pair that writes link or DV state the first
// time it is seen ("OUTPUT write"), so a write that does not go through W shows up by name.

namespace OUTPUT
{

enum class Lane
{
  DECODER = 0, // TeardownPre/Post, DvPrepare, DvApply, disc-session engage/release
  RESTORE,
  START,
  MIDPLAY,
  SETTINGS,
  COUNT,
};

class COutputWorker
{
public:
  static COutputWorker& Get();
  ~COutputWorker() { Stop(); }

  void Start();
  void Stop();

  //! true when jobs run on W (started, and not outputworker_off)
  bool Active() const;
  //! outputworker_off, read once (valid before Start)
  static bool SwitchedOff();
  bool OnWorker() const;

  //! Runs fn on W and waits for it. Inline when W is not active or when called on W. Logs an
  //! ERROR once the wait passes errorAfter (as `RPTIMEOUT <rptimeout>` when named). The caller
  //! never abandons a job it waits for, so fn may use the caller's locals. An exception fn
  //! throws reaches the caller, as it would inline.
  void Run(Lane lane,
           const char* name,
           std::function<void()> fn,
           uint64_t generation = 0,
           std::chrono::milliseconds errorAfter = std::chrono::milliseconds(5000),
           const char* rptimeout = nullptr);
  //! Queues fn on W and returns (inline when W is not active; queued behind the running job
  //! when called on W). fn must capture by value.
  void Post(Lane lane, const char* name, std::function<void()> fn, uint64_t generation = 0);
  //! 5.B3-7a (O4): as Post, but dropped, and false, when W is not active (stopped, stopping or
  //! not yet started): never inline on the caller. fn must capture by value.
  bool PostIfRunning(Lane lane, const char* name, std::function<void()> fn, uint64_t generation = 0);
  //! Queues fn on W once after has passed (W's clock, 5.B2-6). Dropped, and false, when W is
  //! not active; a stop drops the ones not yet due. fn must capture by value.
  bool PostAfter(Lane lane,
                 const char* name,
                 std::chrono::milliseconds after,
                 std::function<void()> fn);
  //! jobs W has started (5.B2-5a: a shadow's reads raced one)
  uint64_t JobsStarted() const { return m_jobsStarted.load(); }
  //! E211-7: how long W has been inside its current job (0 when idle)
  std::chrono::milliseconds JobRunningFor() const;

  // 5.E2-3: the display word of design §4.7 as a shadow (docs/phase5_e2_plan.md E2-3). One packed
  // 64-bit word {state 4, sub 1, T 24, F 10, e 24, spanOpen 1}, CASed at today's transitions and
  // logged "WORD <old> -> <new> (row <n>)". A lost race re-reads and re-decides ("WORD race",
  // at most 4 tries, then "WORD CAS failed"); a hook whose row does not hold for the word it reads
  // logs "WORD skip" with HEAD's loss state beside it. Nothing reads the word for behaviour.
  // Every caller tests aml_transaction_shadow_on() first.
  enum class WordState : uint8_t
  {
    NONE = 0,
    STARTING,
    LEADING,
    FREEZING,
    LOST,
    CONVERTING,
    PAUSED,
    RESET_OWED,
    RETURNING,
  };
  struct SWord
  {
    WordState state = WordState::NONE;
    bool sub = false; //!< FREEZING: parked (else claimed); any other state: W's display hold
    uint32_t t = 0; //!< transaction id, 24 bits
    uint32_t f = 0; //!< file serial, 10 bits, 0 = no player
    uint32_t e = 0; //!< output epoch, 24 bits
    bool spanOpen = false;
  };
  //! one decision on the word read: the next word and its row, a precondition miss, or nothing
  struct SWordStep
  {
    enum class Kind
    {
      NOTHING,
      APPLY,
      SKIP,
    } kind = Kind::NOTHING;
    SWord next;
    const char* row = "";
    const char* note = nullptr;
    std::string expected; //!< SKIP: the word the row needs
    const char* explained = nullptr; //!< SKIP: why the miss is expected (logged at INFO)
  };
  //! a P hook's HEAD: its m_lossState now, and whether HEAD already left the state this hook
  //! mirrors (a skip is then explained)
  struct SWordHead
  {
    const char* name = nullptr;
    bool moved = false;
  };
  static uint64_t PackWord(const SWord& word);
  static SWord UnpackWord(uint64_t value);
  static std::string WordText(uint64_t value);
  uint64_t LoadWord() const { return m_word.load(std::memory_order_acquire); }
  //! W, a loss it detects (e+1, the span set): walk = the span's lost walk follows (row 11's
  //! claim for an open player), else a loss inside an open span (the re-stamp).
  //! 5.E2-11 D1.1: unstartedJobT, the T of an open Start job not started yet (0: none): a NONE
  //! word of that T takes row 9 (no claim, no FREEZE body)
  void WordLoss(bool walk, uint32_t unstartedJobT = 0);
  //! W, after the span's lost walk: a claim no player parked is released (row 13)
  void WordLossWalked();
  //! W, a mode set's commit (e+1)
  void WordCommitted(bool notConnected);
  //! W, the lost span's close: the span bit, when no player's return cleared it
  void WordSpanClosed(const char* row = nullptr);
  //! P, a file's open (today's start: row 29, or 28+29 for a next file); mirror is the player's
  //! own loss state. The new T, or 0 when the CAS failed
  uint32_t WordOpen(uint32_t ownT, WordState mirror);
  //! 5.E2-10 (D1 item 5): P, a disc reopen: NONE or STARTING{own T}, no span -> NONE{new T},
  //! F kept (row 3 inside an open start, else row 1). The new T, or 0 when refused
  uint32_t WordReopen(uint32_t ownT, bool reopenInStart, const char* cls);
  //! the FREEZE body begins (OnLostDisplay past its early returns); newcomer: on P (row 29)
  bool WordFreezeBody(uint32_t ownT, bool newcomer, const SWordHead& head);
  //! the FREEZE body done, the player's state LOST
  bool WordFrozen(uint32_t ownT, bool newcomer, const SWordHead& head);
  //! P's conversion to a pause (row 18's two steps)
  bool WordConverting(uint32_t ownT, const SWordHead& head);
  bool WordPaused(uint32_t ownT, const SWordHead& head);
  //! the display reset: the player's state RETURNING (rows 16, 20, 21+22, chosen from HEAD's
  //! state after the spin, headFrom), then NONE (row 23)
  void WordReturning(uint32_t ownT, WordState headFrom, const SWordHead& head);
  void WordReturned(uint32_t ownT, const SWordHead& head);
  //! P's stop (row 28)
  void WordStop(uint32_t ownT);
  //! 5.E2-8a (D2): P, an engaged start at CN's "output mode decided" opening: NONE{own T}, no
  //! span -> STARTING. False when the word is anything else (the open goes legacy)
  bool WordStarting(uint32_t ownT, bool decidedOnP = false, uint32_t* e = nullptr);
  //! 5.E2-8a (D2): P, the start's START point or its exit: STARTING{own T} -> NONE
  void WordStartDone(uint32_t ownT, const char* why);
  //! 5.E2-11 D1.5: P, START under the player guard: STARTING{own T, e, no span} -> NONE; false
  //! (logged) for any other word
  bool WordStart(uint32_t ownT, uint32_t e);

  // 5.E2-7: the word real for freezes outside starts (docs/phase5_e2_7_impl.md D1-D4). Called only
  // on a real freeze (aml_transaction_loss_real); every W call runs under the player guard.
  //! W, a walk meeting a player that still carries a real freeze, at FREEZING claimed (the span's
  //! claim), RETURNING or RESET_OWED: parked then LOST by CAS steps, no body, no e change (rows
  //! 12, 14; errata E6 as proposed). from: the state it started at. True when the word is LOST
  bool WordRefreeze(uint32_t ownT, WordState& from);
  //! W, the reset of a real freeze: LOST/PAUSED with the span -> RETURNING (row 20), LOST without
  //! -> RETURNING (row 16), CONVERTING -> RESET_OWED (row 21). from: the state before; returns the
  //! state after (NONE when no row applied)
  WordState WordReturnReal(uint32_t ownT, WordState& from, const SWordHead* head = nullptr);
  //! P, conversion step 2 meeting W's reset: RESET_OWED -> RETURNING (row 22)
  bool WordResetOwedReturning(uint32_t ownT);
  //! P, RESUME's end: RETURNING -> NONE expecting exactly the word read under the guard, e
  //! included; a change of e alone is retried (row 23). lostTo: the word found otherwise
  bool WordResumeDone(uint32_t ownT, uint64_t read, std::string& lostTo);
  //! W, a real session's commit: e+1 before the first link write (draft42:104), and the result
  //! logged after it
  //! 5.E2-11 D3.2: startingT, an open start's T: its STARTING word's commit is row 10
  void WordCommitAhead(uint32_t startingT = 0);
  void WordCommitResult(bool committed, bool notConnected);

  // 5.E2-4: W's request lists as a shadow (design §8.10; docs/phase5_e2_plan.md E2-4). Requests
  // (lanes 4 and 5: MIDPLAY and SETTINGS) take one id counter at their post, with their origin and
  // the file serial F the word read then; W logs at each dequeue what §8.10 would do ("DEFER shadow
  // <origin> id= F= T= -> run|deferred|held|dropped|pending") and whether the lowest id waiting
  // was taken ("ORDER shadow"). The deferred list and the after-list stay empty; W's busy mark,
  // JobEnded and SettleDone are logged. Nothing changes W's order or main's waits. Every caller
  // tests aml_transaction_shadow_on() first, except the queue's own tagging, which tests it.
  enum class StartPhase : int
  {
    NONE = 0,
    STARTING,
    LEADING,
  };
  //! P: the start window the word would read (the shadow word stays NONE through a start, E2-3):
  //! STARTING from CN's arm or a held start, LEADING until leadEndNs (CLOCK_MONOTONIC), NONE at
  //! the release, an unheld sync, a gate's end or the stop. owner: the player; a player's NONE or
  //! LEADING applies only to its own window, STARTING takes the window over. from: only when the
  //! phase is still that one (-1: any)
  void ShadowStartPhase(const void* owner,
                        StartPhase phase,
                        int64_t leadEndNs,
                        const char* why,
                        int from = -1);
  //! W: SETTLE's display reset done for a request (SettleDone{T, e})
  void ShadowSettleDone(uint64_t request);

  // 5.E2-12a (docs/phase5_e2_12_impl.md §1, D0, D4, D6): under aml_transaction_fold(), a
  // user-pick, a main-decision or (after the start's post) a vs10 request of the window's file is
  // deferred while the window is open; such a request is held in the after-list while the word
  // is frozen or the span open, and dropped by the ABORT rule. The window is keyed on F, opened
  // by P for an engaged start and closed only by P's DeferClose
  enum class DeferVerdict
  {
    DEFERRED,
    HELD,
    DROPPED,
  };
  //! the poster's callback for a request W did not run at its dequeue; on W or P, no lock held
  using VerdictFn = std::function<void(DeferVerdict verdict, uint64_t reqId, uint32_t reqF)>;
  //! Post with a verdict callback; the request id (0: not tagged, or run inline)
  uint64_t PostRequest(Lane lane, const char* name, std::function<void()> fn, VerdictFn onVerdict);
  //! Run with a verdict callback; false (fn not run now) when W deferred, held or dropped it.
  //! fn must capture by value (it may run later)
  bool RunRequest(Lane lane, const char* name, std::function<void()> fn, VerdictFn onVerdict);
  enum class DeferOutcome
  {
    LANDED,
    LEGACY,
    LEAD_LOSS,
    GATE,
    STOP,
    NEXT_FILE,
    SEGMENT, //!< a committed start's segment transition: the window carried open (D4.4)
    NO_VIDEO, //!< 5.E2-12b row 3b: nothing replays; picks dropped (the next title decides)
  };
  struct SDeferKey
  {
    uint32_t f = 0;
    uint32_t t = 0;
  };
  struct SDeferCounts
  {
    int replayed = 0;
    int folded = 0;
    int dropped = 0;
    bool mainDropped = false;
    bool closed = false;
  };
  //! P, before an engaged start's publish: opens the window on f (a reopen of the open f keeps
  //! the key; DeferReKey after the publish). The previous key, for a refused publish's restore
  SDeferKey DeferOpen(uint32_t f, uint32_t t);
  void DeferRestoreKey(const SDeferKey& key);
  //! P, after a reopen's successful publish
  void DeferReKey(uint32_t f, uint32_t t);
  //! P, the start's first post: vs10 requests of f defer from now on
  void DeferPosted(uint32_t f);
  //! P's StartDone step (D4): closes the window on f and replays or drops its requests in one
  //! step under m_mutex and the list lock (SEGMENT keeps them, carried); idempotent on f
  SDeferCounts DeferClose(uint32_t f, DeferOutcome outcome);
  //! the window of f is carried (no T yet)
  bool DeferCarried(uint32_t f) const;
  //! P: a deferred request folded into the start's decision (D1.3): never replayed
  void DeferMarkFolded(uint64_t reqId);
  static bool DeferrableOrigin(const char* origin);

  // 5.E2-12b D0 (docs/phase5_e2_12b_impl.md): a no-video disc screen's held record, keyed on F,
  // under the list lock; P sets and clears it, W's verdict and Restore read it
  struct SHeldClear
  {
    int replayed = 0;
    int dropped = 0;
    bool mainDropped = false;
  };
  void HoldRecord(uint32_t f, const DISPLAYSTATE::ModeFacts& mode);
  //! replays the held VS10 presses (marked replayed) or, with drop, drops them
  SHeldClear ClearHeld(uint32_t f, const char* why, bool drop);
  std::optional<DISPLAYSTATE::ModeFacts> HeldOutput(uint32_t f) const;
  //! 5.E2-12b-2 (code review L-2): f's no-video screen is held (12b-1's step or row 3c)
  bool HeldFor(uint32_t f) const;
  //! the busy mark's T (0: W idle)
  uint32_t BusyT() const;
  // 5.E2-12b-2 (docs/phase5_e2_12b2_impl.md D4, D5): a segment gap during playback and R4's owed
  // mark, each with the Restore target it pins (W's last committed mode; Q2b)
  void GapOpen(uint32_t f, const DISPLAYSTATE::ModeFacts& mode);
  //! the gap's held jobs re-queued (marked replayed) or, with drop, dropped
  SHeldClear GapClose(uint32_t f, const char* why, bool drop);
  void MarkOwed(uint32_t f, const DISPLAYSTATE::ModeFacts& mode);
  bool MarkOwedFor(uint32_t f) const;
  bool GapFor(uint32_t f) const;
  //! the owed mark cleared; its held jobs re-queued (re-verdicted at their dequeue)
  void TakeOwed(uint32_t f);
  //! W: every committed non-Restore set of file f is W's last commit (code review H-1: the pin's
  //! fallback when the link is out); while f's gap or mark is open it refreshes the target (r2 M-1)
  void RefreshTarget(uint32_t f, const DISPLAYSTATE::ModeFacts& mode);
  //! the stop / a next file: f's last commit forgotten (F wraps)
  void ForgetCommitted(uint32_t f);

private:
  //! read, decide, CAS, log; a lost race re-reads and re-decides (bounded). True when applied
  bool WordApply(const std::function<SWordStep(const SWord&)>& decide,
                 const SWordHead* head = nullptr);

  struct Result
  {
    bool done = false;
    bool notRun = false; //!< 5.E2-12a: deferred, held or dropped at its dequeue
    std::exception_ptr error;
  };

  struct Job
  {
    const char* name;
    std::function<void()> fn;
    uint64_t generation;
    uint64_t id;
    std::shared_ptr<Result> result; // guarded by m_mutex; null for a posted job
    // 5.E2-4 (shadow): a request's id, origin and the file serial F the word read at its post
    uint64_t reqId = 0;
    const char* origin = nullptr;
    uint32_t reqF = 0;
    // 5.E2-12a
    VerdictFn onVerdict;
    bool replayed = false;
    bool folded = false;
    //! Run's synchronous job: its fn may use the caller's locals, so it is never deferred/held
    bool mustRun = false;
  };

  struct TimedJob
  {
    std::chrono::steady_clock::time_point due;
    Lane lane;
    Job job;
  };

  COutputWorker() = default;
  void Process();
  //! moves the due timed jobs into their lanes (m_mutex held); the earliest left, if any
  std::optional<std::chrono::steady_clock::time_point> ReleaseDueLocked();
  //! 5.E2-4: a request lane's job takes its id, origin and F (m_mutex held)
  void TagRequestLocked(Lane lane, Job& job);
  //! 5.E2-4: the lowest request id waiting in lanes 4 and 5 (m_mutex held), 0 for none
  uint64_t LowestRequestLocked(Lane* lane) const;
  //! 5.E2-4: what §8.10 would do with a request W dequeued now
  std::string ShadowVerdict(const Job& job, const SWord& word, StartPhase phase) const;
  //! 5.E2-4: the start phase now (a lead past its end reads NONE)
  StartPhase ShadowPhaseNow() const;
  //! 5.E2-12a: what W does with a deferrable request now (list lock held); why for the log
  enum class Verdict
  {
    RUN,
    DEFER,
    HOLD,
    DROP,
    HELD_LIST, //!< 5.E2-12b: a VS10 press on a held screen, kept until the clear
  };
  Verdict DeferVerdictLocked(const Job& job, const SWord& word, std::string& why) const;
  //! a moved job back into its lane by request id (m_mutex held)
  void InsertByIdLocked(Lane lane, Job&& job);
  //! the after-list re-queued when the word is NONE with the span closed (m_mutex held)
  void RequeueAfterLocked();

  mutable std::mutex m_mutex;
  std::condition_variable m_cond;
  std::condition_variable m_doneCond;
  std::array<std::deque<Job>, static_cast<size_t>(Lane::COUNT)> m_lanes;
  std::vector<TimedJob> m_timed;
  std::thread m_thread;
  std::thread::id m_workerId;
  bool m_running = false;
  bool m_stop = false;
  bool m_stopping = false;
  uint64_t m_nextId = 1;
  std::atomic<uint64_t> m_jobsStarted{0};
  std::atomic<int64_t> m_jobSinceNs{0}; //!< steady clock ns at the current job's start, 0 idle
  // 5.E2-3: the display word (shadow) and its counters
  std::atomic<uint64_t> m_word{0};
  std::atomic<uint32_t> m_wordT{0};
  std::atomic<uint32_t> m_wordF{0};
  // 5.E2-4: W's list lock (a leaf: taken alone or inside m_mutex) and what it covers; the lists
  // stay empty in this step
  mutable std::mutex m_listMutex;
  uint64_t m_reqNext = 0;
  std::vector<std::pair<Lane, Job>> m_deferred; //!< 5.E2-12a: requests deferred in the window
  std::vector<std::pair<Lane, Job>> m_after; //!< 5.E2-12a: requests held in the after-list
  uint32_t m_deferF = 0; //!< the window's file (0: closed)
  uint32_t m_deferT = 0; //!< its start (0: carried across a segment gap)
  bool m_deferPosted = false;
  uint32_t m_abortF = 0; //!< the ABORT floor: requests of the stopped file posted before it
  // 5.E2-12b D0
  uint32_t m_heldF = 0;
  std::optional<DISPLAYSTATE::ModeFacts> m_heldOutput;
  std::vector<std::pair<Lane, Job>> m_heldList;
  mutable bool m_heldDroppedMain = false;
  uint32_t m_gapF = 0;
  uint32_t m_markOwedF = 0;
  //! the gap's / the owed mark's Restore target (the held record's is m_heldOutput)
  std::optional<DISPLAYSTATE::ModeFacts> m_pinnedOutput;
  //! code review H-1: W's last committed non-Restore mode and its file (list lock)
  uint32_t m_lastCommitF = 0;
  std::optional<DISPLAYSTATE::ModeFacts> m_lastCommitted;
  //! the pin for f: the wire's mode, else W's last commit for f (list lock held)
  bool PinLocked(uint32_t f, const DISPLAYSTATE::ModeFacts& wire);
  //! a job of f re-queued by the gap's or the mark's step (m_mutex held)
  int RequeueAfterOfLocked(uint32_t f, bool drop, std::vector<std::pair<VerdictFn, uint64_t>>& drops);
  uint64_t m_abortReqId = 0;
  uint32_t m_busyT = 0; //!< W's busy mark: the word's T while W runs a job
  bool m_busy = false;
  // 5.E2-4: the start window (P writes, W reads), its own leaf lock; nothing logs under it
  mutable std::mutex m_phaseMutex;
  StartPhase m_startPhase = StartPhase::NONE;
  int64_t m_leadEndNs = 0;
  const void* m_phaseOwner = nullptr;
  // test: special://profile/outputworker_stall holds "<job name> <ms>"; W sleeps before that job
  std::string m_stallJob;
  int m_stallMs = 0;
  int m_stallNth = 0; //!< 0: every matching job
  int m_stallSeen = 0;
};

//! records a write of link or DV state; target is a sysfs path or "drm:<property>"
void NoteWrite(const std::string& target);
//! from here on, sysfs writes of link or DV state are recorded too
void StartAccounting();
void StopAccounting();

//! the first line of the test hook file special://profile/<name>, or nullopt without the file
//! (always nullopt without RP_TEST_HOOKS, see aml_test_hook)
std::optional<std::string> ReadTestSwitch(const char* name);
//! a "<substep>[,<substep>]" bisect file (outputdrive_skip, hotplugworker_skip, vconfigure_skip),
//! logged by tag
std::vector<std::string> ReadSkipList(const char* name, const char* tag);

// 5.B2-1 test hooks: each special://profile/outputdrive_* file is read once, default off. The
// steps are design §4.2's ("1" park .. "8" display reset), at today's inline points.
//! outputdrive_stopat "<step> [ms]": posts a playback stop at that step, then waits <ms> there
void TestStopAt(const char* step);
//! 5.E2-8b: displaystate_mainstall "<where> <ms>": main sleeps once, the first time it reaches
//! where (activation: before it handles TMSG_SWITCHTOFULLSCREEN)
void TestMainStallOnce(const char* where);
//! outputdrive_commitfail "[n]": the n-th mode set after the boot set (default 1) fails once,
//! after its commit
bool TestCommitFail();
//! outputdrive_failunbound <n> [<count>] (test only, E211-9): mode sets n.. fail as the unbound
//! refusal does
//! (FAILED, marked unbound), the link untouched; while the switch exists W's re-read is skipped
bool TestFailUnbound();
bool TestFailUnboundActive();
//! outputdrive_reject "<mode-substring> [count]": the next count commits (default 1) of a mode
//! whose name contains the substring are rejected as the kernel does; only while W is active
bool TestRejectMode(const char* name);
//! outputdrive_demuxblock "<ms>": a mode set's lost walk makes P's next demux read sleep <ms>
void ArmDemuxBlock();
void TestDemuxBlock();
//! a player open drops an arm left by an earlier set
void DisarmDemuxBlock();
//! outputdrive_cstall "<ms> [n]": C withholds its ack of a mode set's park for <ms>; with n, only
//! of the n-th mode set's park after the boot set (5.B2-5b: a start whose retry is not stalled)
int TestCStallMs();
int TestCStallNth();
//! outputdrive_order "today": 5.B2-5c's A/B, W's mode sets keep B2-5b's order (the lost walk
//! after the planes off)
bool TestOrderToday();
//! outputdrive_skip "<substep>[,<substep>]": true for a listed 5.B2 sub-step (bisect only)
bool OutputDriveSkip(const std::string& substep);

//! 5.B2: GLES init records whether the presentation coordinator started
void NoteCoordinatorStarted(bool started);
//! 5.B2's switch (outputdrive_off), read at the first call: on needs DisplayState, a
//! validated SoC and a started coordinator; off = today's code
bool OutputDriveOn();

// 5.B2-5b: W runs main's mode sets (design §4.2, §4.5, §4.6)
//! the win system latches it once, when W starts after the boot set (OutputDriveOn, no
//! outputdrive_skip "B2-5b", and B2-3 and B2-4 on); false before that and under off
void NoteModeSetsOnW(bool on);
bool ModeSetsOnW();
//! 5.B2-6: SETTLE (the delayed display reset) on W's clock, and ActiveAE's device-change replay:
//! ModeSetsOnW and no outputdrive_skip "B2-6". Not latched (ModeSetsOnW is false until W starts);
//! the switch line is logged once
bool SettleOnW();
//! 5.V2-10: SETTLE tests W's own facts (W's committed reply, W's connected read) instead of main's
//! handler flags, and is armed on W at delay 0 too (Q12, Q13): SettleOnW, HotplugOnW, vconfigure
//! on and no vconfigure_skip "V2-10"; the switch line is logged once
bool SettleGatesOnW();
//! 5.B2-5c: the lost walk runs right after W's park (ModeSetsOnW, no outputdrive_skip "B2-5c",
//! no outputdrive_order "today")
bool LostFirstOn();
//! 5.B2-7: C runs the blocking plane-off commits (G's and S1''s), and no thread but W in its
//! park takes a presenter hold: ModeSetsOnW and no outputdrive_skip "B2-7"
bool PlaneOffOnC();

//! the reply W gave a request of main's (design §4.5)
enum class DriveReply
{
  NONE = 0,
  DONE,
  DONE_NO_CHANGE,
  NOT_COMMITTED,
  FAILED,
  FAILED_PARK, //!< not given from 5.B2-5b's park retry on (kept for RM's test)
  GAVE_UP, //!< main stopped waiting at 15 s: the outcome is unknown, not a failure
  // 5.E2-4: design §8.10's reply kinds, not given before E2-9
  HELD, //!< held in W's after-list
  DEFERRED, //!< deferred under a start's T
  DROPPED, //!< dropped by the ABORT rule or as a desktop set while a file is open
};
const char* DriveReplyName(DriveReply reply);
//! main: the reply of its last request, numbered (the give-up counts as FAILED)
void NoteDriveReply(DriveReply reply, bool failedUnbound = false);
//! E211-9: the last noted reply failed on an unbound connector (main only; reset at each reply)
bool LastDriveReplyUnbound();
//! 5.B3-7a (O2's one id space, unswitched): the next mode-set request id, from 1; main's
//! requests take it (today's only poster, so today's sequence)
uint64_t NextDriveId();
DriveReply LastDriveReply(uint64_t& seq);
//! 5.E2-8b D5 step 4: W's commit sequence, bumped by every set of any lane that reaches its
//! commit (a failed commit too); a set that does not records the current value
uint64_t NextCommitSeq();
uint64_t CommitSeq();
//! main: a request built inside this scope is the render manager's (origin=rm, r1 M4); startHeld:
//! the player holds a start for this decision (5.B2-6: a film start, Q6)
class CDriveOriginRm
{
public:
  explicit CDriveOriginRm(bool startHeld = false);
  ~CDriveOriginRm();
  CDriveOriginRm(const CDriveOriginRm&) = delete;
  CDriveOriginRm& operator=(const CDriveOriginRm&) = delete;

private:
  bool m_startHeld;
};
bool DriveOriginRm();
//! 5.E2-4: main: a resolution request made inside this scope has this origin (design §8.10:
//! user-pick, window-rule; main-decision is CDriveOriginRm's, vs10 and setting are W jobs' own).
//! The innermost scope wins. origin must be a string literal (InternRequestOrigin's)
class CRequestOrigin
{
public:
  explicit CRequestOrigin(const char* origin);
  ~CRequestOrigin();
  CRequestOrigin(const CRequestOrigin&) = delete;
  CRequestOrigin& operator=(const CRequestOrigin&) = delete;

private:
  const char* m_previous;
};
//! the calling thread's request origin, or nullptr
const char* CurrentRequestOrigin();
//! a static origin string for a message's text (TMSG_SETVIDEORESOLUTION's strParam); "tmsg" for
//! an unknown or empty one
const char* InternRequestOrigin(const std::string& origin);
//! the request is RM's for a start the player holds (5.B2-6, Q6)
bool DriveFilmStart();
//! 5.E2-12a D0.5: main: the set being made is one W defers in a window (fold on, a user-pick or
//! main-decision origin); posted: the open job is past NOT_POSTED (under skip amend GC drops it)
bool WillDeferSet(bool posted);
//! main: the RESOLUTION GC is setting, for a late reply's GC update (r1 L11)
void NoteDriveResolution(int res);
int DriveResolution();

// 5.B3: the hotplug path on W (design §6)
//! the win system latches the switches once, at W's start, after NoteModeSetsOnW, and logs
//! "HOTPLUGWORKER on|off (<reason>) hpdRestore N|Y|absent|unreadable hpdCb present|absent".
//! hotplugworker = ModeSetsOnW and no hotplugworker_off; hpdnorestore (B3-10's N write) =
//! hotplugworker, no hpdnorestore_off, no hotplugworker_nohpdcb and the parameter readable. Both
//! false before the latch and under off; HpdNoRestoreOn implies HotplugWorkerOn
void LatchHotplugWorker();
bool HotplugWorkerOn();
bool HpdNoRestoreOn();
//! hotplugworker_skip "<substep>[,<substep>]": true for a listed 5.B3 sub-step (bisect only)
bool HotplugWorkerSkip(const std::string& substep);
//! 5.B3-6: W's hotplug detection as a log-only shadow: HotplugWorkerOn and no
//! hotplugworker_skip "B3-6"; the switch line is logged once (read first at W's start)
bool DetectShadowOn();
//! 5.B3-7a: the ordering rules (O3: the lost generation re-checked by every reset inside
//! m_resourceSection; O4: the FD thread's post only to a running W): HotplugWorkerOn and no
//! hotplugworker_skip "B3-7a"; the switch line is logged once (read first at W's start)
bool OrderingOn();
//! 5.B3-7b: W runs the hotplug (the read, the Lost fan-out, the re-init, the caps and the Restore)
//! and main applies its replies: OrderingOn and no hotplugworker_skip "B3-7b"; the switch line
//! is logged once (read first at W's start)
bool HotplugOnW();
//! 5.B3-8: W's Restore takes §6 row 2's target (the video's mode as recorded, else §4.7's
//! no-player target: the GUI resolution, desktop as W's desktopMode, else the connector's
//! PREFERRED mode): HotplugOnW and no hotplugworker_skip "B3-8"; the switch line is logged once
//! (read first at W's start)
bool RestoreRow2On();
//! 5.B3-9a: W's Restore routes an unrouted connector the HPD read has settled (the dark branch)
//! = HotplugOnW() and no hotplugworker_skip "B3-9a"
bool DarkRoutingOn();
//! 5.B3-9b: W's Restore sends no forced UPDATE after its own mode commit on a lit link
//! = DarkRoutingOn() and no hotplugworker_skip "B3-9b"
bool LinkRequestOn();
//! 5.B3-10a: C latches a graphics refusal only when its retries, each after a GUI-only commit
//! that succeeded, are refused three times = LinkRequestOn() and no hotplugworker_skip
//! "B3-10a". RefusalConfirmLive is its latched value for C, false until the latch block reads it
bool RefusalConfirmOn();
bool RefusalConfirmLive();
//! 5.B3-9c: a reconnect that has no live mode gives a placeholder RES_DESKTOP ("dummy_l")
//! desktopMode's row = RefusalConfirmOn() and no hotplugworker_skip "B3-9c"
bool DesktopSlotOn();
//! 5.B3-10c: W writes hpd_restore N at its start (a plug-in stays dark for W's Restore), Y at
//! exit = DesktopSlotOn(), HpdNoRestoreOn() and no hotplugworker_skip "B3-10b" or "B3-10c"
bool HpdNoRestoreWriteOn();
//! W, at its start under HpdNoRestoreWriteOn: N, unless the exit has begun
void WriteHpdNoRestore();
//! W, at every hotplug event: ERROR once when the N it wrote reads otherwise (M8)
void CheckHpdNoRestore();
//! main, before W's stop: Y if W wrote N; no N write after it
void ExitHpdNoRestore();
//! 5.B3-10d: W records the video's mode only in a hotplug job that acts on its edge (no echo,
//! invalid read, wait or disconnected retry) = HpdNoRestoreWriteOn() and no hotplugworker_skip
//! "B3-10d"
bool VideoRecordOnActOn();
//! the win system notes it once, at main's first pump after W's start under HotplugOnW, when W's
//! hotplug job takes over; false before (the boot set's seed and caps still read main's table
//! on W, main waiting)
void NoteHotplugJobsOnW();
bool HotplugJobsOnW();

// 5.B3-1 test hooks: each special://profile/hotplugworker_* file is read once, default off
//! hotplugworker_hold "<ms>": in each hotplug job (B3-7b), or each B3-6 shadow job, W sleeps <ms>
//! between the job's receipt count and its HPD read (0: off). An edge inside the hold is read by
//! this job, and its receipt posts the next one
int TestHotplugHoldMs();
//! hotplugworker_gfxrefuse "<n>": G's graphics submits from its nth on (counted from G's start,
//! its boot submit included) carry FB_ID 0, which the kernel refuses on a lit CRTC; 0 = off
int TestGraphicsRefuseAt();
//! hotplugworker_offfail "<n>" (GT-D18 test): the n-th graphics plane off commit (counted from
//! C's start) is not made and reads as failed, the plane left on with its buffer; 0 = off
int TestGraphicsOffFailAt();
//! hotplugworker_holdhpd: a hotplug job that starts while hpd_state reads 0 spins (1 ms, at most
//! 30 s) until it reads 1, so the plug-out's read lands in the plug-in's hpd-to-callback window
bool TestHotplugHoldHpd();
//! hotplugworker_retry "<ms>": the P5-9 timer's first, shortest period (0: today's)
int TestHotplugRetryMs();
//! hotplugworker_capsfail "<n>": called once per reconnect's caps refresh; true at the n-th,
//! which then reports a one-mode list
bool TestHotplugCapsFail();
//! reads hotplugworker_capsfail's file without counting a refresh
void PrimeTestHotplugCapsFail();
//! hotplugworker_reinit "<period ms> <seconds>": an injected re-init job on W every period for
//! that long ({0, 0}: off)
std::pair<int, int> TestHotplugReinit();
//! hotplugworker_nohpdcb: W behaves as on a kernel without hpd_cb_state/hpd_cb_seq
bool TestHotplugNoHpdCb();
//! hotplugworker_racegap "<ms>": W sleeps between clearing jobQueued and reading receiptSeq
int TestHotplugRaceGapMs();
//! hotplugworker_settlegap "<ms>": under OrderingOn, W sleeps between SETTLE's outside reset
//! test and its lock, widening O3's race window for the B3-7a gate (0: off; 1-1000 ms, a
//! larger value is clamped). Primed at W's start under OrderingOn: no reset probes the file
int TestHotplugSettleGapMs();
//! vconfigure_handlerstall "<ms>" (test only, 5.V2-10's gate): main sleeps before the handler of
//! every done or not-committed set, holding SETTLE's main gates (0: off)
int TestHandlerStallMs();
//! hotplugworker_applythrow "<n> [times] [table|adopt]": called once per reply apply; true for
//! the n-th apply and the times-1 after it (times default 1): main throws in that apply, after its
//! table step, or inside it (table), or after the adopt's GC set (adopt)
bool TestHotplugApplyThrow();
//! where TestHotplugApplyThrow's apply throws: "after table" (the default), "table" or "adopt"
const char* TestHotplugApplyThrowAt();
//! hotplugworker_setafter "<ms>": a plug-in's receipt also posts, <ms> later, a settings
//! resolution change from main (-1: off)
int TestHotplugSetAfterMs();
//! hotplugworker_receiptlate <ms> (test only, P5-63 nocb): a plug-in's job is posted before its
//! receipt, which comes <ms> later with a job of its own
int TestHotplugReceiptLateMs();

} // namespace OUTPUT
