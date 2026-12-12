/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

// spdlog specific defines
// clang-format off
#include <string_view>
#define SPDLOG_LEVEL_NAMES \
{ \
  std::string_view{"TRACE"}, \
  std::string_view{"DEBUG"}, \
  std::string_view{"INFO"}, \
  std::string_view{"WARNING"}, \
  std::string_view{"ERROR"}, \
  std::string_view{"FATAL"}, \
  std::string_view{"OFF"} \
};
// clang-format on

#include "commons/ilog.h"
#include "settings/lib/ISettingCallback.h"
#include "settings/lib/ISettingsHandler.h"
#include "settings/lib/SettingDefinitions.h"
#include "utils/IPlatformLog.h"
#include "utils/logtypes.h"

#include <chrono>
#include <memory>
#include <source_location>
#include <string>
#include <vector>

#include <spdlog/spdlog.h>

namespace spdlog::sinks
{
class sink;

template<typename Mutex>
class dist_sink;
} // namespace spdlog::sinks

#if FMT_VERSION >= 100000
using fmt::enums::format_as;

namespace fmt
{
template<typename T, typename Char>
struct formatter<std::atomic<T>, Char> : formatter<T, Char>
{
};
} // namespace fmt
#endif

class CLog : public ISettingsHandler, public ISettingCallback
{
public:
  // id of the "general" log component
  static constexpr uint32_t LOG_COMPONENT_GENERAL = 0;

  CLog();
  ~CLog() override;

  // implementation of ISettingsHandler
  void OnSettingsLoaded() override;

  // implementation of ISettingCallback
  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;

  void Initialize(const std::string& path);
  void UnregisterFromSettings();
  void Deinitialize();

  void SetLogLevel(int level);
  int GetLogLevel() const { return m_logLevel; }
  bool IsLogLevelLogged(int loglevel) const;

  bool CanLogComponent(uint32_t component) const;
  static void SettingOptionsLoggingComponentsFiller(const std::shared_ptr<const CSetting>& setting,
                                                    std::vector<IntegerSettingOption>& list,
                                                    int& current);

  Logger GetLogger(const std::string& loggerName);

  template<typename... Args>
  static void Log(int level, fmt::format_string<Args...> format, Args&&... args)
  {
    Log(MapLogLevel(level), format, std::forward<Args>(args)...);
  }

  template<typename... Args>
  static void Log(int level, uint32_t component, fmt::format_string<Args...> format, Args&&... args)
  {
    if (!GetInstance().CanLogComponent(component))
      return;

    Log(MapLogLevel(level), component, format, std::forward<Args>(args)...);
  }

  template<typename... Args>
  static void Log(spdlog::level::level_enum level,
                  fmt::format_string<Args...> format,
                  Args&&... args)
  {
    Log(level, LOG_COMPONENT_GENERAL, format, std::forward<Args>(args)...);
  }

  template<typename... Args>
  static void Log(spdlog::level::level_enum level,
                  uint32_t component,
                  fmt::format_string<Args...> format,
                  Args&&... args)
  {
    if (!GetInstance().CanLogComponent(component))
      return;

#if FMT_VERSION >= 120200
    GetInstance().FormatAndLogInternal(level, component, format.str,
                                       fmt::make_format_args(args...));
#else
    GetInstance().FormatAndLogInternal(level, component, format, fmt::make_format_args(args...));
#endif
  }

  /*!
   * \brief A line formatted earlier, logged as if at time on thread threadId (spdlog's
   * details::os::thread_id() of the producer): the same pattern, time stamp and T: as a direct
   * Log there and then. For a log writer thread that takes the I/O off its producers (5.G2
   * GT-5, the Amlogic video path's GTLOG). Level and component gating as Log.
   */
  static void LogFormattedAt(int level,
                             uint32_t component,
                             std::string message,
                             std::chrono::system_clock::time_point time,
                             size_t threadId);
  //! spdlog's id of the calling thread, as the pattern's T: prints it
  static size_t ThreadIdForLog();

  /*!
   * \brief A thread that must never wait on log I/O (the Amlogic video path) hands every line
   * of every logger - CLog::Log from any code, named loggers, direct spdlog calls - to its route
   * instead of the sinks (whose dist_sink mutex a writer holds through the file write). The
   * route returns false to have the line written at once (no writer running). Per thread;
   * nullptr ends it. The line is final: formatted, with its time, level and thread.
   */
  using LineRoute = bool (*)(std::shared_ptr<void> logger,
                             int spdLevel,
                             std::string_view payload,
                             std::chrono::system_clock::time_point time,
                             size_t threadId);
  static void SetThreadRoute(LineRoute route);
  //! the route's writer: the line to its logger's sinks, as the producer's log would have done
  static void WriteRouted(const std::shared_ptr<void>& logger,
                          int spdLevel,
                          std::string_view payload,
                          std::chrono::system_clock::time_point time,
                          size_t threadId);

  template<typename... Args>
  static void Log(const std::string& loggerName,
                  int level,
                  fmt::format_string<Args...> format,
                  Args&&... args)
  {
#if FMT_VERSION >= 120200
    GetInstance().FormatAndLogInternal(loggerName, MapLogLevel(level), format.str,
                                       fmt::make_format_args(args...));
#else
    GetInstance().FormatAndLogInternal(loggerName, MapLogLevel(level), format,
                                       fmt::make_format_args(args...));
#endif
  }

#ifdef TARGET_WINDOWS
#define LogF(level, format, ...) Log((level), ("{}: " format), __FUNCTION__, ##__VA_ARGS__)
#define LogFC(level, component, format, ...) \
  Log((level), (component), ("{}: " format), __FUNCTION__, ##__VA_ARGS__)
#else
#define LogF(level, format, ...) \
  Log((level), ("{}: " format), std::source_location::current().function_name(), ##__VA_ARGS__)
#define LogFC(level, component, format, ...) \
  Log((level), (component), ("{}: " format), std::source_location::current().function_name(), \
      ##__VA_ARGS__)
#endif

private:
  static CLog& GetInstance();

  static spdlog::level::level_enum MapLogLevel(int level);

  void FormatAndLogInternal(spdlog::level::level_enum level,
                            uint32_t component,
                            fmt::string_view format,
                            fmt::format_args args);

  void FormatAndLogInternal(const std::string& loggerName,
                            spdlog::level::level_enum level,
                            fmt::string_view format,
                            fmt::format_args args);

  Logger CreateLogger(const std::string& loggerName);

  Logger GetLoggerById(uint32_t component);

  void SetComponentLogLevel(const std::vector<CVariant>& components);

  void FormatLineBreaks(std::string& message) const;

  std::unique_ptr<IPlatformLog> m_platform;
  std::shared_ptr<spdlog::sinks::dist_sink<std::mutex>> m_sinks;
  Logger m_defaultLogger;

  std::shared_ptr<spdlog::sinks::sink> m_fileSink;

  int m_logLevel{LOG_LEVEL_DEBUG};

  bool m_componentLogEnabled{false};
  uint32_t m_componentLogLevels{0};
};
