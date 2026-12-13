/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *  See LICENSES/README.md for more information.
 */

/*!
 * @file StereoscopicsManager.cpp
 * @brief This class acts as container for stereoscopic related functions
 */

#include "StereoscopicsManager.h"

#include "GUIComponent.h"
#include "GUIUserMessages.h"
#include "ServiceBroker.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "cores/DataCacheCore.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "dialogs/GUIDialogSelect.h"
#include "guilib/GUIWindowManager.h"
#include "input/actions/Action.h"
#include "input/actions/ActionIDs.h"
#include "messaging/ApplicationMessenger.h"
#include "rendering/RenderSystem.h"
#include "resources/LocalizeStrings.h"
#include "resources/ResourcesComponent.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingsManager.h"
#include "utils/AMLUtils.h"
#include "utils/RegExp.h"
#include "utils/StringUtils.h"
#include "utils/Variant.h"
#include "utils/log.h"
#include "windowing/WinSystem.h"
#if defined(HAS_LIBAMCODEC)
#include "windowing/amlogic/DisplayState.h"
#include "windowing/amlogic/OutputWorker.h"
#endif

#include <memory>
#include <stdlib.h>
#include <utility>

namespace
{
//! the reason the stereo mode setting is written on this thread, for the settings callback
//! (ApplyStereoMode); unset: a user change (actions, the settings page, JSON-RPC)
thread_local const char* t_stereoWhy = nullptr;

class CStereoWhy
{
public:
  explicit CStereoWhy(const char* why) : m_previous(std::exchange(t_stereoWhy, why)) {}
  ~CStereoWhy() { t_stereoWhy = m_previous; }
  CStereoWhy(const CStereoWhy&) = delete;
  CStereoWhy& operator=(const CStereoWhy&) = delete;

private:
  const char* m_previous;
};

//! set while the system writes the setting (startup, a playback stop): no trigger, so a late
//! stop cannot reach the next file
thread_local bool t_systemStereoSet = false;

class CSystemStereoSet
{
public:
  explicit CSystemStereoSet(const char* why)
    : m_why(why), m_previous(std::exchange(t_systemStereoSet, true))
  {
  }
  ~CSystemStereoSet() { t_systemStereoSet = m_previous; }
  CSystemStereoSet(const CSystemStereoSet&) = delete;
  CSystemStereoSet& operator=(const CSystemStereoSet&) = delete;

private:
  CStereoWhy m_why;
  bool m_previous;
};
} // namespace

struct StereoModeMap
{
  const char* name;
  RenderStereoMode mode;
};

static const struct StereoModeMap VideoModeToGuiModeMap[] = {
    {"mono", RenderStereoMode::OFF},
    {"left_right", RenderStereoMode::SPLIT_VERTICAL},
    {"right_left", RenderStereoMode::SPLIT_VERTICAL},
    {"top_bottom", RenderStereoMode::SPLIT_HORIZONTAL},
    {"bottom_top", RenderStereoMode::SPLIT_HORIZONTAL},
    {"checkerboard_rl", RenderStereoMode::CHECKERBOARD},
    {"checkerboard_lr", RenderStereoMode::CHECKERBOARD},
    {"row_interleaved_rl", RenderStereoMode::INTERLACED},
    {"row_interleaved_lr", RenderStereoMode::INTERLACED},
    {"col_interleaved_rl", RenderStereoMode::OFF}, // unsupported
    {"col_interleaved_lr", RenderStereoMode::OFF}, // unsupported
    {"anaglyph_cyan_red", RenderStereoMode::ANAGLYPH_RED_CYAN},
    {"anaglyph_green_magenta", RenderStereoMode::ANAGLYPH_GREEN_MAGENTA},
    {"anaglyph_yellow_blue", RenderStereoMode::ANAGLYPH_YELLOW_BLUE},
    {"block_lr", RenderStereoMode::HARDWAREBASED},
    {"block_rl", RenderStereoMode::HARDWAREBASED},
    {}};

static const struct StereoModeMap StringToGuiModeMap[] = {
    {"off", RenderStereoMode::OFF},
    {"split_vertical", RenderStereoMode::SPLIT_VERTICAL},
    {"side_by_side", RenderStereoMode::SPLIT_VERTICAL}, // alias
    {"sbs", RenderStereoMode::SPLIT_VERTICAL}, // alias
    {"split_horizontal", RenderStereoMode::SPLIT_HORIZONTAL},
    {"over_under", RenderStereoMode::SPLIT_HORIZONTAL}, // alias
    {"tab", RenderStereoMode::SPLIT_HORIZONTAL}, // alias
    {"row_interleaved", RenderStereoMode::INTERLACED},
    {"interlaced", RenderStereoMode::INTERLACED}, // alias
    {"checkerboard", RenderStereoMode::CHECKERBOARD},
    {"anaglyph_cyan_red", RenderStereoMode::ANAGLYPH_RED_CYAN},
    {"anaglyph_green_magenta", RenderStereoMode::ANAGLYPH_GREEN_MAGENTA},
    {"anaglyph_yellow_blue", RenderStereoMode::ANAGLYPH_YELLOW_BLUE},
    {"hardware_based", RenderStereoMode::HARDWAREBASED},
    {"monoscopic", RenderStereoMode::MONO},
    {}};

CStereoscopicsManager::CStereoscopicsManager()
  : m_settings(CServiceBroker::GetSettingsComponent()->GetSettings())
{
  m_stereoModeSetByUser = RenderStereoMode::UNDEFINED;
  m_lastStereoModeSetByUser = RenderStereoMode::UNDEFINED;

  //! @todo Move this to Initialize() to avoid potential problems in ctor
  m_settings->GetSettingsManager()->RegisterCallback(
      this, {CSettings::SETTING_VIDEOSCREEN_STEREOSCOPICMODE});
}

CStereoscopicsManager::~CStereoscopicsManager(void)
{
  m_settings->GetSettingsManager()->UnregisterCallback(this);
}

void CStereoscopicsManager::Initialize()
{
  // turn off stereo mode on XBMC startup
  CSystemStereoSet system("3D init");
  SetStereoMode(RenderStereoMode::OFF);
}

RenderStereoMode CStereoscopicsManager::GetStereoMode(void) const
{
  return static_cast<RenderStereoMode>(
      m_settings->GetInt(CSettings::SETTING_VIDEOSCREEN_STEREOSCOPICMODE));
}

void CStereoscopicsManager::SetStereoModeByUser(const RenderStereoMode mode)
{
  // only update last user mode if desired mode is different from current
  if (mode != m_stereoModeSetByUser)
    m_lastStereoModeSetByUser = m_stereoModeSetByUser;

  m_stereoModeSetByUser = mode;
  CStereoWhy why("user 3D");
  const RenderStereoMode before = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();
  SetStereoMode(mode);
#if defined(HAS_LIBAMCODEC)
  // GC unchanged: ApplyStereoMode did not publish, so the user mode is published here
  if (CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode() == before)
    DISPLAYSTATE::PublishDecideInputsMidPlay("user 3D");
#endif
}

void CStereoscopicsManager::SetStereoMode(const RenderStereoMode mode)
{
  RenderStereoMode currentMode = GetStereoMode();
  RenderStereoMode applyMode = mode;

  // resolve automatic mode before applying
  if (mode == RenderStereoMode::AUTO)
    applyMode = GetStereoModeOfPlayingVideo();

  if (applyMode != currentMode && applyMode >= RenderStereoMode::OFF)
  {
    if (CServiceBroker::GetRenderSystem()->SupportsStereo(applyMode))
      m_settings->SetInt(CSettings::SETTING_VIDEOSCREEN_STEREOSCOPICMODE,
                         static_cast<int>(applyMode));
  }
}

RenderStereoMode CStereoscopicsManager::GetNextSupportedStereoMode(
    const RenderStereoMode currentMode, int step) const
{
  RenderStereoMode mode = currentMode;

  do
  {
    mode = static_cast<RenderStereoMode>((static_cast<int>(mode) + step) %
                                         static_cast<int>(RenderStereoMode::COUNT));

    if (CServiceBroker::GetRenderSystem()->SupportsStereo(mode))
      break;
  } while (mode != currentMode);

  return mode;
}

std::string CStereoscopicsManager::DetectStereoModeByString(const std::string &needle) const
{
  return DetectStereoModeByPath(needle);
}

std::string CStereoscopicsManager::DetectStereoModeByPath(const std::string& needle)
{
  std::string stereoMode;
  const std::string& searchString(needle);
  CRegExp re(true);

  if (!re.RegComp(CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_stereoscopicregex_3d.c_str()))
  {
    CLog::Log(
        LOGERROR, "{}: Invalid RegExp for matching 3d content:'{}'", __FUNCTION__,
        CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_stereoscopicregex_3d);
    return stereoMode;
  }

  if (re.RegFind(searchString) == -1)
    return stereoMode;    // no match found for 3d content, assume mono mode

  if (!re.RegComp(CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_stereoscopicregex_sbs.c_str()))
  {
    CLog::Log(
        LOGERROR, "{}: Invalid RegExp for matching 3d SBS content:'{}'", __FUNCTION__,
        CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_stereoscopicregex_sbs);
    return stereoMode;
  }

  if (re.RegFind(searchString) > -1)
  {
    stereoMode = "left_right";
    return stereoMode;
  }

  if (!re.RegComp(CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_stereoscopicregex_tab.c_str()))
  {
    CLog::Log(
        LOGERROR, "{}: Invalid RegExp for matching 3d TAB content:'{}'", __FUNCTION__,
        CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_stereoscopicregex_tab);
    return stereoMode;
  }

  if (re.RegFind(searchString) > -1)
    stereoMode = "top_bottom";

  return stereoMode;
}

RenderStereoMode CStereoscopicsManager::GetStereoModeByUserChoice() const
{
  RenderStereoMode mode = GetStereoMode();

  // if no stereo mode is set already, suggest mode of current video by preselecting it
  if (mode == RenderStereoMode::OFF)
    mode = GetStereoModeOfPlayingVideo();

  CGUIDialogSelect* pDlgSelect = CServiceBroker::GetGUI()->GetWindowManager().GetWindow<CGUIDialogSelect>(WINDOW_DIALOG_SELECT);
  pDlgSelect->Reset();

  // "Select stereoscopic 3D mode"
  pDlgSelect->SetHeading(
      CVariant{CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36528)});

  // prepare selectable stereo modes
  std::vector<RenderStereoMode> selectableModes;
  for (int i = static_cast<int>(RenderStereoMode::OFF);
       i < static_cast<int>(RenderStereoMode::COUNT); ++i)
  {
    RenderStereoMode selectableMode = static_cast<RenderStereoMode>(i);
    if (CServiceBroker::GetRenderSystem()->SupportsStereo(selectableMode))
    {
      selectableModes.push_back(selectableMode);
      const std::string label = GetLabelForStereoMode(static_cast<RenderStereoMode>(i));
      pDlgSelect->Add(label);
      if (mode == selectableMode)
        pDlgSelect->SetSelected(label);
    }

    // inject AUTO pseudo mode after OFF
    if (i == static_cast<int>(RenderStereoMode::OFF))
    {
      selectableModes.push_back(RenderStereoMode::AUTO);
      pDlgSelect->Add(GetLabelForStereoMode(RenderStereoMode::AUTO));
    }
  }

  pDlgSelect->Open();

  int iItem = pDlgSelect->GetSelectedItem();
  if (iItem > -1 && pDlgSelect->IsConfirmed())
    mode = selectableModes[iItem];
  else
    mode = GetStereoMode();

  return mode;
}

RenderStereoMode CStereoscopicsManager::GetStereoModeOfPlayingVideo(void) const
{
  RenderStereoMode mode = RenderStereoMode::OFF;
  std::string playerMode = GetVideoStereoMode();

  if (!playerMode.empty())
  {
    auto convertedMode = ConvertVideoToGuiStereoMode(playerMode);
    if (convertedMode != RenderStereoMode::UNDEFINED)
      mode = convertedMode;
  }

  CLog::Log(LOGDEBUG, "StereoscopicsManager: autodetected stereo mode for movie mode {} is: {}",
            playerMode, ConvertGuiStereoModeToString(mode));
  return mode;
}

std::string CStereoscopicsManager::GetLabelForStereoMode(const RenderStereoMode mode) const
{
  int msgId;
  switch(mode) {
    case RenderStereoMode::AUTO:
      msgId = 36532;
      break;
    case RenderStereoMode::ANAGLYPH_YELLOW_BLUE:
      msgId = 36510;
      break;
    case RenderStereoMode::INTERLACED:
      msgId = 36507;
      break;
    case RenderStereoMode::CHECKERBOARD:
      msgId = 36511;
      break;
    case RenderStereoMode::HARDWAREBASED:
      msgId = 36508;
      break;
    case RenderStereoMode::MONO:
      msgId = 36509;
      break;
    default:
      msgId = 36502 + static_cast<int>(mode);
  }

  return CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(msgId);
}

RenderStereoMode CStereoscopicsManager::GetPreferredPlaybackMode(void) const
{
  const RenderStereoMode preferred{static_cast<RenderStereoMode>(
      m_settings->GetInt(CSettings::SETTING_VIDEOSCREEN_PREFEREDSTEREOSCOPICMODE))};

  if (preferred != RenderStereoMode::AUTO &&
      !CServiceBroker::GetRenderSystem()->SupportsStereo(preferred))
    return RenderStereoMode::AUTO;

  return preferred;
}

RenderStereoMode StereoVideoModeToGuiMode(const std::string& mode,
                                          const std::function<bool(RenderStereoMode)>& supports,
                                          bool* present)
{
  if (present)
    *present = false;
  size_t i = 0;
  while (VideoModeToGuiModeMap[i].name)
  {
    if (mode == VideoModeToGuiModeMap[i].name)
    {
      if (present)
        *present = true;
      if (supports(VideoModeToGuiModeMap[i].mode))
        return VideoModeToGuiModeMap[i].mode;
    }
    ++i;
  }
  return RenderStereoMode::UNDEFINED;
}

RenderStereoMode CStereoscopicsManager::ConvertVideoToGuiStereoMode(const std::string& mode)
{
  return StereoVideoModeToGuiMode(mode, [](RenderStereoMode m)
                                  { return CServiceBroker::GetRenderSystem()->SupportsStereo(m); });
}

RenderStereoMode CStereoscopicsManager::ConvertStringToGuiStereoMode(const std::string& mode)
{
  size_t i = 0;
  while (StringToGuiModeMap[i].name)
  {
    if (mode == StringToGuiModeMap[i].name)
      return StringToGuiModeMap[i].mode;
    ++i;
  }
  return ConvertVideoToGuiStereoMode(mode);
}

const char* CStereoscopicsManager::ConvertGuiStereoModeToString(const RenderStereoMode mode)
{
  size_t i = 0;
  while (StringToGuiModeMap[i].name)
  {
    if (StringToGuiModeMap[i].mode == mode)
      return StringToGuiModeMap[i].name;
    ++i;
  }
  return "";
}

std::string CStereoscopicsManager::NormalizeStereoMode(const std::string& mode)
{
  if (!mode.empty() && mode != "mono")
  {
    auto guiMode = ConvertStringToGuiStereoMode(mode);

    if (guiMode != RenderStereoMode::UNDEFINED)
      return ConvertGuiStereoModeToString((RenderStereoMode)guiMode);
    else
      return mode;
  }

  return "mono";
}

CAction CStereoscopicsManager::ConvertActionCommandToAction(const std::string &command, const std::string &parameter)
{
  std::string cmd = command;
  std::string para = parameter;
  StringUtils::ToLower(cmd);
  StringUtils::ToLower(para);
  if (cmd == "setstereomode")
  {
    int actionId = -1;
    if (para == "next")
      actionId = ACTION_STEREOMODE_NEXT;
    else if (para == "previous")
      actionId = ACTION_STEREOMODE_PREVIOUS;
    else if (para == "toggle")
      actionId = ACTION_STEREOMODE_TOGGLE;
    else if (para == "select")
      actionId = ACTION_STEREOMODE_SELECT;
    else if (para == "tomono")
      actionId = ACTION_STEREOMODE_TOMONO;

    // already have a valid actionID return it
    if (actionId > -1)
      return CAction(actionId);

    // still no valid action ID, check if parameter is a supported stereomode
    if (ConvertStringToGuiStereoMode(para) != RenderStereoMode::UNDEFINED)
      return CAction(ACTION_STEREOMODE_SET, para);
  }
  return CAction(ACTION_NONE);
}

void CStereoscopicsManager::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  if (setting == NULL)
    return;

  const std::string &settingId = setting->GetId();

  if (settingId == CSettings::SETTING_VIDEOSCREEN_STEREOSCOPICMODE)
  {
    RenderStereoMode mode = GetStereoMode();
    CLog::Log(LOGDEBUG, "StereoscopicsManager: stereo mode setting changed to {}",
              ConvertGuiStereoModeToString(mode));
    ApplyStereoMode(mode);
  }
}

bool CStereoscopicsManager::OnMessage(CGUIMessage &message)
{
  switch (message.GetMessage())
  {
  case GUI_MSG_PLAYBACK_ENDED:
  case GUI_MSG_PLAYBACK_STOPPED:
  case GUI_MSG_PLAYLISTPLAYER_STOPPED:
    OnPlaybackStopped();
    break;
  }

  return false;
}

bool CStereoscopicsManager::OnAction(const CAction &action)
{
  RenderStereoMode mode = GetStereoMode();

  if (action.GetID() == ACTION_STEREOMODE_NEXT)
  {
    SetStereoModeByUser(GetNextSupportedStereoMode(mode));
    return true;
  }
  else if (action.GetID() == ACTION_STEREOMODE_PREVIOUS)
  {
    SetStereoModeByUser(
        GetNextSupportedStereoMode(mode, static_cast<int>(RenderStereoMode::COUNT) - 1));
    return true;
  }
  else if (action.GetID() == ACTION_STEREOMODE_TOGGLE)
  {
    if (mode == RenderStereoMode::OFF)
    {
      RenderStereoMode targetMode = GetPreferredPlaybackMode();

      // if user selected a specific mode before, make sure to
      // switch back into that mode on toggle.
      if (m_stereoModeSetByUser != RenderStereoMode::UNDEFINED)
      {
        // if user mode is set to OFF, he manually turned it off before. In this case use the last user applied mode
        if (m_stereoModeSetByUser != RenderStereoMode::OFF)
          targetMode = m_stereoModeSetByUser;
        else if (m_lastStereoModeSetByUser != RenderStereoMode::UNDEFINED &&
                 m_lastStereoModeSetByUser != RenderStereoMode::OFF)
          targetMode = m_lastStereoModeSetByUser;
      }

      SetStereoModeByUser(targetMode);
    }
    else
    {
      SetStereoModeByUser(RenderStereoMode::OFF);
    }
    return true;
  }
  else if (action.GetID() == ACTION_STEREOMODE_SELECT)
  {
    SetStereoModeByUser(GetStereoModeByUserChoice());
    return true;
  }
  else if (action.GetID() == ACTION_STEREOMODE_TOMONO)
  {
    if (mode == RenderStereoMode::MONO)
    {
      RenderStereoMode targetMode = GetPreferredPlaybackMode();

      // if we have an old userdefined stereomode, use that one as toggle target
      if (m_stereoModeSetByUser != RenderStereoMode::UNDEFINED)
      {
        // if user mode is set to OFF, he manually turned it off before. In this case use the last user applied mode
        if (m_stereoModeSetByUser != RenderStereoMode::OFF && m_stereoModeSetByUser != mode)
          targetMode = m_stereoModeSetByUser;
        else if (m_lastStereoModeSetByUser != RenderStereoMode::UNDEFINED &&
                 m_lastStereoModeSetByUser != RenderStereoMode::OFF &&
                 m_lastStereoModeSetByUser != mode)
          targetMode = m_lastStereoModeSetByUser;
      }

      SetStereoModeByUser(targetMode);
    }
    else
    {
      SetStereoModeByUser(RenderStereoMode::MONO);
    }
    return true;
  }
  else if (action.GetID() == ACTION_STEREOMODE_SET)
  {
    auto stereoMode = ConvertStringToGuiStereoMode(action.GetName());
    if (stereoMode != RenderStereoMode::UNDEFINED)
      SetStereoModeByUser(stereoMode);
    return true;
  }

  return false;
}

void CStereoscopicsManager::Notify()
{
  CLog::Log(LOGDEBUG, "CStereoscopicsManager::Notify: TriggerUpdateResolution");
  auto& components = CServiceBroker::GetAppComponents();
  const auto appPlayer = components.GetComponent<CApplicationPlayer>();
  appPlayer->TriggerUpdateResolution();
}

void CStereoscopicsManager::PostNotify(const char* why)
{
  struct Callback
  {
    KODI::MESSAGING::ThreadMessageCallback message;
    unsigned int epoch;
    const char* why;
  };
  auto* callback = new Callback{{}, m_playbackEpoch.load(), why};
  callback->message.userptr = callback;
  callback->message.callback = [](void* data)
  {
    std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
#if defined(HAS_LIBAMCODEC)
    DISPLAYSTATE::PublishDecideInputsMidPlay(callback->why);
#endif
    CStereoscopicsManager& self = CServiceBroker::GetGUI()->GetStereoscopicsManager();
    const auto appPlayer = CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();
    // a stop dispatched before this callback ended the file the change was made for
    if (self.m_playbackEpoch.load() == callback->epoch && appPlayer && appPlayer->IsPlaying())
      self.Notify();
    else
      CLog::Log(LOGDEBUG, "CStereoscopicsManager::Notify: dropped, playback stopped since ({})",
                callback->why);
  };
  CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, -1, -1, &callback->message);
}

void CStereoscopicsManager::ApplyStereoMode(const RenderStereoMode mode, bool notify)
{
  RenderStereoMode currentMode = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();
  CLog::Log(LOGDEBUG,
            "StereoscopicsManager::ApplyStereoMode: trying to apply stereo mode. Current: {} | "
            "Target: {}",
            ConvertGuiStereoModeToString(currentMode), ConvertGuiStereoModeToString(mode));
  if (currentMode != mode)
  {
    CServiceBroker::GetWinSystem()->GetGfxContext().SetStereoMode(mode);
    CLog::Log(LOGDEBUG, "StereoscopicsManager: stereo mode changed to {}",
              ConvertGuiStereoModeToString(mode));
    const char* why = t_stereoWhy ? t_stereoWhy : "user 3D";
    {
      const auto& components = CServiceBroker::GetAppComponents();
      const auto appPlayer = components.GetComponent<CApplicationPlayer>();
      const bool playing = appPlayer && appPlayer->IsPlaying();
      // trigger W only for a 3D sink: W does a full mode set on any stereo change
      const bool trigger = playing && !t_systemStereoSet && aml_display_support_3d();
      const auto messenger = CServiceBroker::GetAppMessenger();
      const bool onMain = messenger && messenger->IsProcessThread();
#if defined(HAS_LIBAMCODEC)
      // after GC's set: the published inputs carry the mode just applied. Off main the
      // publish waits for main's tick, so a trigger is posted to main to publish first
      if (!trigger || onMain)
        DISPLAYSTATE::PublishDecideInputsMidPlay(why);
#endif
      if (appPlayer && !playing)
      {
        const RESOLUTION_INFO curInfo =
            CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();
        const bool is3D = (mode != RenderStereoMode::OFF && mode != RenderStereoMode::MONO);
        RESOLUTION res = CResolutionUtils::ChooseBestResolution(
            curInfo.fRefreshRate, curInfo.iScreenWidth, curInfo.iScreenHeight, is3D);
#if defined(HAS_LIBAMCODEC)
        OUTPUT::CRequestOrigin requestOrigin("user-pick");
#endif
        CServiceBroker::GetWinSystem()->GetGfxContext().SetVideoResolution(res, true);
      }
      else if (trigger && onMain)
        Notify();
      else if (trigger && messenger)
        PostNotify(why);
    }

    if (notify)
      CGUIDialogKaiToast::QueueNotification(
          CGUIDialogKaiToast::Info,
          CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36501),
          GetLabelForStereoMode(mode));
  }
}

std::string CStereoscopicsManager::GetVideoStereoMode() const
{
  std::string playerMode;

  const auto& components = CServiceBroker::GetAppComponents();
  const auto appPlayer = components.GetComponent<CApplicationPlayer>();
  if (appPlayer->IsPlaying())
    playerMode = CServiceBroker::GetDataCacheCore().GetVideoStereoMode();

  return playerMode;
}

bool CStereoscopicsManager::IsVideoStereoscopic() const
{
  std::string mode = GetVideoStereoMode();
  return !mode.empty() && mode != "mono";
}

void CStereoscopicsManager::OnStreamChange()
{
  STEREOSCOPIC_PLAYBACK_MODE playbackMode = static_cast<STEREOSCOPIC_PLAYBACK_MODE>(m_settings->GetInt(CSettings::SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE));
  RenderStereoMode mode = GetStereoMode();
  CStereoWhy why("3D stream");

  // early return if playback mode should be ignored and we're in no stereoscopic mode right now
  if ((playbackMode == STEREOSCOPIC_PLAYBACK_MODE_IGNORE && mode == RenderStereoMode::OFF) ||
      !aml_display_support_3d())
    return;

  if (!CStereoscopicsManager::IsVideoStereoscopic())
  {
    // exit stereo mode if started item is not stereoscopic
    // and if user prefers to stop 3D playback when movie is finished
    if (mode != RenderStereoMode::OFF &&
        m_settings->GetBool(CSettings::SETTING_VIDEOPLAYER_QUITSTEREOMODEONSTOP))
      SetStereoMode(RenderStereoMode::OFF);
    return;
  }

  if (playbackMode != STEREOSCOPIC_PLAYBACK_MODE_IGNORE &&
      !CServiceBroker::GetRenderSystem()->SupportsStereo(mode))
  {
    SetStereoMode(RenderStereoMode::OFF);
    mode = RenderStereoMode::OFF;
  }

  // if we're not in stereomode yet, restore previously selected stereo mode in case it was user selected
  if (m_stereoModeSetByUser != RenderStereoMode::UNDEFINED)
  {
    SetStereoMode(m_stereoModeSetByUser);
    return;
  }

  RenderStereoMode preferred = GetPreferredPlaybackMode();
  RenderStereoMode playing = GetStereoModeOfPlayingVideo();

  if (mode != RenderStereoMode::OFF)
  {
    // don't change mode if user selected to not exit stereomode on playback stop
    // users selecting this option usually have to manually switch their TV into 3D mode
    // and would be annoyed by having to switch TV modes when next movies comes up
    // @todo probably add a new setting for just this behavior
    if (m_settings->GetBool(CSettings::SETTING_VIDEOPLAYER_QUITSTEREOMODEONSTOP) == false)
      return;

    // only change to new stereo mode if not yet in preferred stereo mode
    if (mode == preferred || (preferred == RenderStereoMode::AUTO && mode == playing))
      return;
  }

  switch (playbackMode)
  {
  case STEREOSCOPIC_PLAYBACK_MODE_ASK: // Ask
    {
      // bluray #15 B3: a held start waits for the answer (published before the pause)
      m_askOpen = true;
      CServiceBroker::GetAppMessenger()->SendMsg(TMSG_MEDIA_PAUSE);

      CGUIDialogSelect* pDlgSelect = CServiceBroker::GetGUI()->GetWindowManager().GetWindow<CGUIDialogSelect>(WINDOW_DIALOG_SELECT);
      pDlgSelect->Reset();
      pDlgSelect->SetHeading(
          CVariant{CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36527)});

      int idx_playing   = -1;

      // add choices
      int idx_preferred = pDlgSelect->Add(
          CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36524) // preferred
          + " (" + GetLabelForStereoMode(preferred) + ")");

      int idx_mono = pDlgSelect->Add(GetLabelForStereoMode(RenderStereoMode::MONO)); // mono / 2d

      if (playing != RenderStereoMode::OFF && playing != preferred &&
          preferred != RenderStereoMode::AUTO &&
          CServiceBroker::GetRenderSystem()->SupportsStereo(playing)) // same as movie
        idx_playing = pDlgSelect->Add(
            CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36532) + " (" +
            GetLabelForStereoMode(playing) + ")");

      int idx_select =
          pDlgSelect->Add(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(
              36531)); // other / select

      pDlgSelect->Open();

      if (pDlgSelect->IsConfirmed())
      {
        int iItem = pDlgSelect->GetSelectedItem();
        if      (iItem == idx_preferred) mode = preferred;
        else if (iItem == idx_mono)
          mode = RenderStereoMode::MONO;
        else if (iItem == idx_playing)
          mode = RenderStereoMode::AUTO;
        else if (iItem == idx_select)    mode = GetStereoModeByUserChoice();

        SetStereoModeByUser(mode);
      }
      else
        ++m_askDeclines;
      // after the choice's trigger: a decision pass in between already sees the user's mode
      m_askOpen = false;

      CServiceBroker::GetAppMessenger()->SendMsg(TMSG_MEDIA_UNPAUSE);
    }
    break;
  case STEREOSCOPIC_PLAYBACK_MODE_PREFERRED: // Stereoscopic
    SetStereoMode(preferred);
    break;
  case 2: // Mono
    SetStereoMode(RenderStereoMode::MONO);
    break;
  default:
    break;
  }
}

void CStereoscopicsManager::OnPlaybackStopped(void)
{
  ++m_playbackEpoch;
  RenderStereoMode mode = GetStereoMode();

  // reset user modes on playback end to start over new on next playback and not end up in a probably unwanted mode
  // (before the set below, so its publish carries the reset user mode)
  if (m_stereoModeSetByUser != RenderStereoMode::OFF)
    m_lastStereoModeSetByUser = m_stereoModeSetByUser;

  m_stereoModeSetByUser = RenderStereoMode::UNDEFINED;

  if (m_settings->GetBool(CSettings::SETTING_VIDEOPLAYER_QUITSTEREOMODEONSTOP) &&
      mode != RenderStereoMode::OFF)
  {
    CSystemStereoSet system("3D stop");
    SetStereoMode(RenderStereoMode::OFF);
  }
}
