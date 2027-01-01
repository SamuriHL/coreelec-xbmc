/*
 *  Copyright (C) 2027 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/VideoPlayer/Interface/TimingConstants.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>

// Some files store their reordered pictures with decode times as pts (an mp4
// without a ctts box). Real display times of reordered pictures go down
// somewhere in decode order; times that only rise there but go down in output
// order are decode times. Handed out in sorted order they are right again.
// Not thread safe.
class CDecodeOrderPts
{
public:
  // a packet given to the decoder
  void Put(double pts)
  {
    if (m_displayTimes || pts == DVD_NOPTS_VALUE)
      return;
    if (m_lastIn != DVD_NOPTS_VALUE && pts < m_lastIn)
    {
      if (pts + RESTART >= m_lastIn)
      {
        m_displayTimes = true;
        m_repairing = false;
        Flush();
        return;
      }
      Flush();
    }
    m_lastIn = pts;
    m_pending.push_back({m_nextIn++, pts});
    m_times.push_back(pts);
    if (m_pending.size() > MAX_PENDING)
    {
      m_pending.pop_front();
      m_times.pop_front();
    }
  }

  // the display time of a picture the decoder returned with the time pts
  double Take(double pts)
  {
    if (m_displayTimes || pts == DVD_NOPTS_VALUE)
      return pts;
    const auto own = std::ranges::min_element(
        m_pending, {}, [pts](const Packet& packet) { return std::abs(packet.pts - pts); });
    if (own == m_pending.end() || std::abs(own->pts - pts) > TOLERANCE)
      return pts;
    const int64_t index = own->index;
    m_pending.erase(own);

    if (m_taken < LEARN)
      ++m_taken;
    if (index < m_newestOut)
    {
      m_repairing = true;
      m_reach = std::max(m_reach, m_newestOut - index);
    }
    m_newestOut = std::max(m_newestOut, index);

    // a packet left this far behind never became a picture
    const int64_t reach = m_repairing && m_taken == LEARN ? std::min(m_reach + 3, MAX_REACH)
                                                          : MAX_REACH;
    while (!m_pending.empty() && m_newestOut - m_pending.front().index > reach)
    {
      m_pending.pop_front();
      m_times.pop_front();
    }

    const double time = m_times.front();
    m_times.pop_front();
    return m_repairing ? time : pts;
  }

  // a seek: what was found out about the stream stays
  void Flush()
  {
    m_pending.clear();
    m_times.clear();
    m_lastIn = DVD_NOPTS_VALUE;
    m_nextIn = 0;
    m_newestOut = -1;
  }

  bool Repairing() const { return m_repairing; }

private:
  struct Packet
  {
    int64_t index;
    double pts;
  };

  static constexpr double TOLERANCE = 1000.0; // DVD_TIME_BASE is microseconds
  static constexpr double RESTART = 5000000.0; // further back is a new timeline
  static constexpr int64_t MAX_REACH = 16;
  static constexpr int LEARN = 240;
  static constexpr size_t MAX_PENDING = 1024;

  // both hold one entry per packet not seen as a picture yet
  std::deque<Packet> m_pending;
  std::deque<double> m_times;
  double m_lastIn{DVD_NOPTS_VALUE};
  int64_t m_nextIn{0};
  int64_t m_newestOut{-1};
  int64_t m_reach{0};
  int m_taken{0};
  bool m_displayTimes{false};
  bool m_repairing{false};
};
