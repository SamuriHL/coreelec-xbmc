/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "GuiThreadCores.h"

#include "utils/log.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <map>
#include <string>

namespace
{
// set on the pinned thread only
thread_local bool t_pinned = false;
thread_local cpu_set_t t_all;
thread_local cpu_set_t t_fast;

std::string List(const cpu_set_t& set)
{
  std::string text;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
    if (CPU_ISSET(cpu, &set))
      text += (text.empty() ? "" : ",") + std::to_string(cpu);
  return text;
}
} // namespace

void GUITHREADCORES::Pin()
{
  if (t_pinned || sched_getaffinity(0, sizeof(t_all), &t_all) != 0)
    return;

  std::map<int, int> capacity;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
  {
    if (!CPU_ISSET(cpu, &t_all))
      continue;
    std::ifstream file("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/cpu_capacity");
    int value = 0;
    if (!(file >> value))
      return;
    capacity[cpu] = value;
  }

  int max = 0;
  for (const auto& [cpu, value] : capacity)
    max = std::max(max, value);
  CPU_ZERO(&t_fast);
  for (const auto& [cpu, value] : capacity)
    if (value == max)
      CPU_SET(cpu, &t_fast);

  // a single fast core would be shared with every other busy thread
  if (CPU_COUNT(&t_fast) < 2 || CPU_EQUAL(&t_fast, &t_all))
    return;

  if (sched_setaffinity(0, sizeof(t_fast), &t_fast) != 0)
  {
    CLog::Log(LOGWARNING, "GUI thread not kept on cores {}: {}", List(t_fast),
              std::strerror(errno));
    return;
  }
  t_pinned = true;
  CLog::Log(LOGINFO, "GUI thread kept on the fast cores {} of {}", List(t_fast), List(t_all));
}

void GUITHREADCORES::Maintain()
{
  static unsigned int s_calls = 0;
  if (!t_pinned || (++s_calls & 255) != 0)
    return;
  cpu_set_t now;
  if (sched_getaffinity(0, sizeof(now), &now) == 0 && !CPU_EQUAL(&now, &t_fast) &&
      sched_setaffinity(0, sizeof(t_fast), &t_fast) == 0)
    CLog::Log(LOGDEBUG, "GUI thread back on the fast cores {} from {}", List(t_fast), List(now));
}

std::optional<cpu_set_t> GUITHREADCORES::ChildMask()
{
  if (!t_pinned)
    return std::nullopt;
  return t_all;
}
