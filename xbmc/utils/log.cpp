/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "log.h"

#include "CompileInfo.h"
#include "ServiceBroker.h"
#include "filesystem/File.h"
#include "resources/LocalizeStrings.h"
#include "resources/ResourcesComponent.h"
#include "settings/SettingUtils.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/SettingsContainer.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingsManager.h"
#include "utils/Map.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"

#include <cstring>
#include <set>

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/dist_sink.h>
#include <spdlog/sinks/dup_filter_sink.h>

namespace
{
constexpr unsigned char Utf8Bom[3] = {0xEF, 0xBB, 0xBF};
const std::string LogFileExtension = ".log";
const std::string LogPattern = "%Y-%m-%d %T.%e T:%-5t %7l <%n>: %v";

struct ComponentInfo
{
  const char* name{nullptr};
  uint32_t stringId{0};
};

// clang-format off
constexpr auto componentMap = make_map<int, ComponentInfo>({
  // component id,  component name, component setting value string id
  {LOGSAMBA,        {"samba",       669}},
  {LOGCURL,         {"curl",        670}},
  {LOGFFMPEG,       {"ffmpeg",      672}},
#ifdef HAS_DBUS
  {LOGDBUS,         {"dbus",        674}},
#endif
  {LOGJSONRPC,      {"jsonrpc",     675}},
  {LOGAUDIO,        {"audio",       676}},
#ifdef HAS_AIRTUNES
  {LOGAIRTUNES,     {"airtunes",    677}},
#endif
#ifdef HAS_UPNP
  {LOGUPNP,         {"upnp",        678}},
#endif
#ifdef HAVE_LIBCEC
  {LOGCEC,          {"cec",         679}},
#endif
  {LOGVIDEO,        {"video",       680}},
#ifdef HAS_WEB_SERVER
  {LOGWEBSERVER,    {"webserver",   681}},
#endif
  {LOGDATABASE,     {"database",    682}},
  {LOGAVTIMING,     {"avtiming",    683}},
  {LOGWINDOWING,    {"windowing",   684}},
  {LOGPVR,          {"pvr",         685}},
  {LOGEPG,          {"epg",         686}},
  {LOGANNOUNCE,     {"announce",    39117}},
#if defined(HAS_FILESYSTEM_SMB)
  {LOGWSDISCOVERY,  {"wsdiscovery", 37050}},
#endif
  {LOGADDONS,       {"addons",      39124}},
#ifdef HAVE_LIBBLURAY
  {LOGBLURAY,       {"bluray",      39126}},
#endif
  {LOGREALPLAYER,   {"real_player", 60422}},
});
// clang-format on

} // unnamed namespace

namespace
{
thread_local CLog::LineRoute t_lineRoute = nullptr;

// Every CLog logger: a routed thread's line leaves here, before any sink (and its mutex)
class CRoutedLogger : public spdlog::logger, public std::enable_shared_from_this<CRoutedLogger>
{
public:
  using spdlog::logger::logger;
  void SinkNow(const spdlog::details::log_msg& msg) { spdlog::logger::sink_it_(msg); }

protected:
  void sink_it_(const spdlog::details::log_msg& msg) override
  {
    if (t_lineRoute &&
        t_lineRoute(std::static_pointer_cast<void>(shared_from_this()), static_cast<int>(msg.level),
                    std::string_view(msg.payload.data(), msg.payload.size()), msg.time,
                    msg.thread_id))
      return;
    spdlog::logger::sink_it_(msg);
  }
};
} // namespace

CLog::CLog()
  : m_platform(IPlatformLog::CreatePlatformLog()),
    m_sinks(std::make_shared<spdlog::sinks::dist_sink_mt>()),
    m_defaultLogger(CreateLogger("general"))
{
  // add platform-specific debug sinks
  m_platform->AddSinks(m_sinks);

  // register the default logger with spdlog
  spdlog::set_default_logger(m_defaultLogger);

  // Create every component logger up front, on this thread, before any other
  // exists.
  //
  // GetLogger(const std::string&) is an unsynchronised check-then-act: it calls
  // spdlog::get and, on nullptr, CreateLogger. Two threads first touching the
  // same component logger can both see nullptr, and the loser's
  // spdlog::initialize_logger throws spdlog_ex ("logger with name '...' already
  // exists"). That exception unwinds out of whichever thread lost and is only
  // logged by CThread's handler, so the thread simply disappears.
  //
  // Observed 2026-09-06: CVideoPlayerAudio::Process died nine milliseconds after
  // starting, losing the race for "audio" against the player thread's first
  // component-logged line. Nothing restarts that thread, so the audio queue
  // filled, VideoPlayer stopped reading the demuxer, video never left
  // SYNC_WAITSYNC, and a Blu-ray froze for twenty seconds with no error logged.
  //
  // componentMap is a compile-time constant set, so pre-creating it here closes
  // the race for good without putting a lock on the logging hot path. Only
  // reachable when component logging is enabled - which is exactly when someone
  // is trying to diagnose something.
  for (const auto& component : componentMap)
    CreateLogger(component.second.name);

  // set the formatting pattern globally
  spdlog::set_pattern(LogPattern);

  // flush on debug logs
  spdlog::flush_on(spdlog::level::debug);

  // set the log level
  SetLogLevel(m_logLevel);
}

CLog::~CLog()
{
  for (const auto& component : componentMap)
    spdlog::drop(component.second.name);

  spdlog::drop("general");
}

void CLog::OnSettingsLoaded()
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  m_componentLogEnabled = settings->GetBool(CSettings::SETTING_DEBUG_EXTRALOGGING);
  SetComponentLogLevel(settings->GetList(CSettings::SETTING_DEBUG_SETEXTRALOGLEVEL));
}

void CLog::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  if (setting == nullptr)
    return;

  const std::string& settingId = setting->GetId();
  if (settingId == CSettings::SETTING_DEBUG_EXTRALOGGING)
    m_componentLogEnabled = std::static_pointer_cast<const CSettingBool>(setting)->GetValue();
  else if (settingId == CSettings::SETTING_DEBUG_SETEXTRALOGLEVEL)
    SetComponentLogLevel(
        CSettingUtils::GetList(std::static_pointer_cast<const CSettingList>(setting)));
}

void CLog::Initialize(const std::string& path) 
{
  if (m_fileSink != nullptr)
    return;

  // register setting callbacks
  auto settingsManager =
      CServiceBroker::GetSettingsComponent()->GetSettings()->GetSettingsManager();
  settingsManager->RegisterSettingOptionsFiller("loggingcomponents",
                                                SettingOptionsLoggingComponentsFiller);
  settingsManager->RegisterSettingsHandler(this);
  settingsManager->RegisterCallback(
      this, {CSettings::SETTING_DEBUG_EXTRALOGGING, CSettings::SETTING_DEBUG_SETEXTRALOGLEVEL});

  if (path.empty())
    return;

  // put together the path to the log file(s)
  std::string appName = CCompileInfo::GetAppName();
  StringUtils::ToLower(appName);
  const std::string filePathBase = URIUtils::AddFileToFolder(path, appName);
  const std::string filePath = filePathBase + LogFileExtension;
  const std::string oldFilePath = filePathBase + ".old" + LogFileExtension;

  // handle old.log by deleting an existing old.log and renaming the last log to old.log
  XFILE::CFile::Delete(oldFilePath);
  XFILE::CFile::Rename(filePath, oldFilePath);

  // write UTF-8 BOM
  {
    XFILE::CFile file;
    if (file.OpenForWrite(filePath, true))
      file.Write(Utf8Bom, sizeof(Utf8Bom));
  }

  // create the file sink within a duplicate filter sink
  auto duplicateFilterSink =
      std::make_shared<spdlog::sinks::dup_filter_sink_st>(std::chrono::seconds(10));
  auto basicFileSink = std::make_shared<spdlog::sinks::basic_file_sink_st>(
      m_platform->GetLogFilename(filePath), false);
  basicFileSink->set_pattern(LogPattern);
  duplicateFilterSink->add_sink(basicFileSink);
  m_fileSink = duplicateFilterSink;

  // add it to the existing sinks
  m_sinks->add_sink(m_fileSink);
}

void CLog::UnregisterFromSettings()
{
  // unregister setting callbacks
  auto settingsManager =
      CServiceBroker::GetSettingsComponent()->GetSettings()->GetSettingsManager();
  settingsManager->UnregisterSettingOptionsFiller("loggingcomponents");
  settingsManager->UnregisterSettingsHandler(this);
  settingsManager->UnregisterCallback(this);
}

void CLog::Deinitialize()
{
  if (m_fileSink == nullptr)
    return;

  // flush all loggers
  spdlog::apply_all([](const std::shared_ptr<spdlog::logger>& logger) { logger->flush(); });

  // flush the file sink
  m_fileSink->flush();

  // remove and destroy the file sink
  m_sinks->remove_sink(m_fileSink);
  m_fileSink.reset();
}

void CLog::SetLogLevel(int level)
{
  if (level < LOG_LEVEL_NONE || level > LOG_LEVEL_MAX)
    return;

  m_logLevel = level;

  auto spdLevel = spdlog::level::info;
  if (level <= LOG_LEVEL_NONE)
    spdLevel = spdlog::level::off;
  else if (level >= LOG_LEVEL_DEBUG)
    spdLevel = spdlog::level::trace;

  if (m_defaultLogger != nullptr && m_defaultLogger->level() == spdLevel)
    return;

  spdlog::set_level(spdLevel);
  FormatAndLogInternal(spdlog::level::info, LOG_COMPONENT_GENERAL, "Log level changed to \"{}\"",
                       fmt::make_format_args(spdlog::level::to_string_view(spdLevel)));
}

bool CLog::IsLogLevelLogged(int loglevel) const
{
  if (m_logLevel >= LOG_LEVEL_DEBUG)
    return true;
  if (m_logLevel <= LOG_LEVEL_NONE)
    return false;

  return (loglevel & LOGMASK) >= LOGINFO;
}

bool CLog::CanLogComponent(uint32_t component) const
{
  if (component == LOG_COMPONENT_GENERAL)
    return true;

  if (!m_componentLogEnabled)
    return false;

  return ((m_componentLogLevels & component) == component);
}

void CLog::SettingOptionsLoggingComponentsFiller(const SettingConstPtr& setting,
                                                 std::vector<IntegerSettingOption>& list,
                                                 int& current)
{
  for (const auto& [id, names] : componentMap)
  {
    // localized component setting name, component id
    list.emplace_back(
        CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(names.stringId), id);
  }
}

Logger CLog::GetLoggerById(uint32_t component)
{
  if (component != LOG_COMPONENT_GENERAL)
  {
    const auto it{componentMap.find(component)};
    if (it != componentMap.cend())
      return GetLogger((*it).second.name);
  }
  // default and fallback
  return m_defaultLogger;
}

Logger CLog::GetLogger(const std::string& loggerName)
{
  auto logger = spdlog::get(loggerName);
  if (logger == nullptr)
  {
    // Component loggers are pre-created in the constructor and never land here.
    // Loggers named at runtime - per-addon, UPnP, the web server - still can,
    // and two threads can reach this for the same name at once. The loser's
    // initialize_logger throws, and letting that escape a worker thread kills
    // it silently; take whichever registration won instead.
    try
    {
      logger = CreateLogger(loggerName);
    }
    catch (const spdlog::spdlog_ex&)
    {
      logger = spdlog::get(loggerName);
      if (logger == nullptr)
        return m_defaultLogger;
    }
  }

  return logger;
}

CLog& CLog::GetInstance()
{
  return CServiceBroker::GetLogging();
}

spdlog::level::level_enum CLog::MapLogLevel(int level)
{
  switch (level)
  {
    case LOGDEBUG:
      return spdlog::level::debug;
    case LOGINFO:
      return spdlog::level::info;
    case LOGWARNING:
      return spdlog::level::warn;
    case LOGERROR:
      return spdlog::level::err;
    case LOGFATAL:
      return spdlog::level::critical;
    case LOGNONE:
      return spdlog::level::off;

    default:
      break;
  }

  return spdlog::level::info;
}

void CLog::FormatAndLogInternal(spdlog::level::level_enum level,
                                uint32_t component,
                                fmt::string_view format,
                                fmt::format_args args)
{
  if (level < m_defaultLogger->level())
    return;

  auto message = fmt::vformat(format, args);
  FormatLineBreaks(message);
  GetLoggerById(component)->log(level, message);
}

void CLog::LogFormattedAt(int level,
                          uint32_t component,
                          std::string message,
                          std::chrono::system_clock::time_point time,
                          size_t threadId)
{
  CLog& log = GetInstance();
  if (!log.CanLogComponent(component))
    return;
  const spdlog::level::level_enum spdLevel = MapLogLevel(level);
  if (spdLevel < log.m_defaultLogger->level())
    return;
  log.FormatLineBreaks(message);
  const Logger logger = log.GetLoggerById(component);
  // as spdlog::logger::log would, with the producer's time and thread
  spdlog::details::log_msg msg(time, spdlog::source_loc{}, logger->name(), spdLevel, message);
  msg.thread_id = threadId;
  try
  {
    for (const auto& sink : logger->sinks())
      if (sink->should_log(spdLevel))
        sink->log(msg);
    if (spdLevel >= logger->flush_level())
      logger->flush();
  }
  catch (...)
  {
    // as spdlog's own sink_it_: a failing sink never takes the writer down
  }
}

void CLog::SetThreadRoute(LineRoute route)
{
  t_lineRoute = route;
}

void CLog::WriteRouted(const std::shared_ptr<void>& logger,
                       int spdLevel,
                       std::string_view payload,
                       std::chrono::system_clock::time_point time,
                       size_t threadId)
{
  auto* routed = static_cast<CRoutedLogger*>(logger.get());
  spdlog::details::log_msg msg(time, spdlog::source_loc{}, routed->name(),
                               static_cast<spdlog::level::level_enum>(spdLevel),
                               spdlog::string_view_t(payload.data(), payload.size()));
  msg.thread_id = threadId;
  routed->SinkNow(msg);
}

size_t CLog::ThreadIdForLog()
{
  return spdlog::details::os::thread_id();
}

void CLog::FormatAndLogInternal(const std::string& loggerName,
                                spdlog::level::level_enum level,
                                fmt::string_view format,
                                fmt::format_args args)
{
  if (level < m_defaultLogger->level())
    return;

  auto message = fmt::vformat(format, args);
  FormatLineBreaks(message);
  GetLogger(loggerName)->log(level, message);
}

Logger CLog::CreateLogger(const std::string& loggerName)
{
  // create the logger
  auto logger = std::make_shared<CRoutedLogger>(loggerName, m_sinks);

  // initialize the logger
  spdlog::initialize_logger(logger);

  return logger;
}

void CLog::SetComponentLogLevel(const std::vector<CVariant>& components)
{
  m_componentLogLevels = 0;
  for (const auto& component : components)
  {
    if (!component.isInteger())
      continue;

    m_componentLogLevels |= static_cast<uint32_t>(component.asInteger());
  }
}

void CLog::FormatLineBreaks(std::string& message) const
{
  // fixup newline alignment, number of spaces should equal prefix length
  StringUtils::Replace(message, "\n", "\n                                                   ");
}
