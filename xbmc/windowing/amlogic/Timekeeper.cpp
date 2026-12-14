/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "Timekeeper.h"

#include "ThreadRole.h"
#include "filesystem/File.h"
#include "utils/PresentationTimeline.h"
#include "utils/log.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <numeric>
#include <string>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

using namespace PRESENTATION;
using namespace std::chrono_literals;

namespace
{
constexpr int TIME_PRIORITY = 45; // below the kernel's IRQ threads (50)
constexpr int64_t EVENT_LOST_NS = 100000000;
constexpr int REPORT_SECONDS = 10;
constexpr size_t MAX_SAMPLES = 3600;

int64_t MonotonicNs()
{
  struct timespec ts = {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

struct SequenceEvent
{
  bool got = false;
  uint64_t seq = 0;
  uint64_t ns = 0;
};
thread_local SequenceEvent t_sequence;

void OnSequence(int fd, uint64_t sequence, uint64_t ns, uint64_t userData)
{
  t_sequence.got = true;
  t_sequence.seq = sequence;
  t_sequence.ns = ns;
}

struct Fit
{
  size_t n = 0;
  double slope = 0;
  double rms = 0;
  double max = 0;
};

// least squares y = a + b x over centred values
Fit FitLine(const std::deque<std::pair<double, double>>& points)
{
  Fit fit;
  fit.n = points.size();
  if (fit.n < 3)
    return fit;
  double mx = 0, my = 0;
  for (const auto& [x, y] : points)
  {
    mx += x;
    my += y;
  }
  mx /= fit.n;
  my /= fit.n;
  double sxx = 0, sxy = 0;
  for (const auto& [x, y] : points)
  {
    sxx += (x - mx) * (x - mx);
    sxy += (x - mx) * (y - my);
  }
  if (sxx <= 0)
    return fit;
  fit.slope = sxy / sxx;
  double sum = 0;
  for (const auto& [x, y] : points)
  {
    const double r = y - (my + fit.slope * (x - mx));
    sum += r * r;
    fit.max = std::max(fit.max, std::fabs(r));
  }
  fit.rms = std::sqrt(sum / fit.n);
  return fit;
}

void Keep(std::deque<std::pair<double, double>>& points, double x, double y)
{
  points.emplace_back(x, y);
  if (points.size() > MAX_SAMPLES)
    points.pop_front();
}
} // namespace

CTimekeeper::CTimekeeper(int masterFd, uint32_t crtcId) : m_masterFd(masterFd), m_crtcId(crtcId)
{
}

CTimekeeper::~CTimekeeper()
{
  Stop();
}

bool CTimekeeper::Start(bool shadow)
{
  if (m_masterFd < 0 || !m_crtcId)
    return false;
  m_vblankSkip = !XFILE::CFile::Exists("special://profile/vblankskip_off");
  if (!m_vblankSkip)
    CLog::Log(LOGINFO, "TIMEKEEPER: vblankskip_off: a repeated vblank counts as a tick (pre-5.A2)");
  // its own fd: its vblank events never mix with anyone else's
  char* path = drmGetDeviceNameFromFd2(m_masterFd);
  if (path)
  {
    m_fd = open(path, O_RDWR | O_CLOEXEC);
    free(path);
  }
  m_wakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  m_tickFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (m_fd < 0 || m_wakeFd < 0 || m_tickFd < 0)
  {
    CLog::Log(LOGWARNING, "CTimekeeper - no fds (drm:{} wake:{} tick:{})", m_fd, m_wakeFd,
              m_tickFd);
    Stop();
    return false;
  }
  FindFracProperty();
  if (!m_fracPropId)
    CLog::Log(LOGWARNING, "CTimekeeper - no FRAC_RATE_POLICY on the connector: 1000/1001 rates "
                          "will read as integer rates");
  // the time thread never asks the kernel: the mode setter posts each new timing
  uint64_t num, den;
  if (ReadMode(num, den))
  {
    m_num = num;
    m_den = den;
  }
  int64_t notice[MN_COUNT];
  if (ModeBoard().Read(notice))
    m_modeSerial = notice[MN_SERIAL];
  m_shadow = shadow;
  ShadowActive() = shadow;
  m_thread = std::thread(&CTimekeeper::Run, this);
  sched_param param = {};
  param.sched_priority = TIME_PRIORITY;
  m_rtResult = pthread_setschedparam(m_thread.native_handle(), SCHED_FIFO, &param);
  if (m_rtResult != 0)
    CLog::Log(LOGWARNING, "CTimekeeper - SCHED_FIFO {} refused: {}", TIME_PRIORITY,
              strerror(m_rtResult));
  if (shadow)
  {
    m_reporter = std::thread(&CTimekeeper::Report, this);
    m_follower.Start();
  }
  CLog::Log(LOGINFO, "CTimekeeper - started on crtc {}{}", m_crtcId, shadow ? ", with shadow" : "");
  return true;
}

void CTimekeeper::Stop()
{
  ShadowActive() = false;
  TimelineClockActive() = false;
  m_stop = true;
  if (m_wakeFd >= 0)
  {
    const uint64_t one = 1;
    if (write(m_wakeFd, &one, sizeof(one)) < 0)
    {
    }
  }
  m_reportCond.notify_all();
  if (m_thread.joinable())
    m_thread.join();
  // wake tick readers: no tick follows
  TimelineTicks().fetch_add(1, std::memory_order_release);
  TimelineTicks().notify_all();
  if (m_reporter.joinable())
    m_reporter.join();
  if (m_shadow)
    m_follower.Stop();
  if (m_fd >= 0)
    close(m_fd);
  if (m_wakeFd >= 0)
    close(m_wakeFd);
  if (m_tickFd >= 0)
    close(m_tickFd);
  m_fd = m_wakeFd = m_tickFd = -1;
}

void CTimekeeper::FindFracProperty()
{
  // the connector driving our CRTC, and its FRAC_RATE_POLICY property
  drmModeResPtr res = drmModeGetResources(m_fd);
  if (!res)
    return;
  for (int i = 0; i < res->count_connectors && !m_fracPropId; i++)
  {
    drmModeConnectorPtr connector = drmModeGetConnector(m_fd, res->connectors[i]);
    if (!connector)
      continue;
    drmModeEncoderPtr encoder =
        connector->encoder_id ? drmModeGetEncoder(m_fd, connector->encoder_id) : nullptr;
    if (encoder && encoder->crtc_id == m_crtcId)
    {
      drmModeObjectPropertiesPtr props =
          drmModeObjectGetProperties(m_fd, connector->connector_id, DRM_MODE_OBJECT_CONNECTOR);
      for (uint32_t p = 0; props && p < props->count_props; p++)
      {
        drmModePropertyPtr prop = drmModeGetProperty(m_fd, props->props[p]);
        if (prop && std::string(prop->name) == "FRAC_RATE_POLICY")
        {
          m_connectorId = connector->connector_id;
          m_fracPropId = prop->prop_id;
        }
        drmModeFreeProperty(prop);
      }
      drmModeFreeObjectProperties(props);
    }
    drmModeFreeEncoder(encoder);
    drmModeFreeConnector(connector);
  }
  drmModeFreeResources(res);
}

int CTimekeeper::FracPolicy()
{
  if (!m_fracPropId)
    return 0;
  int value = 0;
  drmModeObjectPropertiesPtr props =
      drmModeObjectGetProperties(m_fd, m_connectorId, DRM_MODE_OBJECT_CONNECTOR);
  for (uint32_t p = 0; props && p < props->count_props; p++)
    if (props->props[p] == m_fracPropId)
      value = static_cast<int>(props->prop_values[p]);
  drmModeFreeObjectProperties(props);
  return value;
}

bool CTimekeeper::ReadMode(uint64_t& num, uint64_t& den)
{
  const int64_t start = MonotonicNs();
  const bool ok = ReadModeNow(num, den);
  const int64_t us = (MonotonicNs() - start) / 1000;
  m_modeReads.fetch_add(1, std::memory_order_relaxed);
  int64_t max = m_modeReadMaxUs.load(std::memory_order_relaxed);
  while (us > max && !m_modeReadMaxUs.compare_exchange_weak(max, us))
  {
  }
  return ok;
}

bool CTimekeeper::ReadModeNow(uint64_t& num, uint64_t& den)
{
  drmModeCrtcPtr crtc = drmModeGetCrtc(m_fd, m_crtcId);
  if (!crtc)
    return false;
  const bool ok = crtc->mode_valid && crtc->mode.clock && crtc->mode.htotal && crtc->mode.vtotal;
  if (ok)
    ModePeriod(crtc->mode.htotal, crtc->mode.vtotal, crtc->mode.clock, crtc->mode.vrefresh,
               FracPolicy() == 1, num, den);
  drmModeFreeCrtc(crtc);
  return ok;
}

void CTimekeeper::Run()
{
  pthread_setname_np(pthread_self(), "Timekeeper");
  OUTPUT::SetThreadRole("timekeeper");

  drmEventContext context = {};
  context.version = 4;
  context.sequence_handler = OnSequence;

  while (!m_stop)
  {
    int64_t now = MonotonicNs();
    if (m_pending && now - m_queuedNs > EVENT_LOST_NS)
      m_pending = false;
    if (!m_pending)
    {
      uint64_t target = 0;
      if (drmCrtcQueueSequence(m_fd, m_crtcId, DRM_CRTC_SEQUENCE_RELATIVE, 1, &target, 0) == 0)
      {
        m_pending = true;
        m_queuedNs = now;
        m_failedQueues = 0;
      }
      else
      {
        // the CRTC is mid-commit (EINVAL at a mode set): a mode change may follow
        m_queueErrors.fetch_add(1, std::memory_order_relaxed);
        m_failedQueues++;
        if (!m_suspect && m_lastRealNs)
        {
          m_suspect = true;
          m_lastOnGridNs = m_lastRealNs;
          m_onGridRun = 0;
          // the rate window never spans a span whose tick count is not trusted
          m_rateRefNs = 0;
        }
      }
    }

    const int periodMs = static_cast<int>(std::ceil(NominalNs() / 1e6));
    struct pollfd fds[2] = {{m_fd, POLLIN, 0}, {m_wakeFd, POLLIN, 0}};
    // retry a failed queue quickly through a commit, slowly while the CRTC is off
    const int timeout =
        m_pending ? std::max(5, periodMs * 3 / 2) : (m_failedQueues > 50 ? periodMs : 2);
    const int ready = poll(fds, 2, timeout);
    if (m_stop)
      break;
    now = MonotonicNs();

    if (ready > 0 && (fds[0].revents & POLLIN))
    {
      t_sequence.got = false;
      drmHandleEvent(m_fd, &context);
      if (t_sequence.got)
      {
        m_pending = false;
        OnVblank(t_sequence.seq, static_cast<int64_t>(t_sequence.ns), now);
        continue;
      }
    }
    OnTimeout(now);
  }
}

void CTimekeeper::OnVblank(uint64_t kernelSeq, int64_t ns, int64_t now)
{
  if (m_lastRealNs)
  {
    const int64_t dt = ns - m_lastRealNs;
    // P5-7: half a period, of the shortest period any mode has (120 Hz): right after a mode set
    // the period known here may still be the old one, and a faster mode's real vblanks then come
    // under half of it (60 Hz after 24 Hz); the repeated timestamp comes 0 us after the last.
    constexpr double SHORTEST_PERIOD_NS = 1e9 / 120.0;
    const bool duplicate = m_vblankSkip && dt < 0.5 * std::min(NominalNs(), SHORTEST_PERIOD_NS);
    double nominal = NominalNs();
    int64_t steps = std::llround(dt / nominal);
    const bool onGrid = steps >= 1 && std::fabs(dt - steps * nominal) <= 0.02 * nominal;
    // A mode set blanks the output, so its first vblank comes after a gap. A new
    // mode whose period is a whole multiple of the old one (48 -> 24, 60 -> 30), or a
    // 1000/1001 sibling whose first vblank happens to land on the old grid, stays
    // on-grid: the gap is what shows the change then.
    const bool gap = dt > 1.5 * nominal;
    if ((!onGrid || gap) && !m_suspect)
    {
      // the vblank before this one was the last on the old grid
      m_suspect = true;
      m_lastOnGridNs = m_lastRealNs;
      m_onGridRun = 0;
      m_rateRefNs = 0;
    }
    if (m_suspect)
    {
      // take the timing the mode setter posted, once the vblanks have left the
      // old grid; or clear once the old grid holds for three vblanks again
      int64_t notice[MN_COUNT];
      const bool posted = (!onGrid || gap) && ModeBoard().Read(notice) &&
                          notice[MN_SERIAL] != m_modeSerial;
      const uint64_t num = posted ? static_cast<uint64_t>(notice[MN_PERIOD_NUM]) : 0;
      const uint64_t den = posted ? static_cast<uint64_t>(notice[MN_PERIOD_DEN]) : 0;
      if (posted)
        m_modeSerial = notice[MN_SERIAL];
      if (posted && num && den && num * m_den != den * m_num)
      {
        m_modeOldNum = m_num;
        m_modeOldDen = m_den;
        m_num = num;
        m_den = den;
        m_epoch++;
        m_epochStartNs = m_lastOnGridNs;
        m_epochStartTick = m_tickAtLastReal;
        m_valid = false;
        m_validRun = 0;
        m_rateRefNs = 0;
        m_suspect = false;
        nominal = NominalNs();
        steps = std::llround(dt / nominal);
      }
      else if (posted && num && den && m_vblankSkip)
        m_reanchorPending = true;
      else if (onGrid && !gap && ++m_onGridRun >= 3)
        m_suspect = false;
    }
    if (duplicate)
    {
      // not a vblank of the panel: the epoch switched above as before, the timeline counts none
      m_dupKseq.store(kernelSeq, std::memory_order_relaxed);
      m_dupNs.store(ns, std::memory_order_relaxed);
      m_dupSkipped.fetch_add(1, std::memory_order_release);
      return;
    }
    if (steps < 1)
      steps = 1;
    if (m_reanchorPending)
    {
      // the first vblank of a mode at the same period: its phase step against the old grid
      m_reanchorPending = false;
      m_rateRefNs = 0;
      m_reanchorStepNs.store(dt - std::llround(steps * nominal), std::memory_order_relaxed);
      m_reanchors.fetch_add(1, std::memory_order_release);
    }
    if (steps > 1)
      m_skips.fetch_add(steps - 1, std::memory_order_relaxed);
    // timer ticks may have covered this period already; never step back
    const uint64_t target = m_tickAtLastReal + steps;
    if (target >= m_tick)
      m_tick = target;
    else
    {
      m_heldBack.fetch_add(1, std::memory_order_relaxed);
      // timer ticks ran ahead of the panel: the window's count is inflated
      m_rateRefNs = 0;
    }

    if (!m_valid)
    {
      m_validRun = std::fabs(dt - nominal) < 0.005 * nominal ? m_validRun + 1 : 0;
      if (m_validRun >= 3)
      {
        m_valid = true;
        m_validTicks = static_cast<int64_t>(m_tick - m_epochStartTick);
        m_validNs = ns - m_epochStartNs;
        m_validEpoch = m_epoch;
      }
    }
    else if (!m_suspect)
      CheckRate(ns);
  }
  else
    m_tick = 1;

  m_tickAtLastReal = m_tick;
  m_lastRealNs = ns;
  m_lastKernelSeq = kernelSeq;

  const int64_t wakeUs = std::max<int64_t>(0, (now - ns) / 1000);
  m_wake[std::min<int64_t>(wakeUs / 50, WAKE_BINS - 1)].fetch_add(1, std::memory_order_relaxed);
  int64_t max = m_wakeMaxUs.load(std::memory_order_relaxed);
  while (wakeUs > max && !m_wakeMaxUs.compare_exchange_weak(max, wakeUs))
  {
  }

  Publish(ns, false);
}

void CTimekeeper::CheckRate(int64_t ns)
{
  // Is the panel running the nominal period? Some HDMI transmitters do not apply
  // the 1000/1001 rate FRAC_RATE_POLICY asks for (hdmitx20 SoCs), and then the
  // panel runs the integer sibling. Over 5 s of real vblanks the counted ticks
  // give the period to well under 1 ppm; a deviation of 300 ppm to 0.5 % that the
  // sibling explains to 100 ppm means the mode is the sibling: a new epoch at that
  // nominal period. Not a filtered rate: the choice is between two nominal modes.
  //
  // Measured on CLOCK_MONOTONIC_RAW: CLOCK_MONOTONIC is slewed by NTP, after a
  // boot by several hundred ppm (G12B: -870 ppm seen), which this test would
  // take for the sibling. The raw clock is the undisciplined crystal (tens of
  // ppm). The vblank's MONOTONIC time moves to it by the clocks' offset now.
  struct timespec mono = {}, raw = {};
  clock_gettime(CLOCK_MONOTONIC, &mono);
  clock_gettime(CLOCK_MONOTONIC_RAW, &raw);
  const int64_t rawNs = ns + (static_cast<int64_t>(raw.tv_sec) - mono.tv_sec) * 1000000000LL +
                       (static_cast<int64_t>(raw.tv_nsec) - mono.tv_nsec);
  if (!m_rateRefNs)
  {
    m_rateRefNs = rawNs;
    m_rateRefTick = m_tick;
    return;
  }
  if (rawNs - m_rateRefNs < 5000000000LL || m_tick <= m_rateRefTick)
    return;
  const double measured =
      static_cast<double>(rawNs - m_rateRefNs) / static_cast<double>(m_tick - m_rateRefTick);
  m_rateRefNs = rawNs;
  m_rateRefTick = m_tick;
  const double nominal = NominalNs();
  const double deviation = std::fabs(measured / nominal - 1.0);
  if (deviation < 0.0003 || deviation > 0.005)
    return;
  const bool slower = measured > nominal;
  const uint64_t num = slower ? m_num * 1001 : m_num * 1000;
  const uint64_t den = slower ? m_den * 1000 : m_den * 1001;
  const double sibling = 1e9 * static_cast<double>(num) / static_cast<double>(den);
  if (std::fabs(measured / sibling - 1.0) > 0.0001)
    return;
  const uint64_t g = std::gcd(num, den);
  m_modeOldNum = m_num;
  m_modeOldDen = m_den;
  m_num = num / g;
  m_den = den / g;
  m_epoch++;
  m_epochStartNs = ns;
  m_epochStartTick = m_tick;
  m_rateRefNs = 0;
  m_rateCorrections.fetch_add(1, std::memory_order_relaxed);
}

void CTimekeeper::OnTimeout(int64_t now)
{
  // no vblank for 1.5 periods: keep time with timer ticks at the nominal rate
  if (!m_lastRealNs)
    return;
  const double nominal = NominalNs();
  while (now - m_lastPublishedNs > 1.5 * nominal)
  {
    m_tick++;
    m_synthetic.fetch_add(1, std::memory_order_relaxed);
    Publish(m_lastPublishedNs + static_cast<int64_t>(nominal), true);
  }
}

void CTimekeeper::Publish(int64_t vblankNs, bool synthetic)
{
  m_lastPublishedNs = vblankNs;
  const int64_t values[TL_COUNT] = {static_cast<int64_t>(m_tick),
                                    static_cast<int64_t>(m_lastKernelSeq),
                                    vblankNs,
                                    static_cast<int64_t>(m_num),
                                    static_cast<int64_t>(m_den),
                                    static_cast<int64_t>(m_epoch),
                                    synthetic ? 1 : 0};
  TimelineBoard().Write(values);
  TimelineTicks().fetch_add(1, std::memory_order_release);
  TimelineTicks().notify_all();
  const uint64_t one = 1;
  if (write(m_tickFd, &one, sizeof(one)) < 0)
  {
  }
}

void CTimekeeper::Report()
{
  pthread_setname_np(pthread_self(), "TimekeeperLog");
  OUTPUT::SetThreadRole("timekeeper");
  bool startLogged = false;
  int64_t lastEpoch = 0;
  uint64_t validLogged = 0;
  int64_t lastTick = -1;
  int seconds = 0;

  // samples since the last change of epoch / clock segment / sink position
  std::deque<std::pair<double, double>> rate;     // tick → vblank ns
  std::deque<std::pair<double, double>> clock;    // kernel seq → CDVDClock µs
  std::deque<std::pair<double, double>> audio;    // timeline tick (at the read) → frames
  std::deque<std::pair<double, double>> audioHt;  // timeline tick (at htstamp) → frames
  int64_t audioOpen = -1;
  int64_t audioRate = 0;
  int64_t lastAudioMono = 0;
  int64_t maxLag = 0;
  int64_t steppedBack = 0;
  int pinsN = 0;
  uint64_t dupLogged = 0;
  uint64_t reanchorLogged = 0;
  double pinsSum = 0, pinsMin = 1e9, pinsMax = -1e9;
  // the same by the label of the audio content: a counted audio clock cancels
  // out of the pts comparison, so a step the codec leaves in place shows only here
  double labelSum = 0, labelMin = 1e9, labelMax = -1e9;
  double videoVsClockSum = 0, audioVsClockSum = 0;

  while (!m_stop)
  {
    {
      std::unique_lock lock(m_reportMutex);
      m_reportCond.wait_for(lock, 1s, [this] { return m_stop.load(); });
    }
    if (m_stop)
      break;

    // before the timeline: a re-anchor counted after this read is not taken for this sample's
    const uint64_t reanchors = m_reanchors.load(std::memory_order_acquire);
    int64_t tl[TL_COUNT];
    if (!TimelineBoard().Read(tl))
      continue;
    const double nominalNs = 1e9 * static_cast<double>(tl[TL_PERIOD_NUM]) / tl[TL_PERIOD_DEN];

    if (!startLogged)
    {
      const int rt = m_rtResult.load();
      CLog::Log(LOGINFO,
                "TIMEKEEPER started (shadow): SCHED_FIFO {} {}, mode period {}/{} s ({:.6f} Hz)",
                TIME_PRIORITY, rt == 0 ? std::string("granted") : "refused: " + std::string(strerror(rt)),
                tl[TL_PERIOD_NUM], tl[TL_PERIOD_DEN], 1e9 / nominalNs);
      startLogged = true;
    }

    if (const uint64_t dup = m_dupSkipped.load(std::memory_order_acquire); dup != dupLogged)
    {
      CLog::Log(LOGINFO,
                "TIMEKEEPER: vblank skipped, a repeated timestamp at a mode set (P5-7): kseq {} ns {} "
                "({} so far)",
                m_dupKseq.load(std::memory_order_relaxed), m_dupNs.load(std::memory_order_relaxed),
                dup);
      dupLogged = dup;
    }

    if (tl[TL_EPOCH] != lastEpoch)
    {
      if (lastEpoch)
      {
        const double oldNs = 1e9 * static_cast<double>(m_modeOldNum.load()) / m_modeOldDen.load();
        CLog::Log(LOGINFO, "TIMEKEEPER epoch {}: mode period {}/{} s ({:.6f} Hz), was {:.6f} Hz",
                  tl[TL_EPOCH], tl[TL_PERIOD_NUM], tl[TL_PERIOD_DEN], 1e9 / nominalNs,
                  1e9 / oldNs);
      }
      lastEpoch = tl[TL_EPOCH];
      reanchorLogged = reanchors;
      rate.clear();
      clock.clear();
      audio.clear();
      audioHt.clear();
    }
    else if (reanchors != reanchorLogged)
    {
      CLog::Log(LOGINFO,
                "TIMEKEEPER epoch {}: a mode set at the same period (P5-7), the vblank grid's phase "
                "stepped {:+.3f} ms; the fits restart ({} so far)",
                tl[TL_EPOCH], m_reanchorStepNs.load(std::memory_order_relaxed) / 1e6, reanchors);
      reanchorLogged = reanchors;
      rate.clear();
      clock.clear();
      audio.clear();
      audioHt.clear();
    }
    const uint64_t validEpoch = m_validEpoch.load();
    if (validEpoch == static_cast<uint64_t>(tl[TL_EPOCH]) && validEpoch != validLogged &&
        validEpoch > 1)
    {
      CLog::Log(LOGINFO,
                "TIMEKEEPER epoch {}: period valid after {} ticks, {:.1f} ms after the last vblank "
                "on the previous mode's grid",
                validEpoch, m_validTicks.load(), m_validNs.load() / 1e6);
      validLogged = validEpoch;
    }

    if (tl[TL_TICK] < lastTick)
      steppedBack++;
    lastTick = tl[TL_TICK];
    if (!tl[TL_SYNTHETIC])
      Keep(rate, static_cast<double>(tl[TL_TICK]), static_cast<double>(tl[TL_VBLANK_NS]));

    // CDVDClock as the coordinator saw it at its last tick
    int64_t cs[CS_COUNT] = {};
    if (CoordinatorBoard().Read(cs) && cs[CS_PLAYING])
    {
      maxLag = std::max(maxLag, tl[TL_KERNEL_SEQ] - cs[CS_SEQ]);
      const double x = static_cast<double>(cs[CS_SEQ]);
      const double y = static_cast<double>(cs[CS_CLOCK_US]);
      if (!clock.empty())
      {
        // a seek or discontinuity: start a new segment
        const auto& [px, py] = clock.back();
        const double predicted = py + (x - px) * nominalNs / 1000.0;
        if (x <= px || std::fabs(y - predicted) > 50000.0)
          clock.clear();
      }
      if (clock.empty() || x > clock.back().first)
        Keep(clock, x, y);
    }
    else
      clock.clear();

    // the sink's position against the timeline
    int64_t ap[AP_COUNT];
    if (AudioBoard().Read(ap) && ap[AP_RATE] > 0)
    {
      if (ap[AP_OPEN_ID] != audioOpen || ap[AP_RATE] != audioRate)
      {
        audio.clear();
        audioHt.clear();
        audioOpen = ap[AP_OPEN_ID];
        audioRate = ap[AP_RATE];
      }
      const int64_t age = tl[TL_VBLANK_NS] - ap[AP_MONO_NS];
      if (ap[AP_MONO_NS] != lastAudioMono && std::llabs(age) < 500000000)
      {
        lastAudioMono = ap[AP_MONO_NS];
        const double tickAtRead =
            tl[TL_TICK] + static_cast<double>(ap[AP_MONO_NS] - tl[TL_VBLANK_NS]) / nominalNs;
        Keep(audio, tickAtRead, static_cast<double>(ap[AP_FRAMES_PLAYED]));
        if (ap[AP_HTSTAMP_NS])
        {
          const int64_t htMono = ap[AP_HTSTAMP_NS] - (ap[AP_WALL_NS] - ap[AP_MONO_NS]);
          const double tickAtHt =
              tl[TL_TICK] + static_cast<double>(htMono - tl[TL_VBLANK_NS]) / nominalNs;
          Keep(audioHt, tickAtHt, static_cast<double>(ap[AP_FRAMES_PLAYED]));
        }
      }
    }

    // audio minus video at the outputs: the pts on the pins against the pts on
    // screen, both brought to the same instant
    int64_t vp[VP_COUNT], aq[AQ_COUNT];
    if (VideoPinsBoard().Read(vp) && AudioPinsBoard().Read(aq) && cs[CS_PLAYING] &&
        std::llabs(vp[VP_ON_SCREEN_NS] - tl[TL_VBLANK_NS]) < 1000000000 &&
        std::llabs(aq[AQ_ON_PINS_NS] - tl[TL_VBLANK_NS]) < 1000000000)
    {
      const double aheadMs = (static_cast<double>(aq[AQ_PTS_US] - vp[VP_PTS_US]) -
                              static_cast<double>(aq[AQ_ON_PINS_NS] - vp[VP_ON_SCREEN_NS]) / 1000.0) /
                             1000.0;
      // 5H-P1: a frame put on screen before this run of the clock (the held start frame of a
      // reopen, the frame of a pause) is still the latest until the next one: its instant
      // does not pair with the running clock
      if (cs[CS_RUN_SINCE_NS] && vp[VP_ON_SCREEN_NS] < cs[CS_RUN_SINCE_NS])
      {
        if (std::abs(aheadMs) > 5.0)
          CLog::Log(LOGDEBUG, LOGREALPLAYER,
                    "TIMEKEEPER pins off {:+.2f} ms not counted: video on screen at {} ns, before "
                    "the clock ran at {} ns",
                    aheadMs, vp[VP_ON_SCREEN_NS], cs[CS_RUN_SINCE_NS]);
      }
      // off 1x (trick play, or the instant it starts) the outputs don't pair
      // with a clock that no longer runs 1:1
      else if (std::llabs(cs[CS_SPEED_PPM]) > 10000)
      {
        if (std::abs(aheadMs) > 5.0)
          CLog::Log(LOGDEBUG, LOGREALPLAYER,
                    "TIMEKEEPER pins off {:+.2f} ms not counted: clock speed {:+} ppm", aheadMs,
                    cs[CS_SPEED_PPM]);
      }
      else
      {
        pinsN++;
        pinsSum += aheadMs;
        pinsMin = std::min(pinsMin, aheadMs);
        pinsMax = std::max(pinsMax, aheadMs);
        const double labelAheadMs =
            (static_cast<double>(aq[AQ_LABEL_US] - vp[VP_PTS_US]) -
             static_cast<double>(aq[AQ_ON_PINS_NS] - vp[VP_ON_SCREEN_NS]) / 1000.0) /
            1000.0;
        labelSum += labelAheadMs;
        labelMin = std::min(labelMin, labelAheadMs);
        labelMax = std::max(labelMax, labelAheadMs);
        // each output against CDVDClock at the same instant (the clock runs 1:1)
        const auto clockAt = [&](int64_t ns)
        { return static_cast<double>(cs[CS_CLOCK_US]) + (ns - cs[CS_VBLANK_NS]) / 1000.0; };
        const double videoVsClock = (vp[VP_PTS_US] - clockAt(vp[VP_ON_SCREEN_NS])) / 1000.0;
        const double audioVsClock = (aq[AQ_PTS_US] - clockAt(aq[AQ_ON_PINS_NS])) / 1000.0;
        videoVsClockSum += videoVsClock;
        audioVsClockSum += audioVsClock;
        if (std::abs(aheadMs) > 5.0)
          CLog::Log(LOGDEBUG, LOGREALPLAYER,
                    "TIMEKEEPER pins off {:+.2f} ms: video {:+.2f} audio {:+.2f} ms against "
                    "CDVDClock | video pts {} us on screen at {} ns | audio pts {} us on the pins "
                    "at {} ns | CDVDClock {} us at vblank {} ns (seq {}) | vblank {} ns",
                    aheadMs, videoVsClock, audioVsClock, vp[VP_PTS_US], vp[VP_ON_SCREEN_NS],
                    aq[AQ_PTS_US], aq[AQ_ON_PINS_NS], cs[CS_CLOCK_US], cs[CS_VBLANK_NS], cs[CS_SEQ],
                    tl[TL_VBLANK_NS]);
        if (pinsN == 1)
          CLog::Log(
              LOGDEBUG, LOGREALPLAYER,
              "TIMEKEEPER pins sample: video pts {} us on screen at {} ns | audio pts {} us on "
              "the pins at {} ns | CDVDClock {} us at vblank {} ns (seq {})",
              vp[VP_PTS_US], vp[VP_ON_SCREEN_NS], aq[AQ_PTS_US], aq[AQ_ON_PINS_NS], cs[CS_CLOCK_US],
              cs[CS_VBLANK_NS], cs[CS_SEQ]);
      }
    }

    if (++seconds < REPORT_SECONDS)
      continue;
    seconds = 0;

    // the kernel's view of the mode, read here and never on the time thread
    uint64_t crtcNum = 0, crtcDen = 0;
    const bool crtcRead = ReadMode(crtcNum, crtcDen);
    const bool crtcMatch =
        crtcRead && crtcNum * static_cast<uint64_t>(tl[TL_PERIOD_DEN]) ==
                        crtcDen * static_cast<uint64_t>(tl[TL_PERIOD_NUM]);
    if (crtcRead && !crtcMatch)
      CLog::Log(LOGWARNING, "TIMEKEEPER epoch {}: the CRTC mode period is {}/{} s, the timeline "
                            "uses {}/{} s",
                tl[TL_EPOCH], crtcNum, crtcDen, tl[TL_PERIOD_NUM], tl[TL_PERIOD_DEN]);

    // wake latency after vblank over the window
    uint32_t bins[WAKE_BINS];
    uint64_t total = 0;
    for (int i = 0; i < WAKE_BINS; i++)
    {
      bins[i] = m_wake[i].exchange(0, std::memory_order_relaxed);
      total += bins[i];
    }
    auto percentile = [&](double p)
    {
      const uint64_t want = static_cast<uint64_t>(std::ceil(p * total));
      uint64_t seen = 0;
      for (int i = 0; i < WAKE_BINS; i++)
      {
        seen += bins[i];
        if (seen >= want)
          return (i + 1) * 50;
      }
      return WAKE_BINS * 50;
    };
    const int64_t wakeMax = m_wakeMaxUs.exchange(0);

    const Fit r = FitLine(rate);
    const double ratePpm = r.n >= 3 ? (r.slope / nominalNs - 1.0) * 1e6 : 0.0;
    const Fit c = FitLine(clock);
    const double clockPpm = c.n >= 3 ? (c.slope / (nominalNs / 1000.0) - 1.0) * 1e6 : 0.0;
    const Fit a = FitLine(audio);
    const Fit h = FitLine(audioHt);
    const double framesPerTick = audioRate * nominalNs / 1e9;
    const double audioPpm = a.n >= 3 ? (a.slope / framesPerTick - 1.0) * 1e6 : 0.0;
    const double audioHtPpm = h.n >= 3 ? (h.slope / framesPerTick - 1.0) * 1e6 : 0.0;
    const double usPerFrame = audioRate ? 1e6 / audioRate : 0.0;

    CLog::Log(
        LOGDEBUG, LOGREALPLAYER,
        "TIMEKEEPER epoch {} tick {} kseq {} | wake us p50 {} p99 {} p99.9 {} max {} (n {}) | "
        "skips {} synthetic {} heldback {} queue errors {} stepped back {} rate corrections {} "
        "mode reads {} (max {} us) | vblank vs "
        "nominal {:+.2f} ppm (n {}, resid {:.0f} us) | CDVDClock vs timeline {:+.1f} ppm "
        "(n {}, resid rms {:.2f} max {:.2f} ms, coordinator lag {} vblanks) | audio {} Hz vs "
        "timeline {:+.2f} ppm (n {}, resid rms {:.0f} max {:.0f} us); at htstamp {:+.2f} ppm "
        "(n {}, resid rms {:.0f} max {:.0f} us)",
        tl[TL_EPOCH], tl[TL_TICK], tl[TL_KERNEL_SEQ], percentile(0.5), percentile(0.99),
        percentile(0.999), wakeMax, total, m_skips.load(), m_synthetic.load(), m_heldBack.load(),
        m_queueErrors.load(), steppedBack, m_rateCorrections.load(), m_modeReads.exchange(0),
        m_modeReadMaxUs.exchange(0), ratePpm, r.n, r.rms / 1000.0, clockPpm, c.n, c.rms / 1000.0,
        c.max / 1000.0, maxLag, audioRate, audioPpm, a.n, a.rms * usPerFrame, a.max * usPerFrame,
        audioHtPpm, h.n, h.rms * usPerFrame, h.max * usPerFrame);
    maxLag = 0;
    if (pinsN)
      CLog::Log(LOGDEBUG, LOGREALPLAYER,
                "TIMEKEEPER pins: audio ahead of video at the outputs mean {:+.2f} ms min {:+.2f} "
                "max {:+.2f} (n {}) | by label mean {:+.2f} min {:+.2f} max {:+.2f} | against "
                "CDVDClock: video {:+.2f} ms, audio {:+.2f} ms",
                pinsSum / pinsN, pinsMin, pinsMax, pinsN, labelSum / pinsN, labelMin, labelMax,
                videoVsClockSum / pinsN, audioVsClockSum / pinsN);
    pinsN = 0;
    pinsSum = 0;
    videoVsClockSum = 0;
    audioVsClockSum = 0;
    pinsMin = 1e9;
    pinsMax = -1e9;
    labelSum = 0;
    labelMin = 1e9;
    labelMax = -1e9;
  }
}
