/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "ThreadRole.h"

#include "utils/log.h"
#include "windowing/amlogic/GraphicsTick.h"

#include <cstdint>
#include <cstring>
#include <unordered_set>

#include <dlfcn.h>
#include <unistd.h>

namespace OUTPUT
{
namespace
{
constexpr const char* ROLE_NAMES[ROLE_COUNT] = {"unknown", "main", "P", "V", "C",
                                                "RefClock", "G", "W", "A", "timekeeper"};
} // namespace

void SetThreadRole(const char* role)
{
  for (int i = 0; i < ROLE_COUNT; i++)
  {
    if (std::strcmp(ROLE_NAMES[i], role) == 0)
    {
      threadRole = i;
      // logging never blocks the video path (ruling 2026-11-22): every line these threads log,
      // from any code, goes through the GTLOG writer; P, W and main write theirs at once
      bool routed = false;
      for (const char* name : {"V", "C", "RefClock", "G", "A", "timekeeper"})
        routed = routed || std::strcmp(role, name) == 0;
      CLog::SetThreadRoute(routed ? &GRAPHICSTICK::GTLogRoute : nullptr);
      CLog::Log(LOGINFO, "THREADROLE {} tid {}{}", role, gettid(), routed ? " (log routed)" : "");
      return;
    }
  }
  CLog::Log(LOGERROR, "THREADROLE {} is not a role (tid {})", role, gettid());
}

int ResolveThreadRole()
{
  threadRole = gettid() == getpid() ? ROLE_MAIN : ROLE_UNKNOWN;
  return threadRole;
}

const char* ThreadRoleName(int role)
{
  return role >= 0 && role < ROLE_COUNT ? ROLE_NAMES[role] : "unknown";
}

void LogMainCoupling(const SCouplingSite& site, int role, const void* caller)
{
  const char* file = std::strrchr(site.file, '/');
  file = file ? file + 1 : site.file;
  Dl_info info = {};
  if (!caller)
    CLog::Log(LOGINFO, "MAINCOUPLING {}@{}:{} role={} tid={}", site.what, file, site.line,
              ROLE_NAMES[role], gettid());
  else if (dladdr(caller, &info) && info.dli_fname)
    CLog::Log(LOGINFO, "MAINCOUPLING {}@{}:{} role={} tid={} caller={}+{:#x}", site.what, file,
              site.line, ROLE_NAMES[role], gettid(), info.dli_fname,
              reinterpret_cast<uintptr_t>(caller) - reinterpret_cast<uintptr_t>(info.dli_fbase));
  else
    CLog::Log(LOGINFO, "MAINCOUPLING {}@{}:{} role={} tid={} caller={}", site.what, file,
              site.line, ROLE_NAMES[role], gettid(), caller);
}

void NoteSettingRead(const char* what, const std::string& id)
{
  const int role = ThreadRole();
  if (role <= ROLE_MAIN)
    return;
  thread_local std::unordered_set<std::string> seen;
  if (seen.insert(id).second)
    CLog::Log(LOGINFO, "MAINCOUPLING setting {} {} role={} tid={}", what, id, ROLE_NAMES[role],
              gettid());
}

} // namespace OUTPUT
