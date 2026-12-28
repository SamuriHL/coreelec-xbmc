/*
 *  Copyright (C) 2013-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DisplaySettings.h"

#include "ServiceBroker.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "cores/VideoPlayer/VideoRenderers/ColorManager.h"
#include "dialogs/GUIDialogBusy.h"
#include "dialogs/GUIDialogFileBrowser.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "filesystem/File.h"
#include "guilib/GUIComponent.h"
#include "guilib/StereoscopicsManager.h"
#include "messaging/ApplicationMessenger.h"
#include "messaging/helpers/DialogHelper.h"
#include "rendering/RenderSystem.h"
#include "resources/LocalizeStrings.h"
#include "resources/ResourcesComponent.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingDefinitions.h"
#include "storage/MediaManager.h"
#include "threads/Event.h"
#include "utils/AMLUtils.h"
#include "utils/StringUtils.h"
#include "utils/Variant.h"
#include "utils/XMLUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"
#if defined(HAS_LIBAMCODEC)
#include "utils/XTimeUtils.h"
#include "windowing/amlogic/DisplayState.h"
#include "windowing/amlogic/OutputWorker.h"
#include "windowing/amlogic/ThreadRole.h"
#include "windowing/amlogic/WinSystemAmlogic.h"
#else
#define MAINCOUPLING_ACCESSOR(what) static_cast<void>(0)
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <float.h>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <sys/mount.h>
#include <sys/statfs.h>
#include <utility>
#include <vector>

#ifdef TARGET_WINDOWS
#include "rendering/dx/DeviceResources.h"
#endif

using namespace KODI::MESSAGING;

using KODI::MESSAGING::HELPERS::DialogResponse;

namespace
{
// 0.1 second increments
constexpr int MAX_REFRESH_CHANGE_DELAY = 200;

const RESOLUTION_INFO EmptyResolution;
RESOLUTION_INFO EmptyModifiableResolution;

float square_error(float x, float y)
{
  float yonx = (x > 0) ? y / x : 0;
  float xony = (y > 0) ? x / y : 0;
  return std::max(yonx, xony);
}

std::string ModeFlagsToString(unsigned int flags, bool identifier)
{
  std::string res;
  if(flags & D3DPRESENTFLAG_INTERLACED)
    res += "i";
  else
    res += "p";

  if((flags & (D3DPRESENTFLAG_MODE3DSBS | D3DPRESENTFLAG_MODE3DTB | D3DPRESENTFLAG_MODE3DFP)) != 0)
  {
    if(flags & D3DPRESENTFLAG_MODE3DSBS)
    {
      if(!identifier)
        res += " ";
      res += "sbs";
    }
    if(flags & D3DPRESENTFLAG_MODE3DTB)
    {
      if(!identifier)
        res += " ";
      res += "tab";
    }
    if(flags & D3DPRESENTFLAG_MODE3DFP)
    {
      if(!identifier)
        res += " ";
      res += "frp";
    }
  }
  else
  {
    if(!identifier)
      res += " ";
    if(identifier)
    res += "std";
  }

  return res;
}

// True when this mode is uncalibrated. Only works for live modes; dead or stale modes are
// considered non-default always.
bool IsDefaultCalibration(const RESOLUTION_INFO& info)
{
  return info.Overscan.left == 0 && info.Overscan.top == 0 && info.Overscan.right == info.iWidth &&
         info.Overscan.bottom == info.iHeight && info.iSubtitles == info.iHeight &&
         info.fPixelRatio == 1.0f;
}

#if defined(HAS_LIBAMCODEC)
// screenmode changes on this thread's stack
thread_local int s_screenModeDepth = 0;

struct CScreenModeScope
{
  CScreenModeScope() { ++s_screenModeDepth; }
  ~CScreenModeScope() { --s_screenModeDepth; }
};

// display #11 (12-12): fn on main, at its next message pump (posted from any thread, main too)
bool PostToMain(std::function<void()> fn)
{
  const auto messenger = CServiceBroker::GetAppMessenger();
  if (!messenger)
    return false;
  struct SCallback
  {
    KODI::MESSAGING::ThreadMessageCallback message;
    std::function<void()> fn;
  };
  auto* callback = new SCallback{{}, std::move(fn)};
  callback->message.userptr = callback;
  callback->message.callback = [](void* data)
  {
    std::unique_ptr<SCallback> owned(static_cast<SCallback*>(data));
    owned->fn();
  };
  messenger->PostMsg(TMSG_CALLBACK, -1, -1, &callback->message);
  return true;
}
#endif

// main's own mode sets that failed so far (0 where none are counted)
uint64_t FailedModeSets()
{
#if defined(HAS_LIBAMCODEC)
  const auto* winSystem = dynamic_cast<const CWinSystemAmlogic*>(CServiceBroker::GetWinSystem());
  return winSystem ? winSystem->FailedSets() : 0;
#else
  return 0;
#endif
}
} // unnamed namespace

// resolution.ini is the KERNEL BOOT mode hint, so it has to carry the resolution the
// GUI should come up in - never the transient mode an adjust-refresh playback switched
// us to. Persisting the latter is self-reinforcing: boot at the movie's 24Hz, RES_DESKTOP
// then resolves from the live kernel mode, and the desktop is stuck at 24Hz from then on.
//
// The `save` flag cannot discriminate, because the settings page and playback BOTH reach
// SetCurrentResolution() with save=false. videoscreen.screenmode can: the settings page
// writes it before we get here (OnSettingChanged, SETTING_VIDEOSCREEN_SCREENMODE), and
// playback never touches it. So resolve the hint from that setting rather than from
// whatever mode we happen to be switching into.
static RESOLUTION_INFO boot_hint_resolution(const CDisplaySettings& displaySettings)
{
  RESOLUTION res = displaySettings.GetDisplayResolution();
  if (res <= RES_INVALID || res == RES_WINDOW)
    res = RES_DESKTOP;

  // Before the resolution list is populated this is empty, and write_resolution_ini()
  // declines to write an empty strId - which is what we want that early, rather than a
  // guess.
  return displaySettings.GetResolutionInfo(res);
}

static bool write_resolution_ini(RESOLUTION_INFO res)
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  struct statfs fsInfo;
  std::string aml_res_path = "/flash";
  std::string aml_res_file = "resolution.ini";
  std::string fmt_attr = ",";
  std::string force_cs[] = { "rgb", "420", "422", "444" };
  std::string limit_cd[] = { "8bit", "10bit", "12bit", "16bit" };
  auto result = statfs(aml_res_path.c_str(), &fsInfo);

  if (!result && fsInfo.f_flags & MS_RDONLY)
    result = mount(NULL, aml_res_path.c_str(), NULL, MS_NOATIME | MS_REMOUNT, NULL);

  if (!result && !res.strId.empty() && !StringUtils::EqualsNoCase(res.strId, "dummy_l"))
  {
    std::ofstream ofs(aml_res_path + "/" + aml_res_file, std::ofstream::out);
    ofs << "# WARNING DO NOT MODIFY THIS FILE! ALL CHANGES WILL BE LOST!\n";
    ofs << "kernel_hdmimode=" << res.strId.c_str() << "\n";
    ofs << "frac_rate_policy=" << std::to_string((res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1).c_str() << "\n";
    ofs << "hdmitx=";
    if (settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS) > 0)
      fmt_attr += std::string(force_cs[settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS) - 1] + ",").c_str();
    if (settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD) > 0)
      fmt_attr += limit_cd[settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD) - 1].c_str();
    ofs << fmt_attr.c_str() << "\n";
    ofs.close();
    CLog::Log(LOGDEBUG, "CDisplaySettings: Amlogic resolution got saved to {}/{}", aml_res_path.c_str(), aml_res_file.c_str());
  }

  if (!result && fsInfo.f_flags & MS_RDONLY)
    mount(NULL, aml_res_path.c_str(), NULL, MS_RDONLY | MS_NOATIME | MS_REMOUNT, NULL);

  return true;
}

CDisplaySettings::CDisplaySettings()
{
  m_resolutions.resize(RES_CUSTOM);
}

CDisplaySettings::~CDisplaySettings() = default;

CDisplaySettings& CDisplaySettings::GetInstance()
{
  static CDisplaySettings sDisplaySettings;
  return sDisplaySettings;
}

bool CDisplaySettings::Load(const TiXmlNode *settings)
{
  std::unique_lock lock(m_critical);
  m_calibrations.clear();

  if (!settings)
    return false;

  const TiXmlElement *pElement = settings->FirstChildElement("resolutions");
  if (!pElement)
  {
    CLog::Log(LOGERROR, "CDisplaySettings: settings file doesn't contain <resolutions>");
    return false;
  }

  const TiXmlElement *pResolution = pElement->FirstChildElement("resolution");
  while (pResolution)
  {
    // get the data for this calibration
    RESOLUTION_INFO cal;

    XMLUtils::GetString(pResolution, "description", cal.strMode);
    XMLUtils::GetInt(pResolution, "subtitles", cal.iSubtitles);
    XMLUtils::GetFloat(pResolution, "pixelratio", cal.fPixelRatio);
#ifdef HAVE_X11
    XMLUtils::GetFloat(pResolution, "refreshrate", cal.fRefreshRate);
    XMLUtils::GetString(pResolution, "output", cal.strOutput);
    XMLUtils::GetString(pResolution, "xrandrid", cal.strId);
#endif

    const TiXmlElement *pOverscan = pResolution->FirstChildElement("overscan");
    if (pOverscan)
    {
      XMLUtils::GetInt(pOverscan, "left", cal.Overscan.left);
      XMLUtils::GetInt(pOverscan, "top", cal.Overscan.top);
      XMLUtils::GetInt(pOverscan, "right", cal.Overscan.right);
      XMLUtils::GetInt(pOverscan, "bottom", cal.Overscan.bottom);
    }

    // the GUI size the calibration was made at, 0 if it was saved before that was recorded
    cal.iWidth = cal.iHeight = 0;
    XMLUtils::GetInt(pResolution, "guiwidth", cal.iWidth);
    XMLUtils::GetInt(pResolution, "guiheight", cal.iHeight);

    // store calibration, avoid adding duplicates
    bool found = false;
    for (ResolutionInfos::const_iterator  it = m_calibrations.begin(); it != m_calibrations.end(); ++it)
    {
      if (StringUtils::EqualsNoCase(it->strMode, cal.strMode))
      {
        found = true;
        break;
      }
    }
    if (!found)
      m_calibrations.push_back(cal);

    // iterate around
    pResolution = pResolution->NextSiblingElement("resolution");
  }

  ApplyCalibrations();
  return true;
}

bool CDisplaySettings::Save(TiXmlNode *settings) const
{
  if (!settings)
    return false;

  std::unique_lock lock(m_critical);
  TiXmlElement xmlRootElement("resolutions");
  TiXmlNode *pRoot = settings->InsertEndChild(xmlRootElement);
  if (!pRoot)
    return false;

  // save calibrations
  for (const auto& resInfo : m_calibrations)
  {
    // Write the resolution tag
    TiXmlElement resElement("resolution");
    TiXmlNode *pNode = pRoot->InsertEndChild(resElement);
    if (!pNode)
      return false;

    // Now write each of the pieces of information we need...
    XMLUtils::SetString(pNode, "description", resInfo.strMode);
    XMLUtils::SetInt(pNode, "subtitles", resInfo.iSubtitles);
    XMLUtils::SetFloat(pNode, "pixelratio", resInfo.fPixelRatio);
    if (resInfo.iWidth > 0 && resInfo.iHeight > 0)
    {
      XMLUtils::SetInt(pNode, "guiwidth", resInfo.iWidth);
      XMLUtils::SetInt(pNode, "guiheight", resInfo.iHeight);
    }
#ifdef HAVE_X11
    XMLUtils::SetFloat(pNode, "refreshrate", resInfo.fRefreshRate);
    XMLUtils::SetString(pNode, "output", resInfo.strOutput);
    XMLUtils::SetString(pNode, "xrandrid", resInfo.strId);
#endif

    // create the overscan child
    TiXmlElement overscanElement("overscan");
    TiXmlNode *pOverscanNode = pNode->InsertEndChild(overscanElement);
    if (!pOverscanNode)
      return false;

    XMLUtils::SetInt(pOverscanNode, "left", resInfo.Overscan.left);
    XMLUtils::SetInt(pOverscanNode, "top", resInfo.Overscan.top);
    XMLUtils::SetInt(pOverscanNode, "right", resInfo.Overscan.right);
    XMLUtils::SetInt(pOverscanNode, "bottom", resInfo.Overscan.bottom);
  }

  return true;
}

void CDisplaySettings::Clear()
{
  std::unique_lock lock(m_critical);
  m_calibrations.clear();
  m_resolutions.clear();
  m_resolutions.resize(RES_CUSTOM);

  m_zoomAmount = 1.0f;
  m_pixelRatio = 1.0f;
  m_verticalShift = 0.0f;
  m_nonLinearStretched = false;
}

void CDisplaySettings::OnSettingAction(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting)
    return;

  const std::string &settingId = setting->GetId();
  if (settingId == "videoscreen.cms3dlut")
  {
    std::string path = std::static_pointer_cast<const CSettingString>(setting)->GetValue();
    std::vector<CMediaSource> shares;
    CServiceBroker::GetMediaManager().GetLocalDrives(shares);
    if (CGUIDialogFileBrowser::ShowAndGetFile(
            shares, ".3dlut",
            CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36580), path))
    {
      std::static_pointer_cast<CSettingString>(std::const_pointer_cast<CSetting>(setting))->SetValue(path);
    }
  }
  else if (settingId == "videoscreen.displayprofile")
  {
    std::string path = std::static_pointer_cast<const CSettingString>(setting)->GetValue();
    std::vector<CMediaSource> shares;
    CServiceBroker::GetMediaManager().GetLocalDrives(shares);
    if (CGUIDialogFileBrowser::ShowAndGetFile(
            shares, ".icc|.icm",
            CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36581), path))
    {
      std::static_pointer_cast<CSettingString>(std::const_pointer_cast<CSetting>(setting))->SetValue(path);
    }
  }
}

namespace
{
// the prompt is raised on the thread that changes the setting
thread_local unsigned int s_confirmedChangeDepth = 0;
} // namespace

CDisplaySettings::CConfirmedChange::CConfirmedChange()
{
  ++s_confirmedChangeDepth;
}

CDisplaySettings::CConfirmedChange::~CConfirmedChange()
{
  --s_confirmedChangeDepth;
}

bool CDisplaySettings::IsChangeConfirmed()
{
  return s_confirmedChangeDepth > 0;
}

bool CDisplaySettings::OnSettingChanging(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting)
    return false;

  const std::string &settingId = setting->GetId();
  if (settingId == CSettings::SETTING_VIDEOSCREEN_RESOLUTION ||
      settingId == CSettings::SETTING_VIDEOSCREEN_SCREEN)
  {
    RESOLUTION newRes = RES_DESKTOP;
    if (settingId == CSettings::SETTING_VIDEOSCREEN_RESOLUTION)
      newRes =
          static_cast<RESOLUTION>(std::static_pointer_cast<const CSettingInt>(setting)->GetValue());
    else if (settingId == CSettings::SETTING_VIDEOSCREEN_SCREEN)
    {
      int screen = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();

      // if triggered by a change of screenmode, screen may not have changed
      if (screen == GetCurrentDisplayMode())
        return true;

      // get desktop resolution for screen
      newRes = GetResolutionForScreen();
    }

    std::string screenmode = GetStringFromResolution(newRes);
    if (!CServiceBroker::GetSettingsComponent()->GetSettings()->SetString(CSettings::SETTING_VIDEOSCREEN_SCREENMODE, screenmode))
      return false;
  }

  if (settingId == CSettings::SETTING_VIDEOSCREEN_SCREENMODE)
  {
    RESOLUTION oldRes = GetCurrentResolution();
    RESOLUTION newRes = GetResolutionFromString(std::static_pointer_cast<const CSettingString>(setting)->GetValue());

    // the kernel boots the hint's mode: written once the set took, or on "Yes" for a set W has
    // yet to run; a failed set returns before it, so a reset inside a failed set boots the old
    // mode
    SetCurrentResolution(newRes, false, false);
    bool hinted = false;
    const auto writeHint = [this, oldRes, newRes, &hinted]
    {
      if (!hinted && oldRes != newRes)
      {
        hinted = true;
        write_resolution_ini(boot_hint_resolution(*this));
      }
    };
    CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
    bool direct = true;
#if defined(HAS_LIBAMCODEC)
    // 5.G-5 (docs/phase5_g0_design.md §4.5, S12, S13): on P's mid-play path session the pick is
    // P's sticky target (no GC set); the keep dialog's revert enters here with the abort
    // set: a clear, not a pick. Otherwise today's direct set.
    // 5.G-6: on the path the direct set is reached only for a row below RES_DESKTOP (RES_WINDOW),
    // which PostMidPlayPick leaves to it; kept for that, midplaytx_off, off the path and another
    // file
    // The keep dialog waits for the pick's outcome, except where main defers the pick's reply
    // (inside a reply's apply or a GC set, or a nested screenmode change) and where GC is
    // already on it
    CScreenModeScope screenModeScope;
    bool waitPick = !m_resolutionChangeAborted && s_screenModeDepth == 1 &&
                    gfx.GetVideoResolution() != newRes;
    if (waitPick && CServiceBroker::GetAppMessenger()->IsProcessThread())
    {
      const auto* winSystem = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem());
      waitPick = winSystem && !winSystem->ApplyingReply() && DISPLAYSTATE::GcSetDepth() == 0;
    }
    // the settings that depend on this one write the same mode again, in its other spelling
    // ("DESKTOP"): not a new pick, which would drop the first one's keep dialog and hint
    if (waitPick && oldRes == newRes && DISPLAYSTATE::MidPlayPickWaits(newRes))
      return true;
    // display #11 (12-12): the pick is followed, not waited for. Its outcome reaches main as a
    // message, and main does there what this call did after its wait: the direct set it is
    // handed back, the keep dialog, or the revert (KeepMidPlayPick). Nothing waits on a timer
    DISPLAYSTATE::PickOutcomeFn follow;
    if (waitPick)
      follow = [oldRes, newRes](uint64_t id, DISPLAYSTATE::PickOutcome outcome)
      {
        if (!PostToMain([id, outcome, oldRes, newRes]
                        {
                          CDisplaySettings::GetInstance().KeepMidPlayPick(
                              id, static_cast<int>(outcome), oldRes, newRes);
                        }))
          CLog::Log(LOGWARNING, "MIDPLAY pick id={} outcome {}: no messenger, not kept", id,
                    DISPLAYSTATE::PickOutcomeName(outcome));
      };
    if (const uint64_t pickId = DISPLAYSTATE::PostMidPlayPick(newRes, m_resolutionChangeAborted,
                                                              "screenmode", std::move(follow)))
    {
      direct = false;
      if (waitPick)
      {
        CLog::Log(LOGINFO, "MIDPLAY pick id={} followed: kept or reverted on its outcome",
                  pickId);
        return true;
      }
    }
#endif
    if (direct)
    {
#if defined(HAS_LIBAMCODEC)
      OUTPUT::CRequestOrigin requestOrigin("user-pick");
#endif
      const uint64_t failedBefore = FailedModeSets();
      gfx.SetVideoResolution(newRes, false);
      // a failed set (rejected, fallen back, its handler failed, given up) leaves nothing to
      // keep: reverted at once, with no dialog
      if (!m_resolutionChangeAborted && FailedModeSets() != failedBefore)
      {
        m_resolutionChangeAborted = true;
        return false;
      }
      if (gfx.GetVideoResolution() == newRes)
        writeHint();
    }

    // check if the old or the new resolution was/is windowed
    // in which case we don't show any prompt to the user
    if (oldRes != RES_WINDOW && newRes != RES_WINDOW && oldRes != newRes)
    {
      if (!m_resolutionChangeAborted)
      {
        if (!IsChangeConfirmed() &&
            HELPERS::ShowYesNoDialogText(CVariant{13110}, CVariant{13111}, CVariant{""},
                                         CVariant{""}, 15000) != DialogResponse::CHOICE_YES)
        {
          m_resolutionChangeAborted = true;
          return false;
        }
      }
      else
        m_resolutionChangeAborted = false;
    }
    // kept: the hint follows the setting
    writeHint();
  }
  else if (settingId == CSettings::SETTING_VIDEOSCREEN_MONITOR)
  {
    CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
    if (winSystem->SupportsScreenMove())
    {
      const std::string screen =
          std::static_pointer_cast<const CSettingString>(setting)->GetValue();
      const unsigned int screenIdx = winSystem->GetScreenId(screen);
      winSystem->MoveToScreen(screenIdx);
    }
    winSystem->UpdateResolutions();
    RESOLUTION newRes = GetResolutionForScreen();

    SetCurrentResolution(newRes, false);
    const uint64_t failedBefore = FailedModeSets();
    {
#if defined(HAS_LIBAMCODEC)
      OUTPUT::CRequestOrigin requestOrigin("user-pick");
#endif
      winSystem->GetGfxContext().SetVideoResolution(newRes, true);
    }

    if (!m_resolutionChangeAborted && FailedModeSets() != failedBefore)
    {
      m_resolutionChangeAborted = true;
      return false;
    }

    if (!m_resolutionChangeAborted)
    {
      if (!IsChangeConfirmed() &&
          HELPERS::ShowYesNoDialogText(CVariant{13110}, CVariant{13111}, CVariant{""}, CVariant{""},
                                       10000) != DialogResponse::CHOICE_YES)
      {
        m_resolutionChangeAborted = true;
        return false;
      }
    }
    else
      m_resolutionChangeAborted = false;

    return true;
  }
  else if (settingId == CSettings::SETTING_VIDEOSCREEN_10BITSURFACES)
  {
#ifdef TARGET_WINDOWS
    DX::DeviceResources::Get()->ApplyDisplaySettings();
    return true;
#endif
  }
#if defined(HAVE_X11) || defined(TARGET_WINDOWS_DESKTOP) || defined(TARGET_DARWIN_OSX)
  else if (settingId == CSettings::SETTING_VIDEOSCREEN_BLANKDISPLAYS)
  {
    CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
#if defined(HAVE_X11)
    winSystem->UpdateResolutions();
#elif defined(TARGET_WINDOWS_DESKTOP) || defined(TARGET_DARWIN_OSX)
    CGraphicContext& gfxContext = winSystem->GetGfxContext();
    gfxContext.SetVideoResolution(gfxContext.GetVideoResolution(), true);
#endif
  }
#endif
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING ||
    settingId == CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS ||
    settingId == CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD)
  {
    write_resolution_ini(boot_hint_resolution(*this));

    if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING)
    {
      // during a film the display stays in the film's mode: its row in the new table
      const auto appPlayer = CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();
      const bool playing = appPlayer && appPlayer->IsPlayingVideo();
      const RESOLUTION_INFO playingRes =
          playing ? GetResolutionInfo(
                        CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution())
                  : RESOLUTION_INFO();
#if defined(HAS_LIBAMCODEC)
      // the new table's desktop is the GUI's mode, not the clock a film left on the display
      if (auto* amlogic = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem()))
        amlogic->KeepDesktopMode(boot_hint_resolution(*this));
#endif
      Clear();
#if defined(HAS_LIBAMCODEC)
      aml_timing_inputs_bump();
      // 5.B3-3: W's probe takes main's value (hotplugworker only)
      DISPLAYSTATE::PublishNativeGui(
          std::static_pointer_cast<const CSettingBool>(setting)->GetValue());
#endif
      auto winSystem = CServiceBroker::GetWinSystem();
      winSystem->UpdateResolutions();
      RESOLUTION newRes = GetResolutionForScreen();

      SetCurrentResolution(newRes, false);
      if (playing && !playingRes.strId.empty())
      {
        for (size_t i = RES_CUSTOM; i < ResolutionInfoSize(); ++i)
        {
          const RESOLUTION_INFO& res = GetResolutionInfo(i);
          if (StringUtils::EqualsNoCase(res.strId, playingRes.strId) &&
              (res.dwFlags & D3DPRESENTFLAG_MODEMASK) ==
                  (playingRes.dwFlags & D3DPRESENTFLAG_MODEMASK) &&
              std::fabs(res.fRefreshRate - playingRes.fRefreshRate) < 0.01f)
          {
            newRes = static_cast<RESOLUTION>(i);
            break;
          }
        }
      }
      // the mode change reads this setting on main; off main, waiting for it here, under the
      // setting's lock, deadlocks (a JSON-RPC change)
#if defined(HAS_LIBAMCODEC)
      OUTPUT::CRequestOrigin requestOrigin("user-pick");
#endif
      if (CServiceBroker::GetAppMessenger()->IsProcessThread())
        winSystem->GetGfxContext().SetVideoResolution(newRes, true);
      else
        CServiceBroker::GetAppMessenger()->PostMsg(TMSG_SETVIDEORESOLUTION, newRes, 1, nullptr,
                                                   "user-pick");
    }
  }

  return true;
}

bool CDisplaySettings::OnSettingUpdate(const std::shared_ptr<CSetting>& setting,
                                       const char* oldSettingId,
                                       const TiXmlNode* oldSettingNode)
{
  if (!setting)
    return false;

  const std::string &settingId = setting->GetId();
  if (settingId == CSettings::SETTING_VIDEOSCREEN_SCREENMODE)
  {
    std::shared_ptr<CSettingString> screenmodeSetting = std::static_pointer_cast<CSettingString>(setting);
    std::string screenmode = screenmodeSetting->GetValue();
    // in Eden there was no character ("i" or "p") indicating interlaced/progressive
    // at the end so we just add a "p" and assume progressive
    // no 3d mode existed before, so just assume std modes
    if (screenmode.size() == 20)
      return screenmodeSetting->SetValue(screenmode + "pstd");
    if (screenmode.size() == 21)
      return screenmodeSetting->SetValue(screenmode + "std");
  }
  else if (settingId == CSettings::SETTING_VIDEOSCREEN_PREFEREDSTEREOSCOPICMODE)
  {
    std::shared_ptr<CSettingInt> stereomodeSetting = std::static_pointer_cast<CSettingInt>(setting);
    const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    const auto playbackMode = static_cast<STEREOSCOPIC_PLAYBACK_MODE>(
        settings->GetInt(CSettings::SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE));
    if (stereomodeSetting->GetValue() == static_cast<int>(RenderStereoMode::OFF))
    {
      // if preferred playback mode was OFF, update playback mode to ignore
      if (playbackMode == STEREOSCOPIC_PLAYBACK_MODE_PREFERRED)
        settings->SetInt(CSettings::SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE, STEREOSCOPIC_PLAYBACK_MODE_IGNORE);
      return stereomodeSetting->SetValue(static_cast<int>(RenderStereoMode::AUTO));
    }
    else if (stereomodeSetting->GetValue() == static_cast<int>(RenderStereoMode::MONO))
    {
      // if preferred playback mode was MONO, update playback mode
      if (playbackMode == STEREOSCOPIC_PLAYBACK_MODE_PREFERRED)
        settings->SetInt(CSettings::SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE, STEREOSCOPIC_PLAYBACK_MODE_MONO);
      return stereomodeSetting->SetValue(static_cast<int>(RenderStereoMode::AUTO));
    }
  }

  return false;
}

#if defined(HAS_LIBAMCODEC)
void CDisplaySettings::KeepMidPlayPick(uint64_t id,
                                       int outcomeValue,
                                       RESOLUTION oldRes,
                                       RESOLUTION newRes)
{
  using DISPLAYSTATE::PickOutcome;
  const auto outcome = static_cast<PickOutcome>(outcomeValue);
  // a later pick, or any later screenmode change, replaced this one: its own path decides
  if (DISPLAYSTATE::MidPlayPickOutcome(id) != outcome || GetCurrentResolution() != newRes)
  {
    CLog::Log(LOGINFO, "MIDPLAY pick id={} outcome {}: replaced since, nothing to keep", id,
              DISPLAYSTATE::PickOutcomeName(outcome));
    return;
  }
  CLog::Log(LOGINFO, "MIDPLAY pick id={} outcome {} (main)", id,
            DISPLAYSTATE::PickOutcomeName(outcome));
  // today's refusal: Kodi stored the value and calls the callbacks again with the old one; here
  // the old value is set again, which takes the same re-entry (the keep dialog's clear)
  const auto revert = [this, oldRes]
  {
    m_resolutionChangeAborted = true;
    CServiceBroker::GetSettingsComponent()->GetSettings()->SetString(
        CSettings::SETTING_VIDEOSCREEN_SCREENMODE, GetStringFromResolution(oldRes));
    // the re-entry consumed it; never left set for the next change
    m_resolutionChangeAborted = false;
  };
  if (outcome == PickOutcome::NOT_TAKEN)
  {
    revert();
    return;
  }
  // the kernel boots the hint's mode: written once the set took, or on "Yes" (as today)
  bool hinted = false;
  if (outcome == PickOutcome::TO_MAIN)
  {
    OUTPUT::CRequestOrigin requestOrigin("user-pick");
    const uint64_t failedBefore = FailedModeSets();
    CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
    gfx.SetVideoResolution(newRes, false);
    if (FailedModeSets() != failedBefore)
    {
      revert();
      return;
    }
    if (gfx.GetVideoResolution() == newRes && oldRes != newRes)
    {
      hinted = true;
      write_resolution_ini(boot_hint_resolution(*this));
    }
  }
  if (oldRes != RES_WINDOW && newRes != RES_WINDOW && oldRes != newRes &&
      HELPERS::ShowYesNoDialogText(CVariant{13110}, CVariant{13111}, CVariant{""}, CVariant{""},
                                   15000) != DialogResponse::CHOICE_YES)
  {
    revert();
    return;
  }
  // kept: the hint follows the setting
  if (!hinted && oldRes != newRes)
    write_resolution_ini(boot_hint_resolution(*this));
}
#endif

void CDisplaySettings::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting)
    return;

  const std::string& settingId = setting->GetId();
  if (settingId == CSettings::SETTING_VIDEOSCREEN_WHITELIST)
  {
    CResolutionUtils::PrintWhitelist();
#if defined(HAS_LIBAMCODEC)
    DISPLAYSTATE::PublishDecideInputsMidPlay("whitelist", true);
#endif
  }
#if defined(HAS_LIBAMCODEC)
  // 5.B3-3: the committed value (OnSettingChanging published the incoming one; a vetoed change
  // calls it again with the old value)
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING)
    DISPLAYSTATE::PublishNativeGui(
        std::static_pointer_cast<const CSettingBool>(setting)->GetValue());
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_PRESENTATION_EXPERIMENTAL)
  {
    // read at the next start, before the settings are (aml_presentation_validated)
    const std::string flag{"special://profile/presentation_validated"};
    if (std::static_pointer_cast<const CSettingBool>(setting)->GetValue())
    {
      XFILE::CFile file;
      if (file.OpenForWrite(flag, true))
        file.Close();
    }
    else
      XFILE::CFile::Delete(flag);
    // read once per Kodi start: offer the restart here, so nobody needs a shell
    if (KODI::MESSAGING::HELPERS::ShowYesNoDialogText(CVariant{36452}, CVariant{36455}) ==
        KODI::MESSAGING::HELPERS::DialogResponse::CHOICE_YES)
    {
      CServiceBroker::GetSettingsComponent()->GetSettings()->Save();
      CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RESTARTAPP);
    }
    else
    {
      auto& strings = CServiceBroker::GetResourcesComponent().GetLocalizeStrings();
      CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Info, strings.Get(36452),
                                            strings.Get(36454));
    }
  }
#endif
}

void CDisplaySettings::SetMonitor(const std::string& monitor)
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const std::string curMonitor = settings->GetString(CSettings::SETTING_VIDEOSCREEN_MONITOR);
  if (curMonitor != monitor)
  {
    m_resolutionChangeAborted = true;
    settings->SetString(CSettings::SETTING_VIDEOSCREEN_MONITOR, monitor);
  }
}

void CDisplaySettings::SetCurrentResolution(RESOLUTION resolution,
                                            bool save /* = false */,
                                            bool bootHint /* = true */)
{
  if (resolution == RES_WINDOW && !CServiceBroker::GetWinSystem()->CanDoWindowed())
    resolution = RES_DESKTOP;

  if (save)
  {
    // Save videoscreen.screenmode setting
    std::string mode = GetStringFromResolution(resolution);
    CServiceBroker::GetSettingsComponent()->GetSettings()->SetString(
        CSettings::SETTING_VIDEOSCREEN_SCREENMODE, mode);

    // Check if videoscreen.screen setting also needs to be saved
    // e.g. if ToggleFullscreen is called
    int currentDisplayMode = GetCurrentDisplayMode();
    int currentDisplayModeSetting = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOSCREEN_SCREEN);
    if (currentDisplayMode != currentDisplayModeSetting)
    {
      CServiceBroker::GetSettingsComponent()->GetSettings()->SetInt(CSettings::SETTING_VIDEOSCREEN_SCREEN, currentDisplayMode);
    }
  }
  else if (resolution != m_currentResolution)
  {

    m_currentResolution = resolution;
    SetChanged();
    if (bootHint)
      write_resolution_ini(boot_hint_resolution(*this));
  }
#if defined(HAS_LIBAMCODEC)
  // 5.B3-3: GuiInputs' GuiResolution (hotplugworker only; unchanged facts are not re-published)
  DISPLAYSTATE::PublishGuiResolution();
  // 5.G-2: at main's pump, never under this function's locks
  DISPLAYSTATE::PublishDecideInputsMidPlay("desktop resolution", true);
#endif
}

RESOLUTION CDisplaySettings::GetDisplayResolution() const
{
  return GetResolutionFromString(CServiceBroker::GetSettingsComponent()->GetSettings()->GetString(CSettings::SETTING_VIDEOSCREEN_SCREENMODE));
}

const RESOLUTION_INFO& CDisplaySettings::GetResolutionInfo(size_t index) const
{
  MAINCOUPLING_ACCESSOR("CDisplaySettings GetResolutionInfo");
  std::unique_lock lock(m_critical);
  if (index >= m_resolutions.size())
    return EmptyResolution;

  return m_resolutions[index];
}

const RESOLUTION_INFO& CDisplaySettings::GetResolutionInfo(RESOLUTION resolution) const
{
  MAINCOUPLING_ACCESSOR("CDisplaySettings GetResolutionInfo");
  if (resolution <= RES_INVALID)
    return EmptyResolution;

  return GetResolutionInfo((size_t)resolution);
}

RESOLUTION_INFO& CDisplaySettings::GetResolutionInfo(size_t index)
{
  MAINCOUPLING_ACCESSOR("CDisplaySettings GetResolutionInfo");
  std::unique_lock lock(m_critical);
  if (index >= m_resolutions.size())
  {
    EmptyModifiableResolution = RESOLUTION_INFO();
    return EmptyModifiableResolution;
  }

  return m_resolutions[index];
}

RESOLUTION_INFO& CDisplaySettings::GetResolutionInfo(RESOLUTION resolution)
{
  MAINCOUPLING_ACCESSOR("CDisplaySettings GetResolutionInfo");
  if (resolution <= RES_INVALID)
  {
    EmptyModifiableResolution = RESOLUTION_INFO();
    return EmptyModifiableResolution;
  }

  return GetResolutionInfo((size_t)resolution);
}

void CDisplaySettings::AddResolutionInfo(const RESOLUTION_INFO &resolution)
{
  std::unique_lock lock(m_critical);
  m_resolutions.push_back(AddedResolutionInfo(resolution));
}

RESOLUTION_INFO CDisplaySettings::AddedResolutionInfo(const RESOLUTION_INFO& resolution)
{
  RESOLUTION_INFO res(resolution);

  if((res.dwFlags & D3DPRESENTFLAG_MODE3DTB) == 0)
  {
    /* add corrections for some special case modes frame packing modes */

    if(res.iScreenWidth  == 1920
    && res.iScreenHeight == 2205)
    {
      res.iBlanking = 45;
      res.dwFlags  |= D3DPRESENTFLAG_MODE3DTB;
    }

    if(res.iScreenWidth  == 1280
    && res.iScreenHeight == 1470)
    {
      res.iBlanking = 30;
      res.dwFlags  |= D3DPRESENTFLAG_MODE3DTB;
    }
  }
  return res;
}

void CDisplaySettings::ApplyCalibrations()
{
  std::unique_lock lock(m_critical);
  // apply all calibrations to the resolutions
  for (ResolutionInfos::iterator itCal = m_calibrations.begin(); itCal != m_calibrations.end();
       ++itCal)
  {
    // find resolutions
    for (size_t res = RES_DESKTOP; res < m_resolutions.size(); ++res)
    {
      if (StringUtils::EqualsNoCase(itCal->strMode, m_resolutions[res].strMode))
      {
        // HACK for #28406: limitguisize inadvertently got enabled for single-plane rendering and
        // saved the resulting resolution as the calibrated resolution. Undo that here. This check
        // theoretically could catch a user-calibrated resolution but it would be an extreme
        // overscan that we are now disallowing.
        //! @todo remove once guisettings.xml files written before #28321 are gone from the wild
        if (m_resolutions[res].iScreenWidth > 1920 && m_resolutions[res].iScreenHeight > 1080 &&
            itCal->Overscan.left == 0 && itCal->Overscan.top == 0 &&
            itCal->iSubtitles == itCal->Overscan.bottom && itCal->fPixelRatio == 1.0f &&
            ((itCal->Overscan.right == 1280 && itCal->Overscan.bottom == 720) ||
             (itCal->Overscan.right == 1920 && itCal->Overscan.bottom == 1080)))
          break;

        // Overscan and subtitle position are in GUI coordinates, so a calibration made at another
        // GUI size (e.g. before the GUI size limit changed) is rescaled. One saved without its GUI
        // size is taken to be from whichever GUI size it could have been made at its right and
        // bottom edges are nearest: the current one, the full mode size or, on modes above 1080p
        // (the only ones older versions limited), a 720p/1080p limit. The guess is kept, so a later
        // change of GUI size rescales from it.
        const RESOLUTION_INFO& info = m_resolutions[res];
        int calWidth = itCal->iWidth;
        int calHeight = itCal->iHeight;
        if (calWidth <= 0 || calHeight <= 0)
        {
          calWidth = info.iWidth;
          calHeight = info.iHeight;
          const auto distance = [&](int width, int height)
          {
            return std::abs(itCal->Overscan.right - width) +
                   std::abs(itCal->Overscan.bottom - height);
          };
          for (const auto& [width, height] : {std::pair{info.iScreenWidth, info.iScreenHeight},
                                              std::pair{1920, 1080}, std::pair{1280, 720}})
          {
            const bool isScreen = width == info.iScreenWidth && height == info.iScreenHeight;
            if (width <= info.iScreenWidth && height <= info.iScreenHeight &&
                (isScreen || (info.iScreenWidth > 1920 && info.iScreenHeight > 1080)) &&
                distance(width, height) < distance(calWidth, calHeight))
            {
              calWidth = width;
              calHeight = height;
            }
          }
          itCal->iWidth = calWidth;
          itCal->iHeight = calHeight;
        }
        const auto scaleX = [&](int x)
        { return static_cast<int>(std::lround(static_cast<double>(x) * info.iWidth / calWidth)); };
        const auto scaleY = [&](int y)
        {
          return static_cast<int>(std::lround(static_cast<double>(y) * info.iHeight / calHeight));
        };

        // overscan
        m_resolutions[res].Overscan.left = scaleX(itCal->Overscan.left);
        if (m_resolutions[res].Overscan.left < -m_resolutions[res].iWidth/4)
          m_resolutions[res].Overscan.left = -m_resolutions[res].iWidth/4;
        if (m_resolutions[res].Overscan.left > m_resolutions[res].iWidth/4)
          m_resolutions[res].Overscan.left = m_resolutions[res].iWidth/4;

        m_resolutions[res].Overscan.top = scaleY(itCal->Overscan.top);
        if (m_resolutions[res].Overscan.top < -m_resolutions[res].iHeight/4)
          m_resolutions[res].Overscan.top = -m_resolutions[res].iHeight/4;
        if (m_resolutions[res].Overscan.top > m_resolutions[res].iHeight/4)
          m_resolutions[res].Overscan.top = m_resolutions[res].iHeight/4;

        m_resolutions[res].Overscan.right = scaleX(itCal->Overscan.right);
        if (m_resolutions[res].Overscan.right < m_resolutions[res].iWidth / 2)
          m_resolutions[res].Overscan.right = m_resolutions[res].iWidth / 2;
        if (m_resolutions[res].Overscan.right > m_resolutions[res].iWidth * 3/2)
          m_resolutions[res].Overscan.right = m_resolutions[res].iWidth *3/2;

        m_resolutions[res].Overscan.bottom = scaleY(itCal->Overscan.bottom);
        if (m_resolutions[res].Overscan.bottom < m_resolutions[res].iHeight / 2)
          m_resolutions[res].Overscan.bottom = m_resolutions[res].iHeight / 2;
        if (m_resolutions[res].Overscan.bottom > m_resolutions[res].iHeight * 3/2)
          m_resolutions[res].Overscan.bottom = m_resolutions[res].iHeight * 3/2;

        m_resolutions[res].iSubtitles = scaleY(itCal->iSubtitles);
        if (m_resolutions[res].iSubtitles < 0)
          m_resolutions[res].iSubtitles = 0;
        if (m_resolutions[res].iSubtitles > m_resolutions[res].iHeight * 3 / 2)
          m_resolutions[res].iSubtitles = m_resolutions[res].iHeight * 3 / 2;

        m_resolutions[res].fPixelRatio = itCal->fPixelRatio;
        if (m_resolutions[res].fPixelRatio < 0.5f)
          m_resolutions[res].fPixelRatio = 0.5f;
        if (m_resolutions[res].fPixelRatio > 2.0f)
          m_resolutions[res].fPixelRatio = 2.0f;
        break;
      }
    }
  }
}

void CDisplaySettings::UpdateCalibrations()
{
  std::unique_lock lock(m_critical);

  if (m_resolutions.size() <= RES_DESKTOP)
    return;

  // Add new (unique) resolutions
  for (ResolutionInfos::const_iterator res(m_resolutions.cbegin() + RES_CUSTOM); res != m_resolutions.cend(); ++res)
    if (std::ranges::find_if(m_calibrations, [&](const RESOLUTION_INFO& info)
                             { return StringUtils::EqualsNoCase(res->strMode, info.strMode); }) ==
        m_calibrations.cend())
      m_calibrations.emplace_back(*res);

  for (auto it = m_calibrations.begin(); it != m_calibrations.end();)
  {
    const ResolutionInfos::const_iterator res(std::find_if(
        m_resolutions.cbegin() + RES_DESKTOP, m_resolutions.cend(), [&](const RESOLUTION_INFO& info)
        { return StringUtils::EqualsNoCase(it->strMode, info.strMode); }));

    if (res != m_resolutions.cend())
    {
      // A calibration whose mode is live and still at its defaults holds no user adjustment.
      if (IsDefaultCalibration(*res))
      {
        it = m_calibrations.erase(it);
        continue;
      }
      *it = *res;
    }
    ++it;
  }
}

void CDisplaySettings::ClearCalibrations()
{
  std::unique_lock lock(m_critical);
  m_calibrations.clear();
}

DisplayMode CDisplaySettings::GetCurrentDisplayMode() const
{
  if (GetCurrentResolution() == RES_WINDOW)
    return DM_WINDOWED;

  return DM_FULLSCREEN;
}

RESOLUTION CDisplaySettings::FindBestMatchingResolution(const std::map<RESOLUTION, RESOLUTION_INFO> &resolutionInfos, int width, int height, float refreshrate, unsigned flags)
{
  // find the closest match to these in our res vector.  If we have the screen, we score the res
  RESOLUTION bestRes = RES_DESKTOP;
  float bestScore = FLT_MAX;
  flags &= D3DPRESENTFLAG_MODEMASK;

  for (std::map<RESOLUTION, RESOLUTION_INFO>::const_iterator it = resolutionInfos.begin(); it != resolutionInfos.end(); ++it)
  {
    const RESOLUTION_INFO &info = it->second;

    if ((info.dwFlags & D3DPRESENTFLAG_MODEMASK) != flags)
      continue;

    float score = 10 * (square_error((float)info.iScreenWidth, (float)width) +
                  square_error((float)info.iScreenHeight, (float)height) +
                  square_error(info.fRefreshRate, refreshrate));
    if (score < bestScore)
    {
      bestScore = score;
      bestRes = it->first;
    }
  }

  return bestRes;
}

RESOLUTION CDisplaySettings::GetResolutionFromString(const std::string &strResolution)
{

  if (strResolution == "DESKTOP")
    return RES_DESKTOP;
  else if (strResolution == "WINDOW")
    return RES_WINDOW;
  else if (strResolution.size() >= 20)
  {
    // format: WWWWWHHHHHRRR.RRRRRP333, where W = width, H = height, R = refresh, P = interlace, 3 = stereo mode
    const auto width =
        static_cast<int>(std::strtol(StringUtils::Mid(strResolution, 0, 5).c_str(), nullptr, 10));
    const auto height =
        static_cast<int>(std::strtol(StringUtils::Mid(strResolution, 5, 5).c_str(), nullptr, 10));
    const auto refresh =
        static_cast<float>(std::strtod(StringUtils::Mid(strResolution, 10, 9).c_str(), nullptr));
    unsigned flags = 0;

    // look for 'i' and treat everything else as progressive,
    if(StringUtils::Mid(strResolution, 19,1) == "i")
      flags |= D3DPRESENTFLAG_INTERLACED;

    if (strResolution.find("sbs") != std::string::npos)
      flags |= D3DPRESENTFLAG_MODE3DSBS;
    if (strResolution.find("tab") != std::string::npos)
      flags |= D3DPRESENTFLAG_MODE3DTB;
    if (strResolution.find("frp") != std::string::npos)
      flags |= D3DPRESENTFLAG_MODE3DFP;

    std::map<RESOLUTION, RESOLUTION_INFO> resolutionInfos;
    for (size_t resolution = RES_DESKTOP; resolution < CDisplaySettings::GetInstance().ResolutionInfoSize(); resolution++)
      resolutionInfos.try_emplace(static_cast<RESOLUTION>(resolution),
                                  CDisplaySettings::GetInstance().GetResolutionInfo(resolution));

    return FindBestMatchingResolution(resolutionInfos, width, height, refresh, flags);
  }

  return RES_DESKTOP;
}

std::string CDisplaySettings::GetStringFromResolution(RESOLUTION resolution, float refreshrate /* = 0.0f */)
{
  if (resolution == RES_WINDOW)
    return "WINDOW";

  if (resolution >= RES_DESKTOP &&
      resolution < static_cast<RESOLUTION>(CDisplaySettings::GetInstance().ResolutionInfoSize()))
  {
    const RESOLUTION_INFO &info = CDisplaySettings::GetInstance().GetResolutionInfo(resolution);
    // also handle RES_DESKTOP resolutions with non-default refresh rates
    if (resolution != RES_DESKTOP || (refreshrate > 0.0f && refreshrate != info.fRefreshRate))
    {
      return StringUtils::Format("{:05}{:05}{:09.5f}{}", info.iScreenWidth, info.iScreenHeight,
                                 refreshrate > 0.0f ? refreshrate : info.fRefreshRate,
                                 ModeFlagsToString(info.dwFlags, true));
    }
  }

  return "DESKTOP";
}

RESOLUTION CDisplaySettings::GetResolutionForScreen()
{
  DisplayMode mode = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOSCREEN_SCREEN);
  if (mode == DM_WINDOWED)
    return RES_WINDOW;

  return RES_DESKTOP;
}

void CDisplaySettings::SettingOptionsModesFiller(const std::shared_ptr<const CSetting>& setting,
                                                 std::vector<StringSettingOption>& list,
                                                 std::string& current)
{
  for (auto index = static_cast<unsigned int>(RES_CUSTOM);
       index < CDisplaySettings::GetInstance().ResolutionInfoSize(); ++index)
  {
    const RESOLUTION_INFO& mode = CDisplaySettings::GetInstance().GetResolutionInfo(index);

    if (mode.dwFlags ^ D3DPRESENTFLAG_INTERLACED)
    {
      const std::string screenmode =
          GetStringFromResolution(static_cast<RESOLUTION>(index), mode.fRefreshRate);

      list.emplace_back(
          StringUtils::Format("{}x{}{} {:0.2f}Hz", mode.iScreenWidth, mode.iScreenHeight,
                              ModeFlagsToString(mode.dwFlags, false), mode.fRefreshRate),
          screenmode);
    }
  }

  std::ranges::sort(list, [](const StringSettingOption& i, const StringSettingOption& j)
                    { return (i.value > j.value); });
}

void CDisplaySettings::SettingOptionsRefreshChangeDelaysFiller(
    const SettingConstPtr& /*setting*/, std::vector<IntegerSettingOption>& list, int& /*current*/)
{
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(13551), 0);

  for (int i = 1; i <= MAX_REFRESH_CHANGE_DELAY; i++)
    list.emplace_back(
        StringUtils::Format(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(13553),
                            static_cast<double>(i) / 10.0),
        i);
}

void CDisplaySettings::SettingOptionsRefreshRatesFiller(const SettingConstPtr& setting,
                                                        std::vector<StringSettingOption>& list,
                                                        std::string& current)
{
  // get the proper resolution
  RESOLUTION res = CDisplaySettings::GetInstance().GetDisplayResolution();
  if (res < RES_WINDOW)
    return;

  // only add "Windowed" if in windowed mode
  if (res == RES_WINDOW)
  {
    current = "WINDOW";
    list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(242),
                      current);
    return;
  }

  RESOLUTION_INFO resInfo = CDisplaySettings::GetInstance().GetResolutionInfo(res);
  // The only meaningful parts of res here are iScreenWidth, iScreenHeight
  std::vector<REFRESHRATE> refreshrates = CServiceBroker::GetWinSystem()->RefreshRates(resInfo.iScreenWidth, resInfo.iScreenHeight, resInfo.dwFlags);

  bool match = false;
  for (const auto& refreshrate : refreshrates)
  {
    const std::string screenmode = GetStringFromResolution(
        static_cast<RESOLUTION>(refreshrate.ResInfo_Index), refreshrate.RefreshRate);
    if (!match && StringUtils::EqualsNoCase(std::static_pointer_cast<const CSettingString>(setting)->GetValue(), screenmode))
      match = true;
    list.emplace_back(StringUtils::Format("{:.2f}", refreshrate.RefreshRate), screenmode);
  }

  // DefaultRefreshRate() indexes rates[0] unconditionally (WinSystem.cpp:237), so an
  // empty list - the display no longer reporting the mode we are asking about - reads
  // off the end of the vector. Leave `current` alone in that case; there is nothing
  // sensible to fall back to.
  if (!match && !refreshrates.empty())
    current = GetStringFromResolution(res, CServiceBroker::GetWinSystem()->DefaultRefreshRate(refreshrates).RefreshRate);
}

void CDisplaySettings::SettingOptionsResolutionsFiller(const SettingConstPtr& setting,
                                                       std::vector<IntegerSettingOption>& list,
                                                       int& current)
{
  RESOLUTION res = CDisplaySettings::GetInstance().GetDisplayResolution();
  RESOLUTION_INFO info = CDisplaySettings::GetInstance().GetResolutionInfo(res);
  if (res == RES_WINDOW)
  {
    current = res;
    list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(242), res);
  }
  else
  {
    std::map<RESOLUTION, RESOLUTION_INFO> resolutionInfos;
    std::vector<RESOLUTION_WHR> resolutions = CServiceBroker::GetWinSystem()->ScreenResolutions(info.fRefreshRate);
    for (const auto& resolution : resolutions)
    {
      const std::string resLabel =
          StringUtils::Format("{}x{}{}{}", resolution.m_screenWidth, resolution.m_screenHeight,
                              ModeFlagsToString(resolution.flags, false),
                              resolution.width > resolution.m_screenWidth &&
                                      resolution.height > resolution.m_screenHeight
                                  ? " (HiDPI)"
                                  : "");
      list.emplace_back(resLabel, resolution.ResInfo_Index);

      resolutionInfos.try_emplace(
          static_cast<RESOLUTION>(resolution.ResInfo_Index),
          CDisplaySettings::GetInstance().GetResolutionInfo(resolution.ResInfo_Index));
    }

    // ids are unique, so try to find a match by id first. Then resort to best matching resolution.
    if (!info.strId.empty())
    {
      const auto it = std::ranges::find_if(
          resolutionInfos, [&info](const std::pair<RESOLUTION, RESOLUTION_INFO>& resItem)
          { return info.strId == resItem.second.strId; });
      current =
          it != resolutionInfos.end()
              ? it->first
              : FindBestMatchingResolution(resolutionInfos, info.iScreenWidth, info.iScreenHeight,
                                           info.fRefreshRate, info.dwFlags);
    }
    else
    {
      current = FindBestMatchingResolution(resolutionInfos, info.iScreenWidth, info.iScreenHeight,
                                           info.fRefreshRate, info.dwFlags);
    }
  }
}

void CDisplaySettings::SettingOptionsDispModeFiller(const SettingConstPtr& /*setting*/,
                                                    std::vector<IntegerSettingOption>& list,
                                                    int& /*current*/)
{
  // The user should only be able to disable windowed modes with the canwindowed
  // setting. When the user sets canwindowed to true but the windowing system
  // does not support windowed modes, we would just shoot ourselves in the foot
  // by offering the option.
  if (CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_canWindowed && CServiceBroker::GetWinSystem()->CanDoWindowed())
    list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(242),
                      DM_WINDOWED);

  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(244),
                    DM_FULLSCREEN);
}

void CDisplaySettings::SettingOptionsStereoscopicModesFiller(
    const SettingConstPtr& /*setting*/, std::vector<IntegerSettingOption>& list, int& /*current*/)
{
  CGUIComponent *gui = CServiceBroker::GetGUI();
  if (gui)
  {
    const CStereoscopicsManager &stereoscopicsManager = gui->GetStereoscopicsManager();

    for (int i = static_cast<int>(RenderStereoMode::OFF);
         i < static_cast<int>(RenderStereoMode::COUNT); ++i)
    {
      const auto mode = static_cast<RenderStereoMode>(i);
      if (CServiceBroker::GetRenderSystem()->SupportsStereo(mode))
        list.emplace_back(stereoscopicsManager.GetLabelForStereoMode(mode), i);
    }
  }
}

void CDisplaySettings::SettingOptionsPreferredStereoscopicViewModesFiller(
    const SettingConstPtr& /*setting*/, std::vector<IntegerSettingOption>& list, int& /*current*/)
{
  const CStereoscopicsManager &stereoscopicsManager = CServiceBroker::GetGUI()->GetStereoscopicsManager();

  list.emplace_back(stereoscopicsManager.GetLabelForStereoMode(RenderStereoMode::AUTO),
                    static_cast<int>(RenderStereoMode::AUTO)); // option for autodetect
  // don't add "off" to the list of preferred modes as this doesn't make sense
  for (int i = static_cast<int>(RenderStereoMode::OFF) + 1;
       i < static_cast<int>(RenderStereoMode::COUNT); ++i)
  {
    const auto mode = static_cast<RenderStereoMode>(i);
    // also skip "mono" mode which is no real stereoscopic mode
    if (mode != RenderStereoMode::MONO && CServiceBroker::GetRenderSystem()->SupportsStereo(mode))
      list.emplace_back(stereoscopicsManager.GetLabelForStereoMode(mode), i);
  }
}

void CDisplaySettings::SettingOptionsMonitorsFiller(const SettingConstPtr& setting,
                                                    std::vector<StringSettingOption>& list,
                                                    std::string& current)
{
  CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
  if (!winSystem)
    return;

  const std::shared_ptr<const CSettingsComponent> settingsComponent =
      CServiceBroker::GetSettingsComponent();
  if (!settingsComponent)
    return;

  const std::shared_ptr<const CSettings> settings = settingsComponent->GetSettings();
  if (!settings)
    return;

  const std::vector<std::string> monitors = winSystem->GetConnectedOutputs();
  std::string currentMonitor = settings->GetString(CSettings::SETTING_VIDEOSCREEN_MONITOR);

  bool foundMonitor = false;
  for (auto const& monitor : monitors)
  {
    if (monitor == currentMonitor)
    {
      foundMonitor = true;
    }
    list.emplace_back(monitor, monitor);
  }

  if (!foundMonitor && !current.empty())
  {
    // Add current value so no monitor change is triggered when entering the settings screen and
    // the preferred monitor is preserved
    list.emplace_back(current, current);
  }
}

void CDisplaySettings::ClearCustomResolutions()
{
  if (m_resolutions.size() > RES_CUSTOM)
  {
    std::vector<RESOLUTION_INFO>::iterator firstCustom = m_resolutions.begin()+RES_CUSTOM;
    m_resolutions.erase(firstCustom, m_resolutions.end());
  }
}

void CDisplaySettings::SettingOptionsCmsModesFiller(const SettingConstPtr& /*setting*/,
                                                    std::vector<IntegerSettingOption>& list,
                                                    int& /*current*/)
{
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36580),
                    CMS_MODE_3DLUT);
#ifdef HAVE_LCMS2
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36581),
                    CMS_MODE_PROFILE);
#endif
}

void CDisplaySettings::SettingOptionsCmsWhitepointsFiller(const SettingConstPtr& /*setting*/,
                                                          std::vector<IntegerSettingOption>& list,
                                                          int& /*current*/)
{
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36586),
                    CMS_WHITEPOINT_D65);
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36587),
                    CMS_WHITEPOINT_D93);
}

void CDisplaySettings::SettingOptionsCmsPrimariesFiller(const SettingConstPtr& /*setting*/,
                                                        std::vector<IntegerSettingOption>& list,
                                                        int& /*current*/)
{
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36588),
                    CMS_PRIMARIES_AUTO);
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36589),
                    CMS_PRIMARIES_BT709);
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36579),
                    CMS_PRIMARIES_BT2020);
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36590),
                    CMS_PRIMARIES_170M);
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36591),
                    CMS_PRIMARIES_BT470M);
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36592),
                    CMS_PRIMARIES_BT470BG);
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36593),
                    CMS_PRIMARIES_240M);
}

void CDisplaySettings::SettingOptionsCmsGammaModesFiller(const SettingConstPtr& /*setting*/,
                                                         std::vector<IntegerSettingOption>& list,
                                                         int& /*current*/)
{
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36582),
                    CMS_TRC_BT1886);
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36583),
                    CMS_TRC_INPUT_OFFSET);
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36584),
                    CMS_TRC_OUTPUT_OFFSET);
  list.emplace_back(CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(36585),
                    CMS_TRC_ABSOLUTE);
}

