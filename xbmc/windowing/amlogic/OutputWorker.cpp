/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "OutputWorker.h"
#include "DisplayState.h"

#include "ServiceBroker.h"
#include "ThreadRole.h"
#include "filesystem/File.h"
#include "messaging/ApplicationMessenger.h"
#include "platform/linux/SysfsPath.h"
#include "utils/AMLUtils.h"
#include "utils/StringUtils.h"
#include "utils/log.h"

#include <pthread.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <cstdio>
#include <vector>

namespace OUTPUT
{
namespace
{
// the nodes that carry link or DV state; the GUI plane's encoding and the picture controls are
// presentation, not link state
bool IsOutputTarget(const std::string& path)
{
  static const char* const prefixes[] = {
      "/sys/module/aml_media/parameters/",
      "/sys/class/amdolby_vision/",
      "/sys/class/amhdmitx/",
      "/sys/class/display/",
  };
  static const char* const excluded[] = {
      "/sys/class/amdolby_vision/graphic_fmt",
      "/sys/module/aml_media/parameters/osd_pq_passthrough",
      "/sys/module/aml_media/parameters/osd_hlg_passthrough",
      "/sys/class/amdolby_vision/debug", // the decoder's layer switches (I3's decoder-side exception)
  };
  for (const char* p : excluded)
    if (path == p)
      return false;
  for (const char* p : prefixes)
    if (path.rfind(p, 0) == 0)
      return true;
  return false;
}

void ObserveSysfsWrite(const std::string& path)
{
  if (IsOutputTarget(path))
    NoteWrite(path);
}
} // namespace

void NoteWrite(const std::string& target)
{
  // each thread reports a target once, and once more after W starts, so a boot write cannot
  // hide a later stray of the same target
  const bool active = COutputWorker::Get().Active();
  thread_local std::set<std::string> reportedHere;
  const std::string key = active ? target : target + " (W not running)";
  if (reportedHere.count(key))
    return;
  reportedHere.insert(key);

  char name[16] = {};
  pthread_getname_np(pthread_self(), name, sizeof(name));
  const bool onW = COutputWorker::Get().OnWorker();
  // with the tid: a name over 15 characters cannot be set, so VideoPlayerVideo shows as VideoPlayer
  CLog::Log(LOGINFO, "OUTPUT write: {} by {}{} tid {}", target, onW ? "W" : name,
            onW ? "" : (active ? " (not W)" : " (not W, W not running)"), gettid());
}

void StartAccounting()
{
  CSysfsPath::SetWriteObserver(&ObserveSysfsWrite);
}

void StopAccounting()
{
  CSysfsPath::SetWriteObserver(nullptr);
}

COutputWorker& COutputWorker::Get()
{
  static COutputWorker worker;
  return worker;
}

namespace
{
constexpr uint32_t WORD_T_MASK = (1u << 24) - 1;
constexpr uint32_t WORD_F_MASK = (1u << 10) - 1;
constexpr uint32_t WORD_E_MASK = (1u << 24) - 1;

const char* WordStateName(COutputWorker::WordState state)
{
  switch (state)
  {
    using enum COutputWorker::WordState;
    case NONE:
      return "NONE";
    case STARTING:
      return "STARTING";
    case LEADING:
      return "LEADING";
    case FREEZING:
      return "FREEZING";
    case LOST:
      return "LOST";
    case CONVERTING:
      return "CONVERTING";
    case PAUSED:
      return "PAUSED";
    case RESET_OWED:
      return "RESET_OWED";
    case RETURNING:
      return "RETURNING";
  }
  return "?";
}

bool WordFrozenState(COutputWorker::WordState state)
{
  using enum COutputWorker::WordState;
  return state == LOST || state == CONVERTING || state == PAUSED || state == RESET_OWED ||
         state == RETURNING;
}

std::string WordOwned(const char* states, uint32_t ownT)
{
  return StringUtils::Format("{}{{T={}}}", states, ownT);
}
} // namespace

uint64_t COutputWorker::PackWord(const SWord& word)
{
  return static_cast<uint64_t>(static_cast<uint8_t>(word.state) & 0xf) |
         (static_cast<uint64_t>(word.sub ? 1 : 0) << 4) |
         (static_cast<uint64_t>(word.t & WORD_T_MASK) << 5) |
         (static_cast<uint64_t>(word.f & WORD_F_MASK) << 29) |
         (static_cast<uint64_t>(word.e & WORD_E_MASK) << 39) |
         (static_cast<uint64_t>(word.spanOpen ? 1 : 0) << 63);
}

COutputWorker::SWord COutputWorker::UnpackWord(uint64_t value)
{
  SWord word;
  word.state = static_cast<WordState>(value & 0xf);
  word.sub = (value >> 4) & 1;
  word.t = static_cast<uint32_t>(value >> 5) & WORD_T_MASK;
  word.f = static_cast<uint32_t>(value >> 29) & WORD_F_MASK;
  word.e = static_cast<uint32_t>(value >> 39) & WORD_E_MASK;
  word.spanOpen = (value >> 63) & 1;
  return word;
}

std::string COutputWorker::WordText(uint64_t value)
{
  const SWord w = UnpackWord(value);
  const char* sub = "";
  if (w.sub)
    sub = w.state == WordState::FREEZING ? " parked" : " held";
  else if (w.state == WordState::FREEZING)
    sub = " claimed";
  return StringUtils::Format("{}{{T={} F={} e={}{}{}}}", WordStateName(w.state), w.t, w.f, w.e,
                             sub, w.spanOpen ? " span" : "");
}

bool COutputWorker::WordApply(const std::function<SWordStep(const SWord&)>& decide,
                              const SWordHead* head)
{
  // design §4.7: CASes are read-and-retry loops (fc20 A1); a lost race re-reads and re-decides
  constexpr int TRIES = 4;
  const std::string headText =
      head ? StringUtils::Format(" lossState={}", head->name ? head->name : "?") : "";
  for (int attempt = 1;; ++attempt)
  {
    const uint64_t old = LoadWord();
    const SWordStep step = decide(UnpackWord(old));
    if (step.kind == SWordStep::Kind::NOTHING)
      return false;
    if (step.kind == SWordStep::Kind::SKIP)
    {
      // a precondition miss, not a race: HEAD's state beside it says whether HEAD moved on too
      const bool moved = head && head->moved;
      const char* why = step.explained ? step.explained : moved ? "HEAD moved on" : "unexplained";
      CLog::Log(moved || step.explained ? LOGINFO : LOGWARNING,
                "WORD skip (row {}): expected {} found {}{} ({})", step.row, step.expected,
                WordText(old), headText, why);
      return false;
    }
    const uint64_t desired = PackWord(step.next);
    uint64_t found = old;
    if (m_word.compare_exchange_strong(found, desired, std::memory_order_acq_rel))
    {
      CLog::Log(LOGINFO, "WORD {} -> {} (row {}){}{}{}", WordText(old), WordText(desired),
                step.row, step.note ? " " : "", step.note ? step.note : "",
                attempt > 1 ? StringUtils::Format(" (try {})", attempt) : std::string());
      return true;
    }
    if (attempt == TRIES)
    {
      CLog::Log(LOGWARNING, "WORD CAS failed (row {}): expected {} found {} after {} tries{}",
                step.row, WordText(old), WordText(found), TRIES, headText);
      return false;
    }
    CLog::Log(LOGINFO, "WORD race (row {}) retried: expected {} found {}{}", step.row,
              WordText(old), WordText(found), headText);
  }
}

namespace
{
using Step = COutputWorker::SWordStep;

Step Apply(const COutputWorker::SWord& next, const char* row, const char* note = nullptr)
{
  Step step;
  step.kind = Step::Kind::APPLY;
  step.next = next;
  step.row = row;
  step.note = note;
  return step;
}

Step Skip(const char* row, std::string expected)
{
  Step step;
  step.kind = Step::Kind::SKIP;
  step.row = row;
  step.expected = std::move(expected);
  return step;
}

// a held player's states (rows 15, 17, 19, 20)
bool WordHeldState(COutputWorker::WordState state)
{
  using enum COutputWorker::WordState;
  return state == LOST || state == CONVERTING || state == PAUSED;
}

constexpr const char* ROW_NOT_HELD = "none (HEAD: player not held)";

// 5.E2-8a (D2b): HEAD's freeze hooks meet the player's own STARTING when a loss falls between
// CN's opening and START; HEAD's freeze runs there until E2-11, so the miss is expected
Step SkipOwn(const COutputWorker::SWord& w, uint32_t ownT, const char* row, std::string expected)
{
  Step step = Skip(row, std::move(expected));
  if (w.t == ownT && w.state == COutputWorker::WordState::STARTING)
    step.explained = "STARTING: HEAD's freeze before E2-11";
  return step;
}
} // namespace

void COutputWorker::WordLoss(bool walk, uint32_t unstartedJobT)
{
  const bool inStart = unstartedJobT && aml_transaction_loss_in_start();
  WordApply(
      [walk, inStart, unstartedJobT](const SWord& w)
      {
        SWord n = w;
        n.e = (w.e + 1) & WORD_E_MASK;
        n.spanOpen = true;
        const char* note = walk ? "loss" : "loss inside the open span";
        switch (w.state)
        {
          using enum WordState;
          case NONE:
            if (!w.f)
              return Apply(n, "27", note);
            // 5.E2-11 D1.1: PRIME..SETTLE of an open start: the state is kept, no claim
            if (inStart && w.t == unstartedJobT)
              return Apply(n, "9", walk ? "a loss inside a start: no FREEZE body" : note);
            if (walk)
            {
              // a Lost job's claim; the walk's FREEZE body parks it
              n.state = FREEZING;
              n.sub = false;
              return Apply(n, "11", note);
            }
            return Apply(n, ROW_NOT_HELD, note);
          case RETURNING:
            n.state = FREEZING;
            n.sub = false;
            return Apply(n, "11", note);
          case LOST:
            return Apply(n, w.spanOpen ? "19" : "17", note);
          case CONVERTING:
          case PAUSED:
            return Apply(n, "19", note);
          case FREEZING:
            return Apply(n, w.f ? "11" : "27", "loss while a freeze is claimed");
          case STARTING:
            return Apply(n, "9", note);
          case LEADING:
            n.state = FREEZING;
            n.sub = false;
            return Apply(n, "8", note);
          case RESET_OWED:
            // 5.E2-7: row 22's loss rule (only the real path stores RESET_OWED): the reset is
            // no longer owed; P finishes its conversion step as from CONVERTING
            n.state = CONVERTING;
            return Apply(n, "22", "loss while the reset is owed");
        }
        return Apply(n, "unreachable", note);
      });
}

void COutputWorker::WordLossWalked()
{
  WordApply(
      [](const SWord& w)
      {
        if (w.state != WordState::FREEZING)
          return Step{};
        SWord n = w;
        n.state = WordState::NONE;
        n.sub = false;
        // rows 13 and 14: P stopped during the walk (its stop keeps FREEZING with F 0)
        if (!w.f)
          return Apply(n, w.sub ? "14" : "13", "P stopped meanwhile");
        if (!w.sub)
          return Apply(n, "13", "no player parked the claim");
        return Step{};
      });
}

void COutputWorker::WordCommitted(bool notConnected)
{
  const char* note = notConnected ? "commit, not-committed" : "commit";
  WordApply(
      [note](const SWord& w)
      {
        SWord n = w;
        n.e = (w.e + 1) & WORD_E_MASK;
        if (!w.f)
          return Apply(n, "27", note);
        if (WordHeldState(w.state))
          return Apply(n, w.spanOpen ? "19" : "15", note);
        return Apply(n, ROW_NOT_HELD, note);
      });
}

void COutputWorker::WordSpanClosed(const char* row)
{
  WordApply(
      [row](const SWord& w)
      {
        if (!w.spanOpen)
          return Step{};
        SWord n = w;
        n.spanOpen = false;
        // 5.E2-11 D2.2: a deferred Restore closes the span with no commit
        if (row)
          return Apply(n, row, "span closed, the Restore deferred");
        if (!w.f)
          return Apply(n, "27", "span closed");
        if (WordHeldState(w.state))
          return Apply(n, "20", "span closed before the player's return");
        return Apply(n, ROW_NOT_HELD, "span closed");
      });
}

uint32_t COutputWorker::WordOpen(uint32_t ownT, WordState mirror)
{
  uint32_t t = (m_wordT.fetch_add(1) + 1) & WORD_T_MASK;
  if (!t)
    t = (m_wordT.fetch_add(1) + 1) & WORD_T_MASK;
  uint32_t f = (m_wordF.fetch_add(1) + 1) & WORD_F_MASK;
  if (!f)
    f = (m_wordF.fetch_add(1) + 1) & WORD_F_MASK;
  const bool opened = WordApply(
      [=](const SWord& w)
      {
        SWord n = w;
        n.t = t;
        n.f = f;
        n.state = mirror;
        n.sub = false;
        if (w.f && ownT && w.t == ownT)
          return Apply(n, "28+29", "next file on this player");
        if (w.f)
          return Apply(n, "28+29", "the previous player not stopped yet");
        return Apply(n, "29", "open");
      });
  return opened ? t : 0;
}

uint32_t COutputWorker::WordReopen(uint32_t ownT, bool reopenInStart, const char* cls)
{
  if (!ownT)
    return 0;
  uint32_t t = (m_wordT.fetch_add(1) + 1) & WORD_T_MASK;
  if (!t)
    t = (m_wordT.fetch_add(1) + 1) & WORD_T_MASK;
  const char* row = reopenInStart ? "3" : "1";
  std::string note;
  const bool reopened = WordApply(
      [&](const SWord& w)
      {
        if (w.t != ownT || !w.f || w.spanOpen ||
            !(w.state == WordState::NONE || w.state == WordState::STARTING))
        {
          Step step = Skip(row, WordOwned("NONE or STARTING without a span", ownT));
          step.explained = "the reopen goes legacy";
          return step;
        }
        SWord n = w;
        n.t = t;
        n.state = WordState::NONE;
        n.sub = false;
        note = StringUtils::Format("reopen T={} -> T={} F={} ({})", ownT, t, w.f, cls);
        return Apply(n, row, note.c_str());
      });
  return reopened ? t : 0;
}

bool COutputWorker::WordFreezeBody(uint32_t ownT, bool newcomer, const SWordHead& head)
{
  return WordApply(
      [=](const SWord& w)
      {
        const char* row = newcomer ? "29" : "11+12";
        if (w.t != ownT ||
            !(w.state == WordState::NONE || (w.state == WordState::FREEZING && !w.sub)))
          return SkipOwn(w, ownT, row, WordOwned("NONE or FREEZING claimed", ownT));
        SWord n = w;
        n.state = WordState::FREEZING;
        n.sub = true;
        if (w.state == WordState::FREEZING)
          return Apply(n, "12", "the FREEZE body begins");
        return Apply(n, row,
                     newcomer ? "the newcomer freeze's body"
                              : "a request's walk, claimed and parked at once");
      },
      &head);
}

bool COutputWorker::WordFrozen(uint32_t ownT, bool newcomer, const SWordHead& head)
{
  return WordApply(
      [=](const SWord& w)
      {
        const char* row = newcomer ? "29" : "14";
        if (w.t != ownT || w.state != WordState::FREEZING || !w.sub)
          return SkipOwn(w, ownT, row, WordOwned("FREEZING parked", ownT));
        SWord n = w;
        n.state = WordState::LOST;
        n.sub = false;
        return Apply(n, row, "after the FREEZE body");
      },
      &head);
}

bool COutputWorker::WordConverting(uint32_t ownT, const SWordHead& head)
{
  return WordApply(
      [=](const SWord& w)
      {
        if (w.t != ownT || w.state != WordState::LOST)
          return SkipOwn(w, ownT, "18", WordOwned("LOST", ownT));
        SWord n = w;
        n.state = WordState::CONVERTING;
        return Apply(n, "18", "conversion begins");
      },
      &head);
}

bool COutputWorker::WordPaused(uint32_t ownT, const SWordHead& head)
{
  return WordApply(
      [=](const SWord& w)
      {
        if (w.t != ownT || w.state != WordState::CONVERTING)
          return SkipOwn(w, ownT, "18", WordOwned("CONVERTING", ownT));
        SWord n = w;
        n.state = WordState::PAUSED;
        return Apply(n, "18", "conversion done");
      },
      &head);
}

void COutputWorker::WordReturning(uint32_t ownT, WordState headFrom, const SWordHead& head)
{
  WordApply(
      [=](const SWord& w)
      {
        // the row comes from HEAD's state after the spin; the word may be one P hook behind it
        const char* row = "20";
        if (headFrom == WordState::CONVERTING)
          row = "21+22";
        else if (headFrom == WordState::LOST && !w.spanOpen)
          row = "16";
        if (w.t != ownT || !WordHeldState(w.state))
          return SkipOwn(w, ownT, row, WordOwned("LOST, CONVERTING or PAUSED", ownT));
        SWord n = w;
        n.state = WordState::RETURNING;
        n.spanOpen = false;
        if (headFrom == WordState::CONVERTING)
          return Apply(n, row, "RETURNING stored over CONVERTING after the 1 s wait");
        if (w.state != headFrom)
          return Apply(n, row, "display reset; the word one P hook behind HEAD");
        return Apply(n, row, "display reset");
      },
      &head);
}

void COutputWorker::WordReturned(uint32_t ownT, const SWordHead& head)
{
  WordApply(
      [=](const SWord& w)
      {
        if (w.t != ownT || w.state != WordState::RETURNING)
          return SkipOwn(w, ownT, "23", WordOwned("RETURNING", ownT));
        SWord n = w;
        n.state = WordState::NONE;
        return Apply(n, "23", "the reset's resume");
      },
      &head);
}

void COutputWorker::WordStop(uint32_t ownT)
{
  WordApply(
      [=](const SWord& w)
      {
        if (w.t != ownT || !w.f)
        {
          // a next player's open took the word first (row 28+29 logged there)
          CLog::Log(LOGINFO, "WORD stop T={}: the word is {} (row 28 taken by the next open)",
                    ownT, WordText(PackWord(w)));
          return Step{};
        }
        SWord n = w;
        n.f = 0;
        // a pending claim stays FREEZING (released after the walk, row 13 or 14)
        if (w.state != WordState::FREEZING)
          n.state = w.sub ? WordState::FREEZING : WordState::NONE;
        return Apply(n, "28", WordFrozenState(w.state) ? "stop while frozen" : "stop");
      });
}


bool COutputWorker::WordStarting(uint32_t ownT, bool decidedOnP, uint32_t* e)
{
  // 5.E2-8b (Plan vs code 10): the row names the decider
  const char* row = decidedOnP ? "DECIDE (P)" : "DECIDE (main)";
  uint32_t written = 0;
  const bool applied = WordApply(
      [=, &written](const SWord& w)
      {
        if (w.t != ownT || w.state != WordState::NONE || w.spanOpen)
          return Skip(row, WordOwned("NONE without a span", ownT));
        SWord n = w;
        n.state = WordState::STARTING;
        n.sub = false;
        written = n.e;
        return Apply(n, row, "output mode decided");
      });
  if (applied && e)
    *e = written;
  return applied;
}

void COutputWorker::WordStartDone(uint32_t ownT, const char* why)
{
  WordApply(
      [=](const SWord& w)
      {
        // not expected (row 9 keeps STARTING through a loss): logged unexplained
        if (w.t != ownT || w.state != WordState::STARTING)
          return Skip("START", WordOwned("STARTING", ownT));
        SWord n = w;
        n.state = WordState::NONE;
        return Apply(n, "START", why);
      });
}

bool COutputWorker::WordStart(uint32_t ownT, uint32_t e)
{
  e &= WORD_E_MASK;
  return WordApply(
      [=](const SWord& w)
      {
        if (w.t != ownT || w.state != WordState::STARTING || w.e != e || w.spanOpen)
        {
          Step step =
              Skip("START", StringUtils::Format("STARTING{{T={}}} e={} no span", ownT, e));
          step.explained = "START held";
          return step;
        }
        SWord n = w;
        n.state = WordState::NONE;
        return Apply(n, "START", "START");
      });
}

// 5.E2-7: the real word's own steps (docs/phase5_e2_7_impl.md D2, D3, D4)
bool COutputWorker::WordRefreeze(uint32_t ownT, WordState& from)
{
  using enum WordState;
  from = UnpackWord(LoadWord()).state;
  const bool parked = WordApply(
      [ownT](const SWord& w)
      {
        if (w.t != ownT)
          return Skip("12", WordOwned("FREEZING claimed, RETURNING or RESET_OWED", ownT));
        SWord n = w;
        n.state = FREEZING;
        n.sub = true;
        if (w.state == FREEZING && !w.sub)
          return Apply(n, "12", "re-freeze: the player still frozen, no body");
        if ((w.state == RETURNING && !w.spanOpen) || w.state == RESET_OWED)
          return Apply(n, "E6", "a walk while RESUME is owed: re-freeze, no body, no e change");
        return Skip("12", WordOwned("FREEZING claimed, RETURNING or RESET_OWED", ownT));
      });
  if (!parked)
    return false;
  return WordApply(
      [ownT](const SWord& w)
      {
        if (w.t != ownT || w.state != FREEZING || !w.sub)
          return Skip("14", WordOwned("FREEZING parked", ownT));
        SWord n = w;
        n.state = LOST;
        n.sub = false;
        return Apply(n, "14", "re-freeze done (the freeze still in force)");
      });
}

COutputWorker::WordState COutputWorker::WordReturnReal(uint32_t ownT,
                                                      WordState& from,
                                                      const SWordHead* head)
{
  using enum WordState;
  WordState to = NONE;
  from = NONE;
  WordApply(
      [ownT, &from, &to](const SWord& w)
      {
        from = w.state;
        to = NONE;
        if (w.t != ownT)
          return Skip("20", WordOwned("LOST, CONVERTING or PAUSED", ownT));
        SWord n = w;
        n.spanOpen = false;
        if (w.state == CONVERTING)
        {
          n.state = to = RESET_OWED;
          return Apply(n, "21", "a real freeze's reset while P converts");
        }
        if (w.state == LOST || w.state == PAUSED)
        {
          n.state = to = RETURNING;
          return Apply(n, w.spanOpen ? "20" : "16", "a real freeze's reset: RESUME owed to P");
        }
        return Skip("20", WordOwned("LOST, CONVERTING or PAUSED", ownT));
      },
      head);
  return to;
}

bool COutputWorker::WordResetOwedReturning(uint32_t ownT)
{
  return WordApply(
      [ownT](const SWord& w)
      {
        if (w.t != ownT || w.state != WordState::RESET_OWED)
          return Skip("22", WordOwned("RESET_OWED", ownT));
        SWord n = w;
        n.state = WordState::RETURNING;
        return Apply(n, "22", "conversion step done, RESUME follows");
      });
}

bool COutputWorker::WordResumeDone(uint32_t ownT, uint64_t read, std::string& lostTo)
{
  constexpr int TRIES = 4;
  for (int attempt = 1; attempt <= TRIES; ++attempt)
  {
    SWord n = UnpackWord(read);
    n.state = WordState::NONE;
    const uint64_t desired = PackWord(n);
    uint64_t found = read;
    if (m_word.compare_exchange_strong(found, desired, std::memory_order_acq_rel))
    {
      CLog::Log(LOGINFO, "WORD {} -> {} (row 23) RESUME's end{}", WordText(read), WordText(desired),
                attempt > 1 ? StringUtils::Format(" (try {})", attempt) : std::string());
      return true;
    }
    // under the guard only an unguarded commit can move the word: e alone
    SWord was = UnpackWord(read);
    SWord now = UnpackWord(found);
    was.e = now.e;
    if (PackWord(was) != found)
    {
      lostTo = WordText(found);
      return false;
    }
    CLog::Log(LOGINFO, "WORD race (row 23) retried: expected {} found {} (e only)", WordText(read),
              WordText(found));
    read = found;
  }
  lostTo = WordText(LoadWord());
  return false;
}

void COutputWorker::WordCommitAhead(uint32_t startingT)
{
  WordApply(
      [startingT](const SWord& w)
      {
        SWord n = w;
        n.e = (w.e + 1) & WORD_E_MASK;
        const char* note = "commit, before the link write";
        if (!w.f)
          return Apply(n, "27", note);
        if (startingT && w.state == WordState::STARTING && w.t == startingT)
          return Apply(n, "10", "a Restore inside the start, before the link write");
        if (WordHeldState(w.state))
          return Apply(n, w.spanOpen ? "19" : "15", note);
        return Apply(n, ROW_NOT_HELD, note);
      });
}

void COutputWorker::WordCommitResult(bool committed, bool notConnected)
{
  CLog::Log(LOGINFO, "WORD commit result: {} (e bumped before the link write) word {}",
            !committed ? "failed" : notConnected ? "not-committed" : "committed",
            WordText(LoadWord()));
}

// 5.E2-4: W's request lists as a shadow (design §8.10)
namespace
{
const char* LaneName(Lane lane)
{
  switch (lane)
  {
    case Lane::DECODER:
      return "decoder";
    case Lane::RESTORE:
      return "restore";
    case Lane::START:
      return "start";
    case Lane::MIDPLAY:
      return "midplay";
    case Lane::SETTINGS:
      return "settings";
    case Lane::COUNT:
      break;
  }
  return "?";
}

const char* StartPhaseName(COutputWorker::StartPhase phase)
{
  switch (phase)
  {
    case COutputWorker::StartPhase::NONE:
      return "NONE";
    case COutputWorker::StartPhase::STARTING:
      return "STARTING";
    case COutputWorker::StartPhase::LEADING:
      return "LEADING";
  }
  return "?";
}

int64_t MonoNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// a request job's origin from its name and the poster's scope; nullptr: not a request
const char* RequestOrigin(const char* name)
{
  const std::string_view job(name);
  if (job == "vs10")
    return "vs10";
  if (job == "hdr conversion" || job == "gui sink peak" || job == "vsvdb setting")
    return "setting";
  // 5.E2-8b: DECIDE's Start job (lane 3)
  if (job == "start job")
    return "start-decision";
  // 5.G-3 (docs/phase5_g0_design.md §4.0): P's mid-play decision
  if (job == "midplay job")
    return "p-midplay";
  if (job == "mode set")
  {
    // posted on main, where RM's scope is counted
    if (DriveOriginRm())
      return DriveFilmStart() ? "start-decision" : "main-decision";
    if (const char* origin = CurrentRequestOrigin())
      return origin;
    return "main (unscoped)";
  }
  return nullptr;
}

// 5.G-3 (§4.0): P's mid-play job is dropped, held and re-raised as main's decision is
bool MainDecisionClass(const char* origin)
{
  const std::string_view o(origin);
  return o == "main-decision" || o == "p-midplay";
}
} // namespace

void COutputWorker::TagRequestLocked(Lane lane, Job& job)
{
  if ((lane != Lane::MIDPLAY && lane != Lane::SETTINGS && lane != Lane::START) ||
      !aml_transaction_shadow_on())
    return;
  job.origin = RequestOrigin(job.name);
  if (!job.origin)
    return;
  job.reqF = UnpackWord(LoadWord()).f;
  // the start's own decision is DECIDE's Start job (lane 3) from E2-8: no request id, outside
  // the order check
  if (std::string_view(job.origin) == "start-decision")
    return;
  std::lock_guard listLock(m_listMutex);
  job.reqId = ++m_reqNext;
  // 5.E2-12a D4.3 (r2 M-4): posted after the stop's step while the word still reads the stopping
  // file (a late stop): a desktop request
  if (m_abortF && job.reqF == m_abortF && job.reqId > m_abortReqId)
    job.reqF = 0;
}

bool COutputWorker::DeferrableOrigin(const char* origin)
{
  if (!origin)
    return false;
  const std::string_view o(origin);
  return o == "user-pick" || MainDecisionClass(origin) || o == "vs10";
}

COutputWorker::Verdict COutputWorker::DeferVerdictLocked(const Job& job,
                                                         const SWord& word,
                                                         std::string& why) const
{
  using enum WordState;
  const bool windowExit = job.origin && std::string_view(job.origin) == "window-exit";
  if (!DeferrableOrigin(job.origin) && !windowExit)
    return Verdict::RUN;
  if (m_abortF && job.reqF == m_abortF && job.reqId <= m_abortReqId)
  {
    why = StringUtils::Format("ABORT floor F={}", m_abortF);
    return Verdict::DROP;
  }
  // 5.E2-12b-2 D4, D5: in a segment gap or while R4's mark is owed the file's requests wait for
  // the next video open (or the step); RM's decision is dropped (old facts) and re-raised there
  if ((m_gapF && job.reqF == m_gapF) || (m_markOwedF && job.reqF == m_markOwedF))
  {
    if (aml_disc_screen_hold())
    {
      if (MainDecisionClass(job.origin))
      {
        m_heldDroppedMain = true;
        why = m_gapF == job.reqF ? "gap" : "owed mark";
        return Verdict::DROP;
      }
      why = m_gapF == job.reqF ? "gap" : "owed mark";
      return Verdict::HOLD;
    }
  }
  // 5.E2-12b D0 (Q2), after the ABORT floor (code review M-2): a held no-video screen keeps its
  // mode; a pick falls through to 12a's rules (a dead link holds it)
  if (m_heldF && job.reqF == m_heldF && aml_disc_screen_hold())
  {
    const std::string_view o(job.origin);
    if (windowExit || MainDecisionClass(job.origin))
    {
      m_heldDroppedMain |= MainDecisionClass(job.origin);
      why = "held record";
      return Verdict::DROP;
    }
    if (o == "vs10")
    {
      why = "held record";
      return Verdict::HELD_LIST;
    }
    // ruling (always the title's native mode): a pick on a held screen is dropped; the next
    // title decides on its own
    if (o == "user-pick")
    {
      why = "no-video screen: the next title decides";
      return Verdict::DROP;
    }
  }
  // Back's own set is never deferred (E2-12a M-7)
  if (windowExit)
    return Verdict::RUN;
  if (m_deferF && job.reqF == m_deferF &&
      (std::string_view(job.origin) != "vs10" || m_deferPosted))
    return Verdict::DEFER;
  if (job.reqF && job.reqF != word.f)
  {
    why = word.f ? StringUtils::Format("ABORT: made for F={}, F={} open", job.reqF, word.f)
                 : StringUtils::Format("ABORT: F={} stopped", job.reqF);
    return Verdict::DROP;
  }
  // r3 M-B: the stopping file is no player for a desktop request
  if (!job.reqF && word.f && word.f != m_abortF)
  {
    why = StringUtils::Format("desktop set, F={} open", word.f);
    return Verdict::DROP;
  }
  const bool frozen = word.state == LOST || word.state == CONVERTING || word.state == PAUSED;
  if (word.state == RETURNING || word.state == RESET_OWED || (frozen && word.spanOpen) ||
      (word.state == NONE && !word.f && word.spanOpen))
    return Verdict::HOLD;
  return Verdict::RUN;
}

void COutputWorker::InsertByIdLocked(Lane lane, Job&& job)
{
  auto& queue = m_lanes[static_cast<size_t>(lane)];
  auto it = queue.begin();
  while (it != queue.end() && it->reqId && it->reqId < job.reqId)
    ++it;
  queue.insert(it, std::move(job));
}

void COutputWorker::RequeueAfterLocked()
{
  size_t n = 0;
  {
    std::lock_guard listLock(m_listMutex);
    if (m_after.empty())
      return;
    const SWord word = UnpackWord(LoadWord());
    if (word.state != WordState::NONE || word.spanOpen)
      return;
    // 5.E2-12b-2: the gap's and the owed mark's jobs wait for their own step (r1 M-2: no spin)
    std::vector<std::pair<Lane, Job>> kept;
    for (auto& [lane, job] : m_after)
    {
      if (job.reqF && (job.reqF == m_gapF || job.reqF == m_markOwedF))
      {
        kept.emplace_back(lane, std::move(job));
        continue;
      }
      job.replayed = true;
      InsertByIdLocked(lane, std::move(job));
      ++n;
    }
    m_after = std::move(kept);
    if (!n)
      return;
  }
  CLog::Log(LOGINFO, "DEFER after-list re-queued: {}", n);
}

void COutputWorker::HoldRecord(uint32_t f, const DISPLAYSTATE::ModeFacts& mode)
{
  {
    std::lock_guard listLock(m_listMutex);
    m_heldF = f;
    m_heldOutput = mode;
    // code review L-1: a main decision dropped in f's gap or under its mark keeps its re-raise
    if (m_gapF != f && m_markOwedF != f)
      m_heldDroppedMain = false;
  }
  CLog::Log(LOGINFO, "HELD F={} record held at {}", f, DISPLAYSTATE::FactsString(mode));
}

COutputWorker::SHeldClear COutputWorker::ClearHeld(uint32_t f, const char* why, bool drop)
{
  SHeldClear counts;
  std::vector<std::pair<VerdictFn, uint64_t>> drops;
  {
    std::unique_lock lock(m_mutex);
    std::lock_guard listLock(m_listMutex);
    if (!f || m_heldF != f)
      return counts;
    for (auto& [lane, job] : m_heldList)
    {
      if (drop)
      {
        ++counts.dropped;
        drops.emplace_back(std::move(job.onVerdict), job.reqId);
        continue;
      }
      // r2 M-C: a replayed VS10 press posts `vs10 ran` (its trigger)
      job.replayed = true;
      ++counts.replayed;
      InsertByIdLocked(lane, std::move(job));
    }
    m_heldList.clear();
    counts.mainDropped = m_heldDroppedMain;
    m_heldF = 0;
    m_heldOutput.reset();
    m_heldDroppedMain = false;
    m_cond.notify_all();
  }
  for (auto& [fn, id] : drops)
    if (fn)
      fn(DeferVerdict::DROPPED, id, f);
  CLog::Log(LOGINFO, "HELD F={} cleared ({}): {} replayed, {} dropped{}", f, why, counts.replayed,
            counts.dropped, counts.mainDropped ? ", a main decision dropped" : "");
  return counts;
}

std::optional<DISPLAYSTATE::ModeFacts> COutputWorker::HeldOutput(uint32_t f) const
{
  std::lock_guard listLock(m_listMutex);
  // code review M-1: an empty record is no target
  if (f && m_heldF == f && m_heldOutput && !m_heldOutput->strId.empty())
    return m_heldOutput;
  // 5.E2-12b-2 Q2b: the gap's / the owed mark's pinned target
  if (f && (m_gapF == f || m_markOwedF == f) && m_pinnedOutput && !m_pinnedOutput->strId.empty())
    return m_pinnedOutput;
  return std::nullopt;
}

int COutputWorker::RequeueAfterOfLocked(uint32_t f,
                                        bool drop,
                                        std::vector<std::pair<VerdictFn, uint64_t>>& drops)
{
  int n = 0;
  std::vector<std::pair<Lane, Job>> kept;
  for (auto& [lane, job] : m_after)
  {
    if (job.reqF != f)
    {
      kept.emplace_back(lane, std::move(job));
      continue;
    }
    ++n;
    if (drop)
    {
      drops.emplace_back(std::move(job.onVerdict), job.reqId);
      continue;
    }
    job.replayed = true;
    InsertByIdLocked(lane, std::move(job));
  }
  m_after = std::move(kept);
  return n;
}

bool COutputWorker::PinLocked(uint32_t f, const DISPLAYSTATE::ModeFacts& wire)
{
  if (!wire.strId.empty())
  {
    m_pinnedOutput = wire;
    return false;
  }
  // code review H-1: the link is out (no wire): Q2b's fallback, the mode W committed last for
  // this file; never the GUI's or a reset video record
  if (f && m_lastCommitF == f && m_lastCommitted && !m_lastCommitted->strId.empty())
  {
    m_pinnedOutput = m_lastCommitted;
    return true;
  }
  return false;
}

void COutputWorker::GapOpen(uint32_t f, const DISPLAYSTATE::ModeFacts& mode)
{
  std::string target;
  bool fromCommit = false;
  {
    std::lock_guard listLock(m_listMutex);
    m_gapF = f;
    fromCommit = PinLocked(f, mode);
    target = m_pinnedOutput ? DISPLAYSTATE::FactsString(*m_pinnedOutput) : "none";
  }
  CLog::Log(LOGINFO, "GAP F={} open (target {}{})", f, target,
            fromCommit ? ", W's last commit" : "");
}

COutputWorker::SHeldClear COutputWorker::GapClose(uint32_t f, const char* why, bool drop)
{
  SHeldClear counts;
  std::vector<std::pair<VerdictFn, uint64_t>> drops;
  {
    std::unique_lock lock(m_mutex);
    std::lock_guard listLock(m_listMutex);
    if (!f || m_gapF != f)
      return counts;
    m_gapF = 0;
    if (!m_markOwedF)
      m_pinnedOutput.reset();
    const int n = RequeueAfterOfLocked(f, drop, drops);
    (drop ? counts.dropped : counts.replayed) = n;
    counts.mainDropped = m_heldDroppedMain && !m_heldF;
    if (!m_heldF)
      m_heldDroppedMain = false;
    m_cond.notify_all();
  }
  for (auto& [fn, id] : drops)
    if (fn)
      fn(DeferVerdict::DROPPED, id, f);
  CLog::Log(LOGINFO, "GAP F={} closed ({}): {} re-queued, {} dropped{}", f, why, counts.replayed,
            counts.dropped, counts.mainDropped ? ", a main decision dropped" : "");
  return counts;
}

void COutputWorker::MarkOwed(uint32_t f, const DISPLAYSTATE::ModeFacts& mode)
{
  std::string target;
  bool fromCommit = false;
  {
    std::lock_guard listLock(m_listMutex);
    m_markOwedF = f;
    fromCommit = PinLocked(f, mode);
    target = m_pinnedOutput ? DISPLAYSTATE::FactsString(*m_pinnedOutput) : "none";
  }
  CLog::Log(LOGINFO, "OWED F={} mark set (target {}{})", f, target,
            fromCommit ? ", W's last commit" : "");
}

bool COutputWorker::MarkOwedFor(uint32_t f) const
{
  std::lock_guard listLock(m_listMutex);
  return f && m_markOwedF == f;
}

bool COutputWorker::GapFor(uint32_t f) const
{
  std::lock_guard listLock(m_listMutex);
  return f && m_gapF == f;
}

void COutputWorker::TakeOwed(uint32_t f)
{
  std::vector<std::pair<VerdictFn, uint64_t>> drops;
  int n = 0;
  {
    std::unique_lock lock(m_mutex);
    std::lock_guard listLock(m_listMutex);
    if (!f || m_markOwedF != f)
      return;
    m_markOwedF = 0;
    // code review H-2: P takes the point's step (GapOpen / HoldRecord) before this; a gap keeps
    // its jobs for its own close, anything else is re-queued (replayed) and meets the held
    // verdict, or the window's, at its dequeue
    if (m_gapF != f)
    {
      m_pinnedOutput.reset();
      n = RequeueAfterOfLocked(f, false, drops);
    }
    m_cond.notify_all();
  }
  CLog::Log(LOGINFO, "OWED F={} mark taken: {} re-queued", f, n);
}

void COutputWorker::RefreshTarget(uint32_t f, const DISPLAYSTATE::ModeFacts& mode)
{
  std::lock_guard listLock(m_listMutex);
  if (!f || mode.strId.empty())
    return;
  m_lastCommitF = f;
  m_lastCommitted = mode;
  // code review L-4: only the gap's / the mark's own file re-pins
  if (f == m_gapF || f == m_markOwedF)
    m_pinnedOutput = mode;
}

void COutputWorker::ForgetCommitted(uint32_t f)
{
  std::lock_guard listLock(m_listMutex);
  if (f && m_lastCommitF == f)
  {
    m_lastCommitF = 0;
    m_lastCommitted.reset();
  }
}

bool COutputWorker::HeldFor(uint32_t f) const
{
  std::lock_guard listLock(m_listMutex);
  return f && m_heldF == f;
}

uint32_t COutputWorker::BusyT() const
{
  std::lock_guard listLock(m_listMutex);
  return m_busy ? m_busyT : 0;
}

COutputWorker::SDeferKey COutputWorker::DeferOpen(uint32_t f, uint32_t t)
{
  SDeferKey previous;
  {
    std::lock_guard listLock(m_listMutex);
    previous = {m_deferF, m_deferT};
    // code review r2 N-2: another start's window is never overwritten (that start keeps it)
    if (m_deferF && m_deferF != f)
      return previous;
    if (m_deferF != f)
    {
      m_deferF = f;
      m_deferT = t;
      m_deferPosted = false;
      if (m_abortF != f)
        m_abortF = 0;
    }
  }
  if (previous.f != f)
    CLog::Log(LOGINFO, "DEFER window open F={} T={}", f, t);
  return previous;
}

void COutputWorker::DeferRestoreKey(const SDeferKey& key)
{
  std::lock_guard listLock(m_listMutex);
  m_deferF = key.f;
  m_deferT = key.t;
}

void COutputWorker::DeferReKey(uint32_t f, uint32_t t)
{
  uint32_t old = 0;
  size_t n = 0;
  {
    std::lock_guard listLock(m_listMutex);
    if (m_deferF != f || m_deferT == t)
      return;
    old = m_deferT;
    m_deferT = t;
    m_deferPosted = false;
    n = m_deferred.size();
  }
  CLog::Log(LOGINFO, "DEFER F={} re-keyed T={} -> T={}: {}", f, old, t, n);
}

void COutputWorker::DeferPosted(uint32_t f)
{
  std::lock_guard listLock(m_listMutex);
  if (m_deferF == f)
    m_deferPosted = true;
}

bool COutputWorker::DeferCarried(uint32_t f) const
{
  std::lock_guard listLock(m_listMutex);
  return f && m_deferF == f && !m_deferT;
}

void COutputWorker::DeferMarkFolded(uint64_t reqId)
{
  std::lock_guard listLock(m_listMutex);
  for (auto& entry : m_deferred)
    if (entry.second.reqId == reqId)
      entry.second.folded = true;
}

COutputWorker::SDeferCounts COutputWorker::DeferClose(uint32_t f, DeferOutcome outcome)
{
  SDeferCounts counts;
  struct SDrop
  {
    VerdictFn fn;
    uint64_t reqId;
    uint32_t reqF;
  };
  std::vector<SDrop> drops;
  std::vector<std::pair<uint64_t, uint32_t>> pickDrops;
  uint32_t T = 0;
  {
    std::unique_lock lock(m_mutex);
    std::lock_guard listLock(m_listMutex);
    if (!f || m_deferF != f)
      return counts;
    T = m_deferT;
    if (outcome == DeferOutcome::SEGMENT)
    {
      m_deferT = 0;
      counts.replayed = static_cast<int>(m_deferred.size());
    }
    else
    {
      const bool abort = outcome == DeferOutcome::STOP || outcome == DeferOutcome::NEXT_FILE;
      const bool noVideo = outcome == DeferOutcome::NO_VIDEO;
      // code review r2 N-2: only the closing file's requests
      std::vector<std::pair<Lane, Job>> kept;
      for (auto& [lane, job] : m_deferred)
      {
        if (job.reqF != f)
          kept.emplace_back(lane, std::move(job));
        // row 3b (ruling: always the title's native mode): nothing replays; a pick is dropped (the
        // next title decides), a VS10 press held, a main decision dropped (the clear re-raises RM)
        else if (noVideo && std::string_view(job.origin) == "user-pick")
        {
          ++counts.dropped;
          pickDrops.push_back({job.reqId, T});
          drops.push_back({std::move(job.onVerdict), job.reqId, job.reqF});
        }
        else if (noVideo && std::string_view(job.origin) == "vs10")
        {
          m_heldList.emplace_back(lane, std::move(job));
          ++counts.folded;
        }
        else if (abort || MainDecisionClass(job.origin))
        {
          counts.mainDropped |= MainDecisionClass(job.origin);
          if (noVideo && MainDecisionClass(job.origin))
            m_heldDroppedMain = true;
          ++counts.dropped;
          drops.push_back({std::move(job.onVerdict), job.reqId, job.reqF});
        }
        // a folded pick's effect is in the landed start's job; an exit replays it (a same-mode
        // set when the start had committed it)
        else if (job.folded && outcome == DeferOutcome::LANDED)
          ++counts.folded;
        else
        {
          ++counts.replayed;
          job.replayed = true;
          InsertByIdLocked(lane, std::move(job));
        }
      }
      m_deferred = std::move(kept);
      if (abort)
      {
        for (auto it = m_after.begin(); it != m_after.end();)
        {
          if (it->second.reqF == f)
          {
            ++counts.dropped;
            drops.push_back({std::move(it->second.onVerdict), it->second.reqId, it->second.reqF});
            it = m_after.erase(it);
          }
          else
            ++it;
        }
        m_abortF = f;
        m_abortReqId = m_reqNext;
      }
      m_deferF = 0;
      m_deferT = 0;
      m_deferPosted = false;
      counts.closed = true;
    }
    m_cond.notify_all();
  }
  for (const auto& [id, t] : pickDrops)
    CLog::Log(LOGINFO, "DEFER T={} id={} user-pick F={}: dropped (no-video screen: the next title "
                       "decides)",
              t, id, f);
  for (auto& drop : drops)
    if (drop.fn)
      drop.fn(DeferVerdict::DROPPED, drop.reqId, drop.reqF);
  return counts;
}

uint64_t COutputWorker::LowestRequestLocked(Lane* lane) const
{
  uint64_t lowest = 0;
  for (const Lane l : {Lane::MIDPLAY, Lane::SETTINGS})
    for (const Job& waiting : m_lanes[static_cast<size_t>(l)])
      if (waiting.reqId && (!lowest || waiting.reqId < lowest))
      {
        lowest = waiting.reqId;
        *lane = l;
      }
  return lowest;
}

COutputWorker::StartPhase COutputWorker::ShadowPhaseNow() const
{
  std::lock_guard phaseLock(m_phaseMutex);
  if (m_startPhase == StartPhase::LEADING && MonoNs() >= m_leadEndNs)
    return StartPhase::NONE;
  return m_startPhase;
}

void COutputWorker::ShadowStartPhase(
    const void* owner, StartPhase phase, int64_t leadEndNs, const char* why, int from)
{
  StartPhase previous;
  {
    std::lock_guard phaseLock(m_phaseMutex);
    previous = m_startPhase;
    if (from >= 0 && static_cast<int>(previous) != from)
      return;
    // only STARTING takes the window over; a player ends or leads only its own (E2-4 review L1)
    if (phase != StartPhase::STARTING && previous != StartPhase::NONE && m_phaseOwner != owner)
      return;
    if (previous == StartPhase::NONE && phase == StartPhase::NONE)
      return;
    if (previous == phase && phase != StartPhase::LEADING && m_phaseOwner == owner)
      return;
    m_startPhase = phase;
    m_leadEndNs = leadEndNs;
    m_phaseOwner = phase == StartPhase::NONE ? nullptr : owner;
  }
  if (phase == StartPhase::LEADING)
    CLog::Log(LOGINFO, "WINDOW shadow {} -> LEADING for {:.0f} ms ({})", StartPhaseName(previous),
              (leadEndNs - MonoNs()) / 1e6, why);
  else
    CLog::Log(LOGINFO, "WINDOW shadow {} -> {} ({})", StartPhaseName(previous),
              StartPhaseName(phase), why);
}

std::string COutputWorker::ShadowVerdict(const Job& job, const SWord& word, StartPhase phase) const
{
  using enum WordState;
  const std::string_view origin(job.origin);
  // RM's decision for a start the player holds: DECIDE's Start job (lane 3) from E2-8, not a
  // request
  if (origin == "start-decision")
    return "run (the start's own decision: the Start job from E2-8)";
  // a setting job's pending rule (§4.4): at once with no player, else at the next Start job's
  // step 5 or the first job boundary after the stop
  if (origin == "setting")
    return word.f ? "pending (setting: a player is open)" : "run (no player)";
  // the ABORT rule: a request of another file, or of a file since stopped, is dropped
  if (job.reqF && job.reqF != word.f)
    return word.f ? StringUtils::Format("dropped (ABORT: made for F={}, F={} open)", job.reqF,
                                        word.f)
                  : StringUtils::Format("dropped (ABORT: F={} stopped)", job.reqF);
  // a desktop set made with no player, dequeued while a file is open
  if (!job.reqF && word.f)
    return StringUtils::Format("dropped (desktop set, F={} open)", word.f);
  if (word.f && phase != StartPhase::NONE)
    return StringUtils::Format("deferred under T={} ({})", word.t, StartPhaseName(phase));
  const bool frozen = word.state == LOST || word.state == CONVERTING || word.state == PAUSED;
  if (word.state == RETURNING || word.state == RESET_OWED || (frozen && word.spanOpen) ||
      (word.state == NONE && !word.f && word.spanOpen))
    return "held (after-list: the span is open)";
  if (frozen)
    return "run (inside the MidPlay freeze, no span: row 26)";
  return "run";
}

void COutputWorker::ShadowSettleDone(uint64_t request)
{
  const uint64_t value = LoadWord();
  const SWord word = UnpackWord(value);
  const StartPhase phase = ShadowPhaseNow();
  size_t deferred, after;
  {
    std::lock_guard listLock(m_listMutex);
    deferred = m_deferred.size();
    after = m_after.size();
  }
  CLog::Log(LOGINFO, "SettleDone shadow request={} T={} e={} {} (lists: deferred {}, after {})",
            request, word.t, word.e, StartPhaseName(phase), deferred, after);
}

void COutputWorker::Start()
{
  std::unique_lock lock(m_mutex);
  if (m_running || m_stopping)
    return;
  if (SwitchedOff())
  {
    CLog::Log(LOGINFO, "OUTPUT: worker off (outputworker_off or not a validated SoC), jobs run on their callers");
    return;
  }
  m_stop = false;
  OutputDriveSkip("");
  m_stallSeen = 0;
  {
    XFILE::CFile file;
    std::vector<uint8_t> buf;
    if (aml_test_hook("outputworker_stall") &&
        file.LoadFile("special://profile/outputworker_stall", buf) > 0)
    {
      std::string line(buf.begin(), buf.end());
      line = line.substr(0, line.find('\n'));
      // "<job> <ms>" stalls every such job, "<job> <ms> <n>" only the n-th (P5-62)
      const auto digits = [](const std::string& s)
      { return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos; };
      auto space = line.rfind(' ');
      if (space != std::string::npos)
      {
        const auto prev = line.rfind(' ', space - 1);
        if (prev != std::string::npos && digits(line.substr(prev + 1, space - prev - 1)) &&
            digits(line.substr(space + 1)))
        {
          m_stallNth = std::atoi(line.c_str() + space + 1);
          line.resize(space);
          space = prev;
        }
        m_stallJob = line.substr(0, space);
        m_stallMs = std::atoi(line.c_str() + space + 1);
        if (m_stallNth > 0)
          CLog::Log(LOGWARNING, "OUTPUT: test stall of {} ms before \"{}\" job {} only", m_stallMs,
                    m_stallJob, m_stallNth);
        else
          CLog::Log(LOGWARNING, "OUTPUT: test stall of {} ms before every \"{}\" job", m_stallMs,
                    m_stallJob);
      }
    }
  }
  m_thread = std::thread(&COutputWorker::Process, this);
  m_workerId = m_thread.get_id();
  m_running = true;
  CLog::Log(LOGINFO, "OUTPUT: worker started");
}

void COutputWorker::Stop()
{
  {
    std::unique_lock lock(m_mutex);
    // a job cannot stop the thread it runs on
    if (!m_running || m_stopping || std::this_thread::get_id() == m_workerId)
      return;
    m_stop = true;
    m_stopping = true;
  }
  m_cond.notify_all();
  if (m_thread.joinable())
    m_thread.join();
  std::unique_lock lock(m_mutex);
  m_running = false;
  m_stopping = false;
  m_workerId = {};
}

bool COutputWorker::SwitchedOff()
{
  // no W on an unvalidated SoC: its jobs run on their callers, as in stock (unvalidated audit
  // step 2; outputworker_off is the same exit on a validated box)
  static const bool off = XFILE::CFile::Exists("special://profile/outputworker_off") ||
                          !aml_presentation_validated();
  return off;
}

bool COutputWorker::Active() const
{
  std::unique_lock lock(m_mutex);
  return m_running && !m_stop;
}

bool COutputWorker::OnWorker() const
{
  std::unique_lock lock(m_mutex);
  return m_running && std::this_thread::get_id() == m_workerId;
}

void COutputWorker::Run(Lane lane,
                        const char* name,
                        std::function<void()> fn,
                        uint64_t generation,
                        std::chrono::milliseconds errorAfter,
                        const char* rptimeout)
{
  // Lock rule (5.B2-5b review S4): a caller of this synchronous wait must hold none of RM's
  // m_statelock / m_presentlock, the player clock's lock or the player's message queue locks:
  // W's mode set job takes them (the lost walk: OnLostDisplay -> GetResumePts, the clock, the
  // players' queues). No cheap owner check exists for those CCriticalSections (their counts are
  // not per thread), so the rule is kept by the callers, listed in the plan's lock table.
  std::unique_lock lock(m_mutex);
  if (!m_running || m_stop || std::this_thread::get_id() == m_workerId)
  {
    lock.unlock();
    fn();
    return;
  }
  auto result = std::make_shared<Result>();
  const uint64_t id = m_nextId++;
  m_lanes[static_cast<size_t>(lane)].push_back(
      {name, std::move(fn), generation, id, result, 0, nullptr, 0, {}, false, false, true});
  TagRequestLocked(lane, m_lanes[static_cast<size_t>(lane)].back());
  m_cond.notify_all();

  const auto start = std::chrono::steady_clock::now();
  if (!m_doneCond.wait_for(lock, errorAfter, [&result] { return result->done; }))
  {
    if (rptimeout)
      CLog::Log(LOGERROR, "RPTIMEOUT {}: OUTPUT: {} job {} still waiting after {} ms", rptimeout,
                name, id, errorAfter.count());
    else
      CLog::Log(LOGERROR, "OUTPUT: {} job {} still waiting after {} ms", name, id,
                errorAfter.count());
    m_doneCond.wait(lock, [&result] { return result->done; });
    CLog::Log(LOGERROR, "OUTPUT: {} job {} done after {} ms", name, id,
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count());
  }
  if (result->error)
    std::rethrow_exception(result->error);
}

void COutputWorker::Post(Lane lane, const char* name, std::function<void()> fn, uint64_t generation)
{
  std::unique_lock lock(m_mutex);
  if (!m_running || m_stop)
  {
    lock.unlock();
    fn();
    return;
  }
  m_lanes[static_cast<size_t>(lane)].push_back(
      {name, std::move(fn), generation, m_nextId++, {}, 0, nullptr, 0, {}, false, false});
  TagRequestLocked(lane, m_lanes[static_cast<size_t>(lane)].back());
  m_cond.notify_all();
}

uint64_t COutputWorker::PostRequest(Lane lane,
                                    const char* name,
                                    std::function<void()> fn,
                                    VerdictFn onVerdict)
{
  std::unique_lock lock(m_mutex);
  if (!m_running || m_stop)
  {
    lock.unlock();
    fn();
    return 0;
  }
  m_lanes[static_cast<size_t>(lane)].push_back(
      {name, std::move(fn), 0, m_nextId++, {}, 0, nullptr, 0, std::move(onVerdict), false, false});
  TagRequestLocked(lane, m_lanes[static_cast<size_t>(lane)].back());
  const uint64_t reqId = m_lanes[static_cast<size_t>(lane)].back().reqId;
  m_cond.notify_all();
  return reqId;
}

bool COutputWorker::RunRequest(Lane lane,
                               const char* name,
                               std::function<void()> fn,
                               VerdictFn onVerdict)
{
  std::unique_lock lock(m_mutex);
  if (!m_running || m_stop || std::this_thread::get_id() == m_workerId)
  {
    lock.unlock();
    fn();
    return true;
  }
  auto result = std::make_shared<Result>();
  m_lanes[static_cast<size_t>(lane)].push_back(
      {name, std::move(fn), 0, m_nextId++, result, 0, nullptr, 0, std::move(onVerdict), false, false});
  TagRequestLocked(lane, m_lanes[static_cast<size_t>(lane)].back());
  m_cond.notify_all();
  m_doneCond.wait(lock, [&result] { return result->done; });
  if (result->error)
    std::rethrow_exception(result->error);
  return !result->notRun;
}

bool COutputWorker::PostIfRunning(Lane lane,
                                  const char* name,
                                  std::function<void()> fn,
                                  uint64_t generation)
{
  std::unique_lock lock(m_mutex);
  if (!m_running || m_stop)
    return false;
  m_lanes[static_cast<size_t>(lane)].push_back(
      {name, std::move(fn), generation, m_nextId++, {}, 0, nullptr, 0, {}, false, false});
  TagRequestLocked(lane, m_lanes[static_cast<size_t>(lane)].back());
  m_cond.notify_all();
  return true;
}

bool COutputWorker::PostAfter(Lane lane,
                              const char* name,
                              std::chrono::milliseconds after,
                              std::function<void()> fn)
{
  std::unique_lock lock(m_mutex);
  if (!m_running || m_stop)
    return false;
  m_timed.push_back({std::chrono::steady_clock::now() + after, lane,
                     {name, std::move(fn), 0, m_nextId++, {}, 0, nullptr, 0, {}, false, false}});
  TagRequestLocked(lane, m_timed.back().job);
  m_cond.notify_all();
  return true;
}

std::optional<std::chrono::steady_clock::time_point> COutputWorker::ReleaseDueLocked()
{
  std::optional<std::chrono::steady_clock::time_point> earliest;
  const auto now = std::chrono::steady_clock::now();
  for (auto it = m_timed.begin(); it != m_timed.end();)
  {
    if (it->due <= now)
    {
      m_lanes[static_cast<size_t>(it->lane)].push_back(std::move(it->job));
      it = m_timed.erase(it);
      continue;
    }
    if (!earliest || it->due < *earliest)
      earliest = it->due;
    ++it;
  }
  return earliest;
}

std::chrono::milliseconds COutputWorker::JobRunningFor() const
{
  const int64_t since = m_jobSinceNs.load();
  if (!since)
    return std::chrono::milliseconds(0);
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch() - std::chrono::nanoseconds(since));
}

void COutputWorker::Process()
{
  pthread_setname_np(pthread_self(), "OutputWorker");
  SetThreadRole("W");
  std::unique_lock lock(m_mutex);
  while (true)
  {
    auto next = [this]() -> std::deque<Job>* {
      for (auto& lane : m_lanes)
        if (!lane.empty())
        {
          // 5.E2-12a D0.7: requests in id order across MIDPLAY and SETTINGS (a replay first)
          auto& settings = m_lanes[static_cast<size_t>(Lane::SETTINGS)];
          if (&lane == &m_lanes[static_cast<size_t>(Lane::MIDPLAY)] && !settings.empty() &&
              lane.front().reqId && settings.front().reqId &&
              settings.front().reqId < lane.front().reqId && aml_transaction_fold())
            return &settings;
          return &lane;
        }
      return nullptr;
    };
    if (aml_transaction_fold())
      RequeueAfterLocked();
    // timed jobs join their lane when due; a stop drops the ones not yet due
    const auto timedDue = ReleaseDueLocked();
    if (!m_stop && !next())
    {
      bool afterWaiting;
      {
        std::lock_guard listLock(m_listMutex);
        // code review M-1: the gap's / the owed mark's jobs wait for their step's notify, not a
        // 50 ms poll
        afterWaiting = std::any_of(m_after.begin(), m_after.end(),
                                   [this](const auto& entry)
                                   {
                                     const uint32_t f = entry.second.reqF;
                                     return !f || (f != m_gapF && f != m_markOwedF);
                                   });
      }
      // 5.E2-12a D6: the after-list re-checks the word (its NONE wakes no one)
      if (afterWaiting && (!timedDue || *timedDue > std::chrono::steady_clock::now() + std::chrono::milliseconds(50)))
        m_cond.wait_for(lock, std::chrono::milliseconds(50));
      else if (timedDue)
        m_cond.wait_until(lock, *timedDue);
      else
        m_cond.wait(lock);
      continue;
    }
    // a stop drains what is queued first: a waiting caller is never left without its job
    std::deque<Job>* lane = next();
    if (!lane)
    {
      if (!m_timed.empty())
      {
        std::vector<std::string> names;
        for (const TimedJob& timed : m_timed)
          names.emplace_back(timed.job.name);
        CLog::Log(LOGINFO, "OUTPUT: {} timed job(s) dropped at the stop ({})", m_timed.size(),
                  StringUtils::Join(names, ", "));
      }
      m_timed.clear();
      break;
    }
    Job job = std::move(lane->front());
    lane->pop_front();
    ++m_jobsStarted;
    // 5.E2-4 (shadow): the lowest request id still waiting, read with the dequeue
    const bool shadow = aml_transaction_shadow_on();
    Lane lowestLane = Lane::MIDPLAY;
    const uint64_t lowest = shadow && job.reqId ? LowestRequestLocked(&lowestLane) : 0;
    const Lane jobLane = static_cast<Lane>(lane - m_lanes.data());
    // 5.E2-12a D0.2: a deferrable request W does not run now
    // code review H-1: Back's `window-exit` set reaches the verdict too (a held screen drops it)
    if (shadow && job.origin && !job.mustRun &&
        (DeferrableOrigin(job.origin) || std::string_view(job.origin) == "window-exit") &&
        aml_transaction_fold())
    {
      const uint64_t value = LoadWord();
      std::string why;
      Verdict verdict;
      VerdictFn onVerdict;
      const uint64_t reqId = job.reqId;
      const uint32_t reqF = job.reqF;
      const char* origin = job.origin;
      std::shared_ptr<Result> result = job.result;
      uint32_t deferT = 0;
      {
        std::lock_guard listLock(m_listMutex);
        verdict = DeferVerdictLocked(job, UnpackWord(value), why);
        deferT = m_deferT;
        if (verdict == Verdict::DEFER)
          m_deferred.emplace_back(jobLane, std::move(job));
        else if (verdict == Verdict::HOLD)
          m_after.emplace_back(jobLane, std::move(job));
        else if (verdict == Verdict::HELD_LIST)
          m_heldList.emplace_back(jobLane, std::move(job));

        else if (verdict == Verdict::DROP)
          onVerdict = std::move(job.onVerdict);
      }
      if (verdict != Verdict::RUN)
      {
        if (verdict == Verdict::DEFER)
        {
          std::lock_guard listLock(m_listMutex);
          onVerdict = m_deferred.back().second.onVerdict;
        }
        else if (verdict == Verdict::HOLD)
        {
          std::lock_guard listLock(m_listMutex);
          onVerdict = m_after.back().second.onVerdict;
        }
        else if (verdict == Verdict::HELD_LIST)
        {
          std::lock_guard listLock(m_listMutex);
          onVerdict = m_heldList.back().second.onVerdict;
        }

        if (result)
        {
          result->notRun = true;
          result->done = true;
          m_doneCond.notify_all();
        }
        lock.unlock();
        const DeferVerdict kind =
            verdict == Verdict::DEFER ? DeferVerdict::DEFERRED
            : verdict == Verdict::HOLD || verdict == Verdict::HELD_LIST ? DeferVerdict::HELD
                : DeferVerdict::DROPPED;
        CLog::Log(LOGINFO, "DEFER T={} id={} {} F={}: {}{}", deferT, reqId, origin, reqF,
                  kind == DeferVerdict::DEFERRED   ? "deferred"
                  : verdict == Verdict::HELD_LIST ? "held"
                  : kind == DeferVerdict::HELD     ? "held (after-list)"
                                                   : "dropped",
                  why.empty() ? "" : " (" + why + ")");
        if (onVerdict)
          onVerdict(kind, reqId, reqF);
        lock.lock();
        continue;
      }
      // the job runs: the word read for the verdict stands for the shadow line below
    }
    lock.unlock();
    uint32_t eBefore = 0;
    if (shadow)
    {
      const uint64_t value = LoadWord();
      const SWord word = UnpackWord(value);
      eBefore = word.e;
      {
        // W's busy mark, under the list lock (design §8.10)
        std::lock_guard listLock(m_listMutex);
        m_busy = true;
        m_busyT = word.t;
      }
      if (job.origin)
      {
        if (job.reqId && lowest && lowest < job.reqId)
          CLog::Log(LOGWARNING, "ORDER shadow: W took request {} ({}, {}) while request {} ({}) waits",
                    job.reqId, LaneName(jobLane), job.origin, lowest, LaneName(lowestLane));
        const StartPhase phase = ShadowPhaseNow();
        CLog::Log(LOGINFO, "DEFER shadow {} id={} F={} T={} {} word {} -> {}", job.origin,
                  job.reqId, job.reqF, word.t, StartPhaseName(phase), WordText(value),
                  ShadowVerdict(job, word, phase));
      }
    }
    m_jobSinceNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
    if (m_stallMs > 0 && m_stallJob == job.name &&
        (m_stallNth <= 0 || ++m_stallSeen == m_stallNth))
    {
      if (m_stallNth > 0)
        CLog::Log(LOGWARNING, "OUTPUT: test stall of \"{}\" job {} for {} ms", m_stallJob,
                  m_stallNth, m_stallMs);
      std::this_thread::sleep_for(std::chrono::milliseconds(m_stallMs));
    }
    std::exception_ptr error;
    try
    {
      job.fn();
    }
    catch (...)
    {
      error = std::current_exception();
      if (!job.result)
        CLog::Log(LOGERROR, "OUTPUT: posted {} job {} threw", job.name, job.id);
    }
    m_jobSinceNs = 0;
    // 5.E2-12a D0.4 (r2 M-2): a replayed or re-queued VS10 press has run: P raises its trigger
    if (job.replayed && job.origin && std::string_view(job.origin) == "vs10")
    {
      DISPLAYSTATE::STxInboxEntry entry;
      entry.kind = DISPLAYSTATE::STxInboxEntry::Kind::VS10_RAN;
      entry.reqId = job.reqId;
      entry.f = job.reqF;
      DISPLAYSTATE::PostTxInbox(std::move(entry));
    }
    if (shadow)
    {
      // JobEnded{T, e}: a request that made no e+1 while the start window is open, in one step
      // with the busy mark's clear
      const SWord word = UnpackWord(LoadWord());
      const StartPhase phase = ShadowPhaseNow();
      {
        std::lock_guard listLock(m_listMutex);
        m_busy = false;
        m_busyT = 0;
      }
      // logged after the lock: a poster's Post never waits on a log write (E2-4 review M2)
      if (job.origin && word.e == eBefore && phase != StartPhase::NONE)
        CLog::Log(LOGINFO, "JobEnded shadow T={} e={} request {} ({}) {}: no commit", word.t,
                  word.e, job.reqId, job.origin, StartPhaseName(phase));
    }
    lock.lock();
    if (job.result)
    {
      job.result->error = error;
      job.result->done = true;
      m_doneCond.notify_all();
    }
  }
}

std::optional<std::string> ReadTestSwitch(const char* name)
{
  if (!aml_test_hook(name))
    return std::nullopt;
  const std::string path = std::string("special://profile/") + name;
  XFILE::CFile file;
  std::vector<uint8_t> buf;
  file.LoadFile(path, buf);
  std::string line(buf.begin(), buf.end());
  return line.substr(0, line.find('\n'));
}

namespace
{
std::atomic_bool s_demuxBlockArmed{false};
} // namespace

void TestStopAt(const char* step)
{
  static const auto stop = []
  {
    std::pair<std::string, int> result{"", 0};
    if (const auto line = ReadTestSwitch("outputdrive_stopat"))
    {
      const auto space = line->find(' ');
      result = {line->substr(0, space),
                space == std::string::npos ? 0 : std::atoi(line->c_str() + space + 1)};
      CLog::Log(LOGWARNING, "OUTPUTDRIVE: test stop at step \"{}\", then {} ms there",
                result.first, result.second);
    }
    return result;
  }();
  if (stop.first.empty() || stop.first != step)
    return;
  CLog::Log(LOGWARNING, "OUTPUTDRIVE: test stop posted at step {}", step);
  if (auto messenger = CServiceBroker::GetAppMessenger())
    messenger->PostMsg(TMSG_MEDIA_STOP);
  if (stop.second > 0)
    std::this_thread::sleep_for(std::chrono::milliseconds(stop.second));
}

void TestMainStallOnce(const char* where)
{
  static const auto stall = []
  {
    std::pair<std::string, int> result{"", 0};
    if (const auto line = ReadTestSwitch("displaystate_mainstall"))
    {
      const auto space = line->rfind(' ');
      if (space != std::string::npos)
      {
        result = {line->substr(0, space), std::atoi(line->c_str() + space + 1)};
        CLog::Log(LOGWARNING, "TIMING: test stall of {} ms on main at \"{}\" (once)",
                  result.second, result.first);
      }
    }
    return result;
  }();
  static std::atomic_bool fired{false};
  if (stall.second <= 0 || stall.first != where || fired.exchange(true))
    return;
  CLog::Log(LOGWARNING, "TXTEST mainstall {} {} ms", where, stall.second);
  std::this_thread::sleep_for(std::chrono::milliseconds(stall.second));
}

bool TestFailUnboundActive()
{
  static const bool on = ReadTestSwitch("outputdrive_failunbound").has_value();
  return on;
}

bool TestFailUnbound()
{
  // "<n> [<count>]": mode sets n .. n + count - 1 fail (never 1: the boot window's set)
  static const std::pair<int, int> span = []
  {
    const auto line = ReadTestSwitch("outputdrive_failunbound");
    if (!line)
      return std::make_pair(0, 0);
    int n = 0;
    int count = 1;
    std::sscanf(line->c_str(), "%d %d", &n, &count);
    n = std::max(2, n);
    count = std::max(1, count);
    CLog::Log(LOGWARNING, "OUTPUTDRIVE: test mode sets {}..{} fail as on an unbound connector", n,
              n + count - 1);
    return std::make_pair(n, count);
  }();
  static std::atomic_int seen{0};
  if (span.first <= 0)
    return false;
  const int k = ++seen;
  if (k < span.first || k >= span.first + span.second)
    return false;
  CLog::Log(LOGWARNING, "OUTPUTDRIVE: test mode set {} failed as on an unbound connector", k);
  return true;
}

bool TestRejectMode(const char* name)
{
  static const auto reject = []
  {
    std::pair<std::string, int> result{"", 0};
    if (const auto line = ReadTestSwitch("outputdrive_reject"))
    {
      const auto space = line->find(' ');
      result = {line->substr(0, space),
                space == std::string::npos ? 1 : std::max(1, std::atoi(line->c_str() + space + 1))};
      CLog::Log(LOGWARNING, "OUTPUTDRIVE: test reject of {} commits of a mode containing \"{}\"",
                result.second, result.first);
    }
    return result;
  }();
  // the boot set, before W runs
  static std::atomic_bool boot{ReadTestSwitch("outputdrive_rejectboot").has_value()};
  if (!COutputWorker::Get().Active() && boot.exchange(false))
  {
    CLog::Log(LOGWARNING, "OUTPUTDRIVE: test reject of the boot set, mode {}", name);
    return true;
  }
  static std::atomic_int remaining{reject.second};
  if (reject.first.empty() || std::string(name).find(reject.first) == std::string::npos ||
      !COutputWorker::Get().Active())
    return false;
  if (remaining.fetch_sub(1) <= 0)
    return false;
  CLog::Log(LOGWARNING, "OUTPUTDRIVE: test reject of mode {}", name);
  return true;
}

bool TestCommitFail()
{
  static std::atomic_int remaining{[]
  {
    const auto line = ReadTestSwitch("outputdrive_commitfail");
    if (!line)
      return 0;
    const int n = std::max(1, std::atoi(line->c_str()));
    CLog::Log(LOGWARNING, "OUTPUTDRIVE: test failure after the commit of mode set {}", n);
    return n;
  }()};
  if (remaining.load() <= 0 || --remaining != 0)
    return false;
  CLog::Log(LOGWARNING, "OUTPUTDRIVE: test failure after the commit");
  return true;
}

namespace
{
int DemuxBlockMs()
{
  static const int ms = []
  {
    const auto line = ReadTestSwitch("outputdrive_demuxblock");
    const int value = line ? std::atoi(line->c_str()) : 0;
    if (value > 0)
      CLog::Log(LOGWARNING, "OUTPUTDRIVE: test demux block of {} ms after each lost walk", value);
    return value;
  }();
  return ms;
}
} // namespace

void ArmDemuxBlock()
{
  if (DemuxBlockMs() > 0)
    s_demuxBlockArmed = true;
}

void DisarmDemuxBlock()
{
  s_demuxBlockArmed = false;
}

void TestDemuxBlock()
{
  if (!s_demuxBlockArmed.load(std::memory_order_relaxed) || !s_demuxBlockArmed.exchange(false))
    return;
  CLog::Log(LOGWARNING, "OUTPUTDRIVE: test demux block {} ms", DemuxBlockMs());
  std::this_thread::sleep_for(std::chrono::milliseconds(DemuxBlockMs()));
}

namespace
{
std::pair<int, int> CStall()
{
  static const std::pair<int, int> stall = []
  {
    const auto line = ReadTestSwitch("outputdrive_cstall");
    const int value = line ? std::atoi(line->c_str()) : 0;
    const auto space = line ? line->find(' ') : std::string::npos;
    const int nth = space == std::string::npos ? 0 : std::max(0, std::atoi(line->c_str() + space));
    if (value > 0 && nth > 0)
      CLog::Log(LOGWARNING, "OUTPUTDRIVE: test park ack withheld {} ms at mode set {}", value, nth);
    else if (value > 0)
      CLog::Log(LOGWARNING, "OUTPUTDRIVE: test park ack withheld {} ms at every mode set", value);
    return std::pair<int, int>{value, nth};
  }();
  return stall;
}
} // namespace

int TestCStallMs()
{
  return CStall().first;
}

int TestCStallNth()
{
  return CStall().second;
}

bool TestOrderToday()
{
  static const bool today = []
  {
    auto line = ReadTestSwitch("outputdrive_order");
    if (!line)
      return false;
    StringUtils::Trim(*line);
    const bool result = *line == "today";
    if (result)
      CLog::Log(LOGWARNING, "OUTPUTDRIVE: test order today: the lost walk after the planes off");
    else
      CLog::Log(LOGWARNING, "OUTPUTDRIVE: test order \"{}\" not known, ignored", *line);
    return result;
  }();
  return today;
}

std::vector<std::string> ReadSkipList(const char* name, const char* tag)
{
  std::vector<std::string> list;
  if (const auto line = ReadTestSwitch(name))
  {
    size_t begin = 0;
    while (begin <= line->size())
    {
      const size_t end = std::min(line->find(',', begin), line->size());
      std::string entry = line->substr(begin, end - begin);
      StringUtils::Trim(entry);
      if (!entry.empty())
        list.push_back(entry);
      begin = end + 1;
    }
    CLog::Log(LOGWARNING, "{} skip {}", tag, *line);
  }
  return list;
}

bool OutputDriveSkip(const std::string& substep)
{
  static const std::vector<std::string> skipped = ReadSkipList("outputdrive_skip", "OUTPUTDRIVE");
  return !substep.empty() && std::find(skipped.begin(), skipped.end(), substep) != skipped.end();
}

namespace
{
std::atomic_bool s_coordinatorStarted{false};
std::atomic_bool s_coordinatorNoted{false};
} // namespace

void NoteCoordinatorStarted(bool started)
{
  s_coordinatorStarted = started;
  s_coordinatorNoted = true;
}

bool OutputDriveOn()
{
  static const bool on = []
  {
    aml_displaystate_init();
    const bool displayState = aml_displaystate_on();
    // a caller before GLES init latches off for good
    if (!s_coordinatorNoted)
      CLog::Log(LOGERROR, "OUTPUTDRIVE: switch read before the coordinator was noted");
    const bool coordinator = s_coordinatorStarted.load();
    const bool result = displayState && aml_presentation_validated() && coordinator &&
                        !XFILE::CFile::Exists("special://profile/outputdrive_off");
    CLog::Log(LOGINFO, "OUTPUTDRIVE {} (display state {}, coordinator {})", result ? "on" : "off",
              displayState ? "on" : "off", coordinator ? "started" : "not started");
    return result;
  }();
  return on;
}

namespace
{
std::atomic_bool s_modeSetsOnW{false};
// main only
DriveReply s_lastReply{DriveReply::NONE};
uint64_t s_replySeq{0};
bool s_lastReplyUnbound{false};
int s_originRm{0};
int s_originStartHeld{0};
int s_driveResolution{-1};
} // namespace

void NoteModeSetsOnW(bool on)
{
  s_modeSetsOnW = on;
}

bool ModeSetsOnW()
{
  return s_modeSetsOnW.load(std::memory_order_relaxed);
}

bool SettleOnW()
{
  if (!ModeSetsOnW())
    return false;
  static const bool on = []
  {
    const bool result = !OutputDriveSkip("B2-6");
    if (result)
      CLog::Log(LOGINFO, "OUTPUTDRIVE B2-6: SETTLE on W's clock, the reset ledger on W");
    return result;
  }();
  return on;
}

bool SettleGatesOnW()
{
  // HotplugOnW is latched at W's start, vconfigure at its own latch: not cached here
  if (!SettleOnW() || !HotplugOnW() || !aml_vconfigure_on() || aml_vconfigure_skip("V2-10"))
    return false;
  static std::once_flag logged;
  std::call_once(logged,
                 []
                 {
                   CLog::Log(LOGINFO, "VCONFIGURE V2-10: SETTLE on W's own facts, armed at "
                                      "every delay");
                 });
  return true;
}

bool LostFirstOn()
{
  return ModeSetsOnW() && !OutputDriveSkip("B2-5c") && !TestOrderToday();
}

bool PlaneOffOnC()
{
  if (!ModeSetsOnW())
    return false;
  static const bool on = []
  {
    const bool result = !OutputDriveSkip("B2-7");
    if (result)
      CLog::Log(LOGINFO, "OUTPUTDRIVE B2-7: C runs the plane-off commits; no hold outside W's "
                         "park");
    return result;
  }();
  return on;
}

const char* DriveReplyName(DriveReply reply)
{
  switch (reply)
  {
    case DriveReply::DONE:
      return "done";
    case DriveReply::DONE_NO_CHANGE:
      return "done(noChange)";
    case DriveReply::NOT_COMMITTED:
      return "not-committed";
    case DriveReply::FAILED:
      return "failed";
    case DriveReply::FAILED_PARK:
      return "failed(park)";
    case DriveReply::GAVE_UP:
      return "gave-up";
    case DriveReply::HELD:
      return "held";
    case DriveReply::DEFERRED:
      return "deferred";
    case DriveReply::DROPPED:
      return "dropped";
    default:
      return "none";
  }
}

void NoteDriveReply(DriveReply reply, bool failedUnbound)
{
  s_lastReply = reply;
  s_lastReplyUnbound = failedUnbound && reply == DriveReply::FAILED;
  ++s_replySeq;
}

bool LastDriveReplyUnbound()
{
  return s_lastReplyUnbound;
}

uint64_t NextDriveId()
{
  // one id space for every poster (O2): main only until B3-7b, so today's request numbers
  static std::atomic<uint64_t> s_driveIds{0};
  return ++s_driveIds;
}

namespace
{
std::atomic<uint64_t> s_commitSeq{0};
} // namespace

uint64_t NextCommitSeq()
{
  return ++s_commitSeq;
}

uint64_t CommitSeq()
{
  return s_commitSeq.load();
}

DriveReply LastDriveReply(uint64_t& seq)
{
  seq = s_replySeq;
  return s_lastReply;
}

CDriveOriginRm::CDriveOriginRm(bool startHeld) : m_startHeld(startHeld)
{
  ++s_originRm;
  if (m_startHeld)
    ++s_originStartHeld;
}

CDriveOriginRm::~CDriveOriginRm()
{
  --s_originRm;
  if (m_startHeld)
    --s_originStartHeld;
}

bool DriveOriginRm()
{
  return s_originRm > 0;
}

namespace
{
thread_local const char* t_requestOrigin = nullptr;
// start-recovery: a Start adopt's recovery set (E2-8b code review B-L2), never a hotplug's
constexpr const char* REQUEST_ORIGINS[] = {"user-pick", "window-rule", "window-exit", "test",
                                           "recovery",  "start-recovery", "off-main (unscoped)"};
} // namespace

CRequestOrigin::CRequestOrigin(const char* origin) : m_previous(t_requestOrigin)
{
  t_requestOrigin = origin;
}

CRequestOrigin::~CRequestOrigin()
{
  t_requestOrigin = m_previous;
}

const char* CurrentRequestOrigin()
{
  return t_requestOrigin;
}

const char* InternRequestOrigin(const std::string& origin)
{
  for (const char* known : REQUEST_ORIGINS)
    if (origin == known)
      return known;
  return "tmsg";
}

bool WillDeferSet(bool posted)
{
  if (!aml_transaction_fold() || (posted && !aml_transaction_amend()))
    return false;
  const char* origin = DriveOriginRm() ? (DriveFilmStart() ? "start-decision" : "main-decision")
                                       : CurrentRequestOrigin();
  return origin && (std::string_view(origin) == "user-pick" ||
                    std::string_view(origin) == "main-decision");
}

bool DriveFilmStart()
{
  return s_originStartHeld > 0;
}

void NoteDriveResolution(int res)
{
  s_driveResolution = res;
}

int DriveResolution()
{
  return s_driveResolution;
}

namespace
{
std::atomic_bool s_hotplugWorker{false};
std::atomic_bool s_hpdNoRestore{false};
} // namespace

void LatchHotplugWorker()
{
  static std::atomic_bool latched{false};
  if (latched.exchange(true))
    return;
  const char* reason = "";
  bool on = false;
  if (COutputWorker::SwitchedOff())
    reason = "outputworker_off";
  else if (!ModeSetsOnW())
    reason = "it needs outputdrive and W's mode sets";
  else if (XFILE::CFile::Exists("special://profile/hotplugworker_off"))
    reason = "hotplugworker_off";
  else
    on = true;
  // primed here so a bisect file is logged at W's start, as OutputDriveSkip's
  HotplugWorkerSkip("");
  const bool restorePresent = aml_hpd_restore_present();
  const std::optional<bool> restore = aml_hpd_restore();
  const bool cb = aml_hpd_cb_present() && !(on && TestHotplugNoHpdCb());
  bool noRestore = false;
  if (on)
  {
    if (XFILE::CFile::Exists("special://profile/hpdnorestore_off"))
      reason = "hpdnorestore_off";
    else if (TestHotplugNoHpdCb())
      // the stand-in for a kernel without 5.KH's parameters: today's restore, no N
      reason = "hpdnorestore: nohpdcb (no parameter)";
    else if (!restorePresent)
      reason = "hpdnorestore: no parameter";
    else if (!restore)
      reason = "hpdnorestore: parameter unreadable";
    else
    {
      reason = "hpdnorestore";
      noRestore = true;
    }
  }
  // W already runs: hotplugworker is stored before hpdnorestore (release, acquire loads), so
  // a reader that sees hpdnorestore also sees hotplugworker
  s_hotplugWorker.store(on, std::memory_order_release);
  s_hpdNoRestore.store(noRestore, std::memory_order_release);
  CLog::Log(LOGINFO, "HOTPLUGWORKER {} ({}) hpdRestore {} hpdCb {}", on ? "on" : "off", reason,
            restore ? (*restore ? "Y" : "N") : (restorePresent ? "unreadable" : "absent"),
            cb ? "present" : "absent");
}

bool HotplugWorkerOn()
{
  return s_hotplugWorker.load(std::memory_order_acquire);
}

bool HpdNoRestoreOn()
{
  return s_hpdNoRestore.load(std::memory_order_acquire);
}

bool HotplugWorkerSkip(const std::string& substep)
{
  static const std::vector<std::string> skipped =
      ReadSkipList("hotplugworker_skip", "HOTPLUGWORKER");
  return !substep.empty() && std::find(skipped.begin(), skipped.end(), substep) != skipped.end();
}

bool DetectShadowOn()
{
  if (!HotplugWorkerOn())
    return false;
  static const bool on = []
  {
    const bool result = !HotplugWorkerSkip("B3-6");
    if (result)
      CLog::Log(LOGINFO, "HOTPLUGWORKER B3-6: W shadows the hotplug detection (log only)");
    return result;
  }();
  return on;
}

bool OrderingOn()
{
  if (!HotplugWorkerOn())
    return false;
  static const bool on = []
  {
    const bool result = !HotplugWorkerSkip("B3-7a");
    if (result)
      CLog::Log(LOGINFO, "HOTPLUGWORKER B3-7a: resets re-check the lost generation under the "
                         "resource lock; the FD thread posts only to a running W");
    return result;
  }();
  return on;
}

bool HotplugOnW()
{
  if (!OrderingOn())
    return false;
  static const bool on = []
  {
    const bool result = !HotplugWorkerSkip("B3-7b");
    if (result)
      CLog::Log(LOGINFO, "HOTPLUGWORKER B3-7b: W runs the hotplug (Lost, re-init, caps, Restore); "
                         "main applies its replies");
    return result;
  }();
  return on;
}

bool RestoreRow2On()
{
  if (!HotplugOnW())
    return false;
  static const bool on = []
  {
    const bool result = !HotplugWorkerSkip("B3-8");
    if (result)
      CLog::Log(LOGINFO, "HOTPLUGWORKER B3-8: W's Restore takes row 2's target (the video's "
                         "mode, else the GUI resolution, desktop as desktopMode, else PREFERRED)");
    return result;
  }();
  return on;
}

bool DarkRoutingOn()
{
  if (!HotplugOnW())
    return false;
  static const bool on = []
  {
    const bool result = !HotplugWorkerSkip("B3-9a");
    if (result)
      CLog::Log(LOGINFO, "HOTPLUGWORKER B3-9a: W's Restore routes an unrouted connector (the "
                         "dark branch, no hotplug flags)");
    return result;
  }();
  return on;
}

namespace
{
std::atomic_bool s_refusalConfirm{false};
} // namespace

bool RefusalConfirmOn()
{
  if (!LinkRequestOn())
    return false;
  static const bool on = []
  {
    const bool result = !HotplugWorkerSkip("B3-10a");
    if (result)
      CLog::Log(LOGINFO, "HOTPLUGWORKER B3-10a: C latches a graphics refusal only when its "
                         "retries after GUI-only commits are refused three times");
    s_refusalConfirm.store(result, std::memory_order_release);
    return result;
  }();
  return on;
}

bool RefusalConfirmLive()
{
  return s_refusalConfirm.load(std::memory_order_acquire);
}

bool DesktopSlotOn()
{
  if (!RefusalConfirmOn())
    return false;
  static const bool on = []
  {
    const bool result = !HotplugWorkerSkip("B3-9c");
    if (result)
      CLog::Log(LOGINFO, "HOTPLUGWORKER B3-9c: a placeholder RES_DESKTOP takes desktopMode at a "
                         "reconnect with no live mode");
    return result;
  }();
  return on;
}

namespace
{
std::mutex s_hpdWriteMutex;
bool s_hpdNWritten{false};
bool s_hpdExit{false};
bool s_hpdRevertLogged{false};

const char* HpdRestoreText(std::optional<bool> value)
{
  return value ? (*value ? "Y" : "N") : "unreadable";
}
} // namespace

bool HpdNoRestoreWriteOn()
{
  if (!DesktopSlotOn() || !HpdNoRestoreOn())
    return false;
  static const bool on = []
  {
    const bool result = !HotplugWorkerSkip("B3-10b") && !HotplugWorkerSkip("B3-10c");
    if (result)
      CLog::Log(LOGINFO, "HOTPLUGWORKER B3-10c: W writes hpd_restore N at its start (a plug-in "
                         "stays dark for W's Restore), Y at exit");
    return result;
  }();
  return on;
}

bool VideoRecordOnActOn()
{
  if (!HpdNoRestoreWriteOn())
    return false;
  static const bool on = []
  {
    const bool result = !HotplugWorkerSkip("B3-10d");
    if (result)
      CLog::Log(LOGINFO, "HOTPLUGWORKER B3-10d: W records the video's mode only in a job that "
                         "acts on its edge");
    return result;
  }();
  return on;
}

void WriteHpdNoRestore()
{
  std::unique_lock lock(s_hpdWriteMutex);
  if (s_hpdExit)
    return;
  aml_set_hpd_restore(false);
  const std::optional<bool> after = aml_hpd_restore();
  if (after && !*after)
  {
    s_hpdNWritten = true;
    CLog::Log(LOGINFO, "hpdRestore N (W's start)");
  }
  else
    CLog::Log(LOGERROR, "hpdRestore not N after W's write (reads {})", HpdRestoreText(after));
}

void CheckHpdNoRestore()
{
  std::unique_lock lock(s_hpdWriteMutex);
  if (!s_hpdNWritten || s_hpdExit || s_hpdRevertLogged)
    return;
  const std::optional<bool> value = aml_hpd_restore();
  if (value && !*value)
    return;
  s_hpdRevertLogged = true;
  CLog::Log(LOGERROR, "hpdRestore reverted under W (reads {})", HpdRestoreText(value));
}

void ExitHpdNoRestore()
{
  std::unique_lock lock(s_hpdWriteMutex);
  s_hpdExit = true;
  if (!s_hpdNWritten)
    return;
  aml_set_hpd_restore(true);
  const std::optional<bool> after = aml_hpd_restore();
  if (after && *after)
    CLog::Log(LOGINFO, "hpdRestore Y (exit)");
  else
    CLog::Log(LOGERROR, "hpdRestore not Y after the exit's write (reads {})",
              HpdRestoreText(after));
}

bool LinkRequestOn()
{
  if (!DarkRoutingOn())
    return false;
  static const bool on = []
  {
    const bool result = !HotplugWorkerSkip("B3-9b");
    if (result)
      CLog::Log(LOGINFO, "HOTPLUGWORKER B3-9b: W's Restore makes one re-train (no UPDATE after "
                         "its mode commit)");
    return result;
  }();
  return on;
}

namespace
{
std::atomic_bool s_hotplugJobsOnW{false};
} // namespace

void NoteHotplugJobsOnW()
{
  s_hotplugJobsOnW = true;
}

bool HotplugJobsOnW()
{
  return s_hotplugJobsOnW.load();
}

namespace
{
// the first number of a hotplugworker_* file; fallback without the file
int HotplugTestValue(const char* name, int fallback)
{
  const auto line = ReadTestSwitch(name);
  return line ? std::atoi(line->c_str()) : fallback;
}
} // namespace

int TestHotplugHoldMs()
{
  static const int ms = []
  {
    const int value = std::max(0, HotplugTestValue("hotplugworker_hold", 0));
    if (value > 0)
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test hold of {} ms before each {} job's HPD read",
                value, HotplugOnW() ? "hotplug" : "shadow");
    return value;
  }();
  return ms;
}

int TestGraphicsRefuseAt()
{
  static const int n = []
  {
    const int value = std::max(0, HotplugTestValue("hotplugworker_gfxrefuse", 0));
    if (value > 0)
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test graphics refusal from graphics submit {}", value);
    return value;
  }();
  return n;
}

int TestGraphicsOffFailAt()
{
  static const int n = []
  {
    const int value = std::max(0, HotplugTestValue("hotplugworker_offfail", 0));
    if (value > 0)
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test failed graphics plane off at off {}", value);
    return value;
  }();
  return n;
}

bool TestHotplugHoldHpd()
{
  static const bool on = []
  {
    const bool result = aml_test_hook("hotplugworker_holdhpd");
    if (result)
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test hold at a plug-out until hpd_state reads 1");
    return result;
  }();
  return on;
}

int TestHotplugRetryMs()
{
  static const int ms = []
  {
    const int value = std::max(0, HotplugTestValue("hotplugworker_retry", 0));
    if (value > 0)
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test retry timer's first period {} ms", value);
    return value;
  }();
  return ms;
}

namespace
{
std::atomic_int& CapsFailRemaining()
{
  static std::atomic_int remaining{[]
  {
    const auto line = ReadTestSwitch("hotplugworker_capsfail");
    if (!line)
      return 0;
    const int n = std::max(1, std::atoi(line->c_str()));
    CLog::Log(LOGWARNING, "HOTPLUGWORKER: test one-mode caps at reconnect {}", n);
    return n;
  }()};
  return remaining;
}
} // namespace

void PrimeTestHotplugCapsFail()
{
  CapsFailRemaining();
}

bool TestHotplugCapsFail()
{
  std::atomic_int& remaining = CapsFailRemaining();
  if (remaining.load() <= 0 || --remaining != 0)
    return false;
  CLog::Log(LOGWARNING, "HOTPLUGWORKER: test one-mode caps");
  return true;
}

std::pair<int, int> TestHotplugReinit()
{
  static const std::pair<int, int> reinit = []
  {
    std::pair<int, int> result{0, 0};
    if (const auto line = ReadTestSwitch("hotplugworker_reinit"))
    {
      const auto space = line->find(' ');
      const int period = std::atoi(line->c_str());
      const int seconds = space == std::string::npos ? 0 : std::atoi(line->c_str() + space + 1);
      if (period > 0 && seconds > 0)
      {
        result = {period, seconds};
        CLog::Log(LOGWARNING, "HOTPLUGWORKER: test re-init on W every {} ms for {} s", period,
                  seconds);
      }
      else
        CLog::Log(LOGWARNING, "HOTPLUGWORKER: test re-init \"{}\" not understood, ignored", *line);
    }
    return result;
  }();
  return reinit;
}

bool TestHotplugNoHpdCb()
{
  static const bool on = []
  {
    const bool result = aml_test_hook("hotplugworker_nohpdcb");
    if (result)
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test hpd_cb_state/hpd_cb_seq taken as absent");
    return result;
  }();
  return on;
}

int TestHotplugSettleGapMs()
{
  static const int ms = []
  {
    int value = std::max(0, HotplugTestValue("hotplugworker_settlegap", 0));
    // every lane, and main's synchronous Runs, wait out the gap: a long one would turn a set
    // posted meanwhile into the 5 s ERROR or the 15 s give-up, a different test
    if (value > 1000)
    {
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test gap {} ms clamped to 1000 ms", value);
      value = 1000;
    }
    if (value > 0)
      CLog::Log(LOGWARNING,
                "HOTPLUGWORKER: test gap of {} ms between SETTLE's reset test and its lock",
                value);
    return value;
  }();
  return ms;
}

int TestHandlerStallMs()
{
  static const int ms = []
  {
    const int value = std::max(0, HotplugTestValue("vconfigure_handlerstall", 0));
    if (value > 0)
      CLog::Log(LOGWARNING, "VCONFIGURE test: main sleeps {} ms before each set's handler", value);
    return value;
  }();
  return ms;
}

int TestHotplugRaceGapMs()
{
  static const int ms = []
  {
    const int value = std::max(0, HotplugTestValue("hotplugworker_racegap", 0));
    if (value > 0)
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test gap of {} ms before W reads the receipts",
                value);
    return value;
  }();
  return ms;
}

namespace
{
struct SApplyThrow
{
  int n = 0;
  int times = 0;
  const char* at = "after table";
};

const SApplyThrow& ApplyThrow()
{
  static const SApplyThrow config = []
  {
    SApplyThrow result;
    if (const auto line = ReadTestSwitch("hotplugworker_applythrow"))
    {
      const std::vector<std::string> words = StringUtils::Split(*line, ' ');
      result.n = std::max(1, std::atoi(line->c_str()));
      result.times = words.size() > 1 ? std::max(1, std::atoi(words[1].c_str())) : 1;
      if (words.size() > 2 && words[2] == "table")
        result.at = "table";
      else if (words.size() > 2 && words[2] == "adopt")
        result.at = "adopt";
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test throw in reply apply {} ({} times, {})", result.n,
                result.times, result.at);
    }
    return result;
  }();
  return config;
}
} // namespace

const char* TestHotplugApplyThrowAt()
{
  return ApplyThrow().at;
}

bool TestHotplugApplyThrow()
{
  const std::pair<int, int> range{ApplyThrow().n, ApplyThrow().times};
  // main only
  static int applies = 0;
  if (range.first <= 0)
    return false;
  ++applies;
  if (applies < range.first || applies >= range.first + range.second)
    return false;
  CLog::Log(LOGWARNING, "HOTPLUGWORKER: test throw in reply apply {}", applies);
  return true;
}

int TestHotplugReceiptLateMs()
{
  static const int ms = []
  {
    const int value = HotplugTestValue("hotplugworker_receiptlate", -1);
    if (value >= 0)
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test plug-in receipt taken {} ms after its job", value);
    return value;
  }();
  return ms;
}

int TestHotplugSetAfterMs()
{
  static const int ms = []
  {
    const int value = HotplugTestValue("hotplugworker_setafter", -1);
    if (value >= 0)
      CLog::Log(LOGWARNING, "HOTPLUGWORKER: test settings resolution change {} ms after a "
                            "plug-in's receipt",
                value);
    return value;
  }();
  return ms;
}

} // namespace OUTPUT
