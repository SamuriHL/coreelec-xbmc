/*
 *  Copyright (C) 2011-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <atomic>
#include <mutex>
#include <fcntl.h>
#include <regex>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "AMLUtils.h"
#include "utils/log.h"
#include "windowing/amlogic/DisplayState.h"
#include "windowing/amlogic/GraphicsRegime.h"
#include "windowing/amlogic/OutputWorker.h"
#include "utils/PresentationTimeline.h"
#include "windowing/amlogic/SettingsMirror.h"
#include "windowing/amlogic/ThreadRole.h"
#include "utils/StringUtils.h"
#include "ServiceBroker.h"
#include "utils/RegExp.h"
#include "settings/AdvancedSettings.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "platform/linux/SysfsPath.h"
#include "cores/DataCacheCore.h"
#include "cores/VideoPlayer/DVDStreamInfo.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "resources/LocalizeStrings.h"
#include "resources/ResourcesComponent.h"
#include "windowing/amlogic/WinSystemAmlogic.h"
#include "windowing/amlogic/WireClassProbe.h"
#include "windowing/WinSystem.h"

// Dolby Vision L5 active-area detection (background software decode + luma scan)
#include "URL.h"
#include "application/Application.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "filesystem/File.h"
#include "windowing/amlogic/LockWait.h"
#include "jobs/JobManager.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <thread>
#include <vector>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/mem.h>
}

#include <amcodec/codec.h>

namespace
{
// CSysfsPath::Get<int>() hands back an uninitialised int when nothing could be
// read (a missing file sets failbit, not badbit): nullopt here instead
std::optional<int> aml_read_sysfs_int(const char* path)
{
  std::ifstream file(path);
  int value = 0;
  if (!(file >> value))
    return std::nullopt;
  return value;
}
} // namespace

int aml_get_cpufamily_id()
{
  static int aml_cpufamily_id = -1;
  if (aml_cpufamily_id == -1)
  {
    std::ifstream cpuinfo("/proc/cpuinfo");
    std::regex re(".*: (.*)$");

    for (std::string line; std::getline(cpuinfo, line);)
    {
      if (line.find("Serial") != std::string::npos)
      {
        std::smatch match;

        if (std::regex_match(line, match, re) && match.size() == 2)
        {
          std::ssub_match value = match[1];
          std::string cpu_family = value.str().substr(0, 2);
          try
          {
            aml_cpufamily_id = std::stoi(cpu_family, nullptr, 16);
          }
          catch (const std::exception&)
          {
            aml_cpufamily_id = -1;
          }
          break;
        }
      }
    }
  }
  return aml_cpufamily_id;
}

bool aml_test_hook([[maybe_unused]] const char* name)
{
#if defined(RP_TEST_HOOKS)
  static const bool announced = []
  {
    CLog::Log(LOGWARNING, "RP_TEST_HOOKS build: test switch files are honoured");
    return true;
  }();
  (void)announced;
  return XFILE::CFile::Exists(std::string("special://profile/") + name);
#else
  return false;
#endif
}

bool aml_presentation_validated()
{
  // test hook: a validated box runs as an unvalidated SoC does
  static const bool unvalidated = aml_test_hook("presentation_unvalidated");
  // the experimental setting's opt-in on another SoC, to collect test logs for adding it
  static const bool optIn = []
  {
    const int id = aml_get_cpufamily_id();
    if (id == AML_S6 || id == AML_G12B ||
        !XFILE::CFile::Exists("special://profile/presentation_validated"))
      return false;
    CLog::Log(LOGWARNING, "real_player presentation on {} by the experimental setting",
              aml_get_cpufamily_name(id));
    return true;
  }();
  const int id = aml_get_cpufamily_id();
  return !unvalidated && (id == AML_S6 || id == AML_G12B || optIn);
}

bool aml_graphics_plane_validated()
{
  // A311D2 (T7, Fire TV Cube 3) with the opt-in drew the GUI on the plane but
  // showed only the boot splash; graphicsplane 0 brought it back (2026-12-10)
  const int id = aml_get_cpufamily_id();
  return aml_presentation_validated() && (id == AML_S6 || id == AML_G12B);
}

namespace
{
std::atomic<bool> s_guiFallbackArmed{false};
struct SGuiRowSaved
{
  int width;
  int height;
  int subtitles;
  OVERSCAN overscan;
};
std::map<std::string, SGuiRowSaved> s_guiRowsSaved; // main only

bool GuiFallbackRow(int screenWidth, int screenHeight, float refreshRate)
{
  return screenWidth >= 3840 && screenHeight >= 2160 && refreshRate > 30.01f;
}

void ScaleGuiRow(RESOLUTION_INFO& info, int width, int height)
{
  const double sx = static_cast<double>(width) / info.iWidth;
  const double sy = static_cast<double>(height) / info.iHeight;
  info.Overscan.left = static_cast<int>(std::lround(info.Overscan.left * sx));
  info.Overscan.right = static_cast<int>(std::lround(info.Overscan.right * sx));
  info.Overscan.top = static_cast<int>(std::lround(info.Overscan.top * sy));
  info.Overscan.bottom = static_cast<int>(std::lround(info.Overscan.bottom * sy));
  info.iSubtitles = static_cast<int>(std::lround(info.iSubtitles * sy));
  info.iWidth = width;
  info.iHeight = height;
}
} // namespace

bool aml_gui_fallback_mode(int screenWidth, int screenHeight, float refreshRate)
{
  return s_guiFallbackArmed.load(std::memory_order_acquire) &&
         GuiFallbackRow(screenWidth, screenHeight, refreshRate);
}

bool aml_gui_native_for(bool settingNative, int screenWidth, int screenHeight, float refreshRate)
{
  return settingNative && !aml_gui_fallback_mode(screenWidth, screenHeight, refreshRate);
}

bool aml_gui_fallback_playing(bool playing, const char* why, int skipIndex)
{
  static const bool g12b = aml_get_cpufamily_id() == AML_G12B;
  const auto settings = CServiceBroker::GetSettingsComponent();
  if (!g12b || !settings)
    return false;
  const bool armed =
      playing &&
      settings->GetSettings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING) &&
      settings->GetAdvancedSettings()->m_gui1080pForHighRefreshVideo;
  if (armed == s_guiFallbackArmed.load(std::memory_order_acquire))
    return false;

  // set first: a row the probe makes meanwhile comes out of aml_mode_to_resolution sized for it
  s_guiFallbackArmed.store(armed, std::memory_order_release);
  CDisplaySettings& display = CDisplaySettings::GetInstance();
  int changed = 0;
  for (size_t i = RES_DESKTOP; i < display.ResolutionInfoSize(); i++)
  {
    RESOLUTION_INFO& info = display.GetResolutionInfo(i);
    if (!GuiFallbackRow(info.iScreenWidth, info.iScreenHeight, info.fRefreshRate) ||
        info.iWidth <= 0 || info.iHeight <= 0)
      continue;
    if (armed)
    {
      if (info.iWidth <= 1920 || static_cast<int>(i) == skipIndex)
        continue;
      s_guiRowsSaved[info.strId] = {info.iWidth, info.iHeight, info.iSubtitles, info.Overscan};
      ScaleGuiRow(info, 1920, 1080);
    }
    else
    {
      if (info.iWidth != 1920 || info.iHeight != 1080)
        continue;
      const auto saved = s_guiRowsSaved.find(info.strId);
      if (saved != s_guiRowsSaved.end())
      {
        info.iWidth = saved->second.width;
        info.iHeight = saved->second.height;
        info.iSubtitles = saved->second.subtitles;
        info.Overscan = saved->second.overscan;
      }
      else
        ScaleGuiRow(info, std::min(info.iScreenWidth, 3840), std::min(info.iScreenHeight, 2160));
    }
    changed++;
  }
  if (!armed)
    s_guiRowsSaved.clear();
  CLog::Log(LOGINFO, "GUIFALLBACK {} ({}): {} rows re-sized", armed ? "1920x1080 GUI" : "native GUI",
            why, changed);
  return changed > 0;
}

void aml_gui_fallback_row(int index)
{
  CDisplaySettings& display = CDisplaySettings::GetInstance();
  if (index < RES_DESKTOP || index >= static_cast<int>(display.ResolutionInfoSize()))
    return;
  RESOLUTION_INFO& info = display.GetResolutionInfo(index);
  if (!aml_gui_fallback_mode(info.iScreenWidth, info.iScreenHeight, info.fRefreshRate) ||
      info.iWidth <= 1920 || info.iHeight <= 0)
    return;
  s_guiRowsSaved[info.strId] = {info.iWidth, info.iHeight, info.iSubtitles, info.Overscan};
  ScaleGuiRow(info, 1920, 1080);
  CLog::Log(LOGINFO, "GUIFALLBACK 1920x1080 GUI (set): {}", info.strId);
}

void aml_gui_fallback_scale(RESOLUTION_INFO& res)
{
  if (aml_gui_fallback_mode(res.iScreenWidth, res.iScreenHeight, res.fRefreshRate) &&
      res.iWidth > 1920 && res.iHeight > 0)
    ScaleGuiRow(res, 1920, 1080);
}

static std::atomic<bool> s_knobForceProcess{false};

void aml_knob_force_process_init()
{
  constexpr const char* KNOB = "/sys/module/aml_media/parameters/knob_force_process";
  CSysfsPath knob{KNOB};
  if (!knob.Exists())
  {
    s_knobForceProcess = false;
    CLog::Log(LOGINFO, "KNOBFORCE knobForceProcess 0 (kernel unpatched: no knob_force_process)");
    return;
  }
  const bool off = XFILE::CFile::Exists("special://profile/knobforce_off");
  const bool validated = aml_presentation_validated();
  const int want = (!off && validated) ? 1 : 0;
  // written at every init, so a reboot or a Kodi restart always starts from our value. Called
  // just before W starts: a throw here must not escape (it would leave W unstarted)
  int got = -1;
  try
  {
    knob.Set(want);
    got = aml_read_sysfs_int(KNOB).value_or(-1);
  }
  catch (const std::exception& e)
  {
    CLog::Log(LOGWARNING, "KNOBFORCE write failed: {}", e.what());
  }
  s_knobForceProcess = want == 1 && got == 1;
  CLog::Log(got == want ? LOGINFO : LOGWARNING,
            "KNOBFORCE knobForceProcess {} (wrote {}, reads back {}; {})",
            s_knobForceProcess.load() ? 1 : 0, want, got,
            off ? "knobforce_off" : validated ? "validated SoC" : "SoC not validated");
}

bool aml_knob_force_process() { return s_knobForceProcess.load(); }

void aml_vc1_validated_init()
{
  const int id = aml_get_cpufamily_id();
  if (id != AML_T7)
  {
    CLog::Log(LOGINFO, "VC1VALIDATED not written on {} (the driver's own SoC list)",
              aml_get_cpufamily_name(id));
    return;
  }
  constexpr const char* PARAM = "/sys/module/amvdec_vc1/parameters/vc1_validated";
  CSysfsPath param{PARAM};
  if (!param.Exists())
  {
    CLog::Log(LOGINFO, "VC1VALIDATED not written (kernel unpatched: no vc1_validated)");
    return;
  }
  // latched by the driver at each decoder open, so the next VC-1 open takes it
  const bool optIn = aml_presentation_validated();
  const int want = optIn ? 1 : -1;
  int got = -2;
  try
  {
    param.Set(want);
    got = aml_read_sysfs_int(PARAM).value_or(-2);
  }
  catch (const std::exception& e)
  {
    CLog::Log(LOGWARNING, "VC1VALIDATED write failed: {}", e.what());
  }
  CLog::Log(got == want ? LOGINFO : LOGWARNING,
            "VC1VALIDATED vc1_validated {} on T7 (reads back {}; opt-in {})", want, got,
            optIn ? "on" : "off");
}

bool aml_geometrytick_validated()
{
  // 5.V3 (Q5 (b)): G12B joins after its look through VRROOM input 0.
  // 5.G-6: G12B listed; geometrytick_off is the exit on both
  return aml_presentation_validated();
}

bool aml_codec_speed_fix()
{
  // phase 5 step 5.C (P4-38, P5-1); A/B: special://profile/codecspeed_off
  return aml_presentation_validated() &&
         !XFILE::CFile::Exists("special://profile/codecspeed_off");
}

std::string aml_get_cpufamily_name(int cpuid)
{
  switch(cpuid)
  {
    case AML_G12A:
      return "G12A";
    case AML_G12B:
      return "G12B";
    case AML_SM1:
      return "SM1";
    case AML_SC2:
      return "SC2";
    case AML_T7:
      return "T7";
    case AML_S4:
      return "S4";
    case AML_S5:
      return "S5";
    case AML_S7:
      return "S7";
    case AML_S7D:
      return "S7D";
    case AML_S6:
      return "S6";
    default:
      {
        int resolved = aml_get_cpufamily_id();
        if (cpuid != resolved)
          return aml_get_cpufamily_name(resolved);
      }
  }
  return "Unknown";
}

static bool aml_support_vcodec_profile(const char *regex)
{
  int profile = 0;
  CRegExp regexp;
  regexp.RegComp(regex);
  std::string valstr;
  CSysfsPath vcodec_profile{"/sys/class/amstream/vcodec_profile"};
  if (vcodec_profile.Exists())
  {
    valstr = vcodec_profile.Get<std::string>().value_or("");
    profile = (regexp.RegFind(valstr) >= 0) ? 1 : 0;
  }

  return profile;
}

bool aml_support_hevc()
{
  static int has_hevc = -1;

  if (has_hevc == -1)
      has_hevc = aml_support_vcodec_profile("(\\bhevc\\b|\\bhevc_fb\\b):");

  return (has_hevc == 1);
}

bool aml_support_hevc_4k2k()
{
  static int has_hevc_4k2k = -1;

  if (has_hevc_4k2k == -1)
    has_hevc_4k2k = aml_support_vcodec_profile("(\\bhevc\\b|\\bhevc_fb\\b):(?!\\;).*(4k|8k)");

  return (has_hevc_4k2k == 1);
}

bool aml_support_hevc_8k4k()
{
  static int has_hevc_8k4k = -1;

  if (has_hevc_8k4k == -1)
    has_hevc_8k4k = aml_support_vcodec_profile("(\\bhevc\\b|\\bhevc_fb\\b):(?!\\;).*8k");

  return (has_hevc_8k4k == 1);
}

bool aml_support_hevc_oversize_dw()
{
  static int has_hevc_oversize_dw = -1;

  if (has_hevc_oversize_dw == -1)
    has_hevc_oversize_dw = aml_support_vcodec_profile("\\bhevc_oversize_dw\\b");

  return (has_hevc_oversize_dw == 1);
}

bool aml_support_hevc_10bit()
{
  static int has_hevc_10bit = -1;

  if (has_hevc_10bit == -1)
    has_hevc_10bit = aml_support_vcodec_profile("(\\bhevc\\b|\\bhevc_fb\\b):(?!\\;).*10bit");

  return (has_hevc_10bit == 1);
}

bool aml_support_h266()
{
  static int has_h266 = -1;

  if (has_h266 == -1)
    has_h266 = aml_support_vcodec_profile("\\bh266\\b:");

  return (has_h266 == 1);
}

bool aml_support_h264mvc()
{
  static int has_h264mvc = -1;

  if (has_h264mvc == -1)
    has_h264mvc = aml_support_vcodec_profile("\\bh264mvc:");

  return (has_h264mvc == 1);
}

bool aml_support_hevc_mv_pair()
{
  static int has_hevc_mv_pair = -1;

  if (has_hevc_mv_pair == -1)
    has_hevc_mv_pair = aml_support_vcodec_profile("\\bhevc_mv_pair:");

  return (has_hevc_mv_pair == 1);
}

int aml_hevc_mv_pair_double_write(const CDVDStreamInfo& hints, bool support3d)
{
  if (hints.codec != AV_CODEC_ID_HEVC || hints.cryptoSession || !support3d ||
      hints.stereo_mode != "block_lr" || !aml_support_hevc_mv_pair())
    return 0;
  if (hints.width == 3840 && hints.height == 2160)
    return 4;
  if (hints.width == 1920 && (hints.height == 1080 || hints.height == 1088))
    return 1;
  return 0;
}

AML_SUPPORT_H264_4K2K aml_support_h264_4k2k()
{
  static AML_SUPPORT_H264_4K2K has_h264_4k2k = AML_SUPPORT_H264_4K2K_UNINIT;

  if (has_h264_4k2k == AML_SUPPORT_H264_4K2K_UNINIT)
  {
    has_h264_4k2k = AML_NO_H264_4K2K;

    if (aml_support_vcodec_profile("(\\bh264\\b|\\bmh264\\b):4k"))
      has_h264_4k2k = AML_HAS_H264_4K2K_SAME_PROFILE;
    else if (aml_support_vcodec_profile("\\bh264_4k2k\\b:"))
      has_h264_4k2k = AML_HAS_H264_4K2K;
  }
  return has_h264_4k2k;
}

bool aml_support_vp9()
{
  static int has_vp9 = -1;

  if (has_vp9 == -1)
    has_vp9 = aml_support_vcodec_profile("(\\bvp9\\b|\\bvp9_fb\\b):(?!\\;).*compressed");

  return (has_vp9 == 1);
}

bool aml_support_av1()
{
  static int has_av1 = -1;

  if (has_av1 == -1)
    has_av1 = aml_support_vcodec_profile("(\\bav1\\b|\\bav1_fb\\b):(?!\\;).*compressed");

  return (has_av1 == 1);
}

bool aml_support_avs2()
{
  static int has_avs2 = -1;

  if (has_avs2 == -1)
    has_avs2 = aml_support_vcodec_profile("(\\bavs2\\b|\\bavs2_fb\\b):(?!\\;).*compressed");

  return (has_avs2 == 1);
}

bool aml_support_avs3()
{
  static int has_avs3 = -1;

  if (has_avs3 == -1)
    has_avs3 = aml_support_vcodec_profile("\\bavs3\\b:(?!\\;).*compressed");

  return (has_avs3 == 1);
}

bool aml_support_dolby_vision()
{
  static int support_dv = -1;

  // Only memoize a *positive* determination. A negative or not-ready reading is
  // left uncached so a boot-time race -- dovi.ko still coming up when the window
  // system first probes -- cannot latch the box as non-DV and hide every Dolby
  // Vision setting (VS10 / VSVDB / Smart CMv4.0 / L5) for the whole session.
  if (support_dv != 1)
  {
    // The first probe drives the one-time DV settings-visibility decision in
    // CWinSystemAmlogic::InitWindowSystem, so give a SoC node that exists but is
    // not yet reporting full support a brief, bounded chance to settle. A box
    // with no amdolby_vision node at all is genuinely non-DV -- don't stall boot.
    static bool first_probe = true;
    const int max_wait_ms = first_probe ? 1000 : 0;
    int waited = 0;

    support_dv = 0;
    for (;;)
    {
      CSysfsPath support_info{"/sys/class/amdolby_vision/support_info"};
      if (!support_info.Exists())
        break;

      const auto val = aml_read_sysfs_int("/sys/class/amdolby_vision/support_info");
      if (val.has_value() && (val.value() & 7) == 7)
      {
        support_dv = 1;
        CSysfsPath ko_info{"/sys/class/amdolby_vision/ko_info"};
        if (ko_info.Exists())
          CLog::Log(LOGINFO, "Amlogic Dolby Vision info: {}", ko_info.Get<std::string>().value_or("").c_str());
        break;
      }

      if (waited >= max_wait_ms)
      {
        CLog::Log(LOGINFO, "aml_support_dolby_vision: SoC support_info not ready "
                           "after {}ms (value {}) - treating as non-DV for now",
                  waited, val.has_value() ? val.value() : -1);
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      waited += 100;
    }
    first_probe = false;
  }

  return (support_dv == 1);
}

bool aml_dolby_vision_enabled()
{
  MAINCOUPLING_ACCESSOR("aml_dolby_vision_enabled");
  bool dv_user_enabled(!OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISABLE));

  bool dv_enabled = (!!aml_support_dolby_vision() &&
                     DISPLAYSTATE::Dv(static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem())
                                          ->GetAmlDisplay()
                                          ->aml_display_support_dv()));

  return ((dv_enabled && !!dv_user_enabled) == 1);
}

bool aml_dv_core_active()
{
  MAINCOUPLING_ACCESSOR("aml_dv_core_active");
  // True when the Dolby Vision core will actually process this stream, INCLUDING
  // the VS10 path on a non-DV display (box supports DV, the user hasn't disabled
  // DV, and either the display advertises DV or a non-bypass VS10 mode is
  // pending). Mirrors the dv_enable decision in CAMLCodec::OpenDecoder so the
  // BL+EL merge and RPU handling stay consistent with whether the core runs.
  const bool dv_user_enabled(!OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISABLE));
  if (!aml_support_dolby_vision() || !dv_user_enabled)
    return false;
  return aml_display_support_dv() ||
         aml_dv_get_vs10_pending() != DOLBY_VISION_OUTPUT_MODE_BYPASS;
}

bool aml_dv_lldv_output_active()
{
  // Player-led is signalled to the sink as low-latency DV (dolby_vision_ll_policy
  // = LL_YUV422, see CAMLCodec::OpenDecoder). It only actually reaches the wire as
  // DV when VS10 is leaving the output as Dolby Vision - a VS10 conversion to
  // HDR10/SDR carries no DV signal at all, so none of the LLDV constraints apply.
  if (OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) != AML_DV_PLAYER_LED)
    return false;
  const unsigned int mode = aml_dv_get_vs10_pending();
  return mode != DOLBY_VISION_OUTPUT_MODE_HDR10 &&
         mode != DOLBY_VISION_OUTPUT_MODE_SDR10 &&
         mode != DOLBY_VISION_OUTPUT_MODE_SDR8;
}

bool aml_dv_tvled_output_active()
{
  // Mirror of aml_dv_lldv_output_active for the other LED mode. Same VS10
  // caveat: a conversion to HDR10/SDR carries no DV signal, so the sink never
  // sees the RPU and nothing that rewrites it can reach the display.
  if (OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) != AML_DV_TV_LED)
    return false;
  const unsigned int mode = aml_dv_get_vs10_pending();
  return mode != DOLBY_VISION_OUTPUT_MODE_HDR10 &&
         mode != DOLBY_VISION_OUTPUT_MODE_SDR10 &&
         mode != DOLBY_VISION_OUTPUT_MODE_SDR8;
}

bool aml_dv_source_engages_core()
{
  MAINCOUPLING_ACCESSOR("aml_dv_source_engages_core");
  // Whether a Dolby Vision *source* will be processed by the DV core: natively on
  // a DV-capable display, or VS10-converted (HDR10/SDR) on a non-DV display.
  // Unlike aml_dolby_vision_enabled() this does NOT require a DV display, so a
  // profile-7 FEL title still gets BL+EL reconstruction + VS10 tone-mapping
  // instead of playing base-layer-only. Reads the DV-source VS10 SETTING, not the
  // per-stream pending (aml_dv_core_active), because the demuxer classifies
  // streams before VideoPlayer resolves the pending mode.
  const bool dv_user_enabled(!OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISABLE));
  if (!aml_support_dolby_vision() || !dv_user_enabled)
    return false;
  return aml_display_support_dv() ||
         aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV) !=
           DOLBY_VISION_OUTPUT_MODE_BYPASS;
}

bool aml_convert_to_dv_by_vs_engine(StreamHdrType hdrType)
{
  MAINCOUPLING_ACCESSOR("aml_convert_to_dv_by_vs_engine");
  bool dv_user_enabled(!OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISABLE));
  bool user_convert_to_dv;

  if (hdrType == StreamHdrType::HDR_TYPE_NONE)
    user_convert_to_dv = OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_SDR2DV);
  else
    user_convert_to_dv = OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_HDR2DV);

  bool convert_to_dv =
      (!!aml_support_dolby_vision() &&
       DISPLAYSTATE::Dv(static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem())
                            ->GetAmlDisplay()
                            ->aml_display_support_dv()));

  return ((convert_to_dv && !!user_convert_to_dv && !!dv_user_enabled) == 1);
}

// --- Dolby Vision VS10 engine ------------------------------------------------
// The VS10 engine forces the amdolby_vision output mode so incoming HDR flavors
// are converted to a chosen output. CE22 drives this the same way its native
// SDR2DV/HDR2DV conversion does (see CAMLCodec::OpenDecoder/CloseDecoder):
// dolby_vision_enable=Y, dolby_vision_policy=AMDV_FORCE_OUTPUT_MODE, then the
// amdolby_vision/dv_mode node with the kernel's (mode + 1) % 6 encoding. The
// module params live under aml_media on CE22 (driver is linked into aml_media.ko).
#define AMDV_FOLLOW_SOURCE      (unsigned int)(1)
#define AMDV_FORCE_OUTPUT_MODE  (unsigned int)(2)

bool aml_display_support_dv()
{
  MAINCOUPLING_ACCESSOR("aml_display_support_dv");
  // Upstream (7d666eb448) moved the display's Dolby Vision verdict off this free
  // function and onto CAMLDisplay, and (7f2c51e677) dropped the static latch so it
  // is re-read live on every call. Both are adopted; this forwarder exists so the
  // fork's call sites - 13 of them across the demuxer, player, codec and Blu-ray
  // input layers - keep a short call and do not each have to pull in the windowing
  // header. Null-checked because it is reachable before the window system exists.
  auto* winSystem = static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem());
  if (!winSystem || !winSystem->GetAmlDisplay())
    return false;
  return DISPLAYSTATE::Dv(winSystem->GetAmlDisplay()->aml_display_support_dv());
}

bool aml_display_support_3d()
{
  MAINCOUPLING_ACCESSOR("aml_display_support_3d");
  // Same relocation as aml_display_support_dv() above (upstream 7d666eb448) - the
  // fork still calls this from CDVDInputStreamBluray when deciding whether a disc's
  // 3D playlists are usable on the connected display.
  auto* winSystem = static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem());
  if (!winSystem || !winSystem->GetAmlDisplay())
    return false;
  return DISPLAYSTATE::Support3d(winSystem->GetAmlDisplay()->aml_display_support_3d());
}

bool aml_display_support_hdr_pq()
{
  bool support = false;
  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  if (hdr_cap.Exists())
    support = (hdr_cap.Get<std::string>().value().find("SMPTE ST 2084: 1") != std::string::npos);
  return DISPLAYSTATE::HdrPq(support);
}

bool aml_display_support_hdr_hlg()
{
  bool support = false;
  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  if (hdr_cap.Exists())
    support = (hdr_cap.Get<std::string>().value().find("Hybrid Log-Gamma: 1") != std::string::npos);
  return DISPLAYSTATE::HdrHlg(support);
}

bool aml_display_support_hdr10plus()
{
  bool support = false;
  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  if (hdr_cap.Exists())
    support = (hdr_cap.Get<std::string>().value().find("HDR10Plus Supported: 1") != std::string::npos);
  return DISPLAYSTATE::Hdr10Plus(support);
}

AMLHdmiAudioCaps aml_get_hdmi_audio_caps()
{
  AMLHdmiAudioCaps caps;

  CSysfsPath aud_cap{"/sys/class/amhdmitx/amhdmitx0/aud_cap"};
  if (!aud_cap.Exists())
    return caps;
  // Get() returns nullopt if the read fails despite Exists() (racing sink
  // disconnect); report "no data" rather than throwing at disc open.
  const std::optional<std::string> capRead = aud_cap.Get<std::string>();
  if (!capRead.has_value())
    return caps;
  const std::string& cap = *capRead;
  // an EXISTING but empty/whitespace node is the same renegotiation race as
  // a failed read: treating it as valid collapsed PSR15 to LPCM-only for the
  // whole disc session (review finding F8) - fail open instead
  if (cap.find_first_not_of(" \t\r\n") == std::string::npos)
  {
    CLog::Log(LOGWARNING,
              "aml_get_hdmi_audio_caps: aud_cap present but empty (HDMI renegotiation?) - "
              "treating as unavailable");
    return caps;
  }
  caps.valid = true;

  // Max channels the sink advertises on one SAD line. 0 = no line,
  // -1 = line without a channel field. HDMI audio tops out at 8 channels
  // (3-bit EDID field), so a single digit precedes " ch".
  auto chanOf = [](const std::string& line) -> int {
    const std::size_t chp = line.find(" ch");
    if (chp == std::string::npos || chp == 0)
      return -1;
    const char d = line[chp - 1];
    return (d >= '0' && d <= '9') ? (d - '0') : -1;
  };
  // aud_cap is one line per short-audio-descriptor: "<CodingType>, <N> ch,
  // <freqs>, ...". A sink can advertise SEVERAL SADs of one coding type
  // (classically PCM 2ch + PCM 8ch), so accumulate the best channel count
  // over every line beginning with `token` (unknown -1 dominates as "assume
  // surround"), and latch `flag` if any matching line contains flagToken.
  // Tokens keep their trailing comma where a bare prefix would also match a
  // different line: "DTS," vs "DTS-HD", and "MAT," vs the
  // "MAT_PCM_48kHz_only:" line of the Dolby vendor-specific block the kernel
  // appends for DV sinks.
  auto scan = [&cap, &chanOf](const char* token, const char* flagToken = nullptr,
                              bool* flag = nullptr) -> int {
    const std::size_t tlen = std::char_traits<char>::length(token);
    int best = 0;
    std::size_t pos = 0;
    while (pos < cap.size())
    {
      const std::size_t eol = cap.find('\n', pos);
      const std::string line =
          cap.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
      const std::size_t nb = line.find_first_not_of(" \t");
      if (nb != std::string::npos && line.compare(nb, tlen, token) == 0)
      {
        const int ch = chanOf(line);
        if (best == 0)
          best = ch;
        else if (ch < 0 || best < 0)
          best = -1;
        else if (ch > best)
          best = ch;
        if (flag && flagToken && line.find(flagToken) != std::string::npos)
          *flag = true;
      }
      if (eol == std::string::npos)
        break;
      pos = eol + 1;
    }
    return best;
  };

  // 192 can only appear in a PCM line's sample-rate list (the line ends in
  // bit depths, not bit rates); "/ATMOS" on the DD+ line = the sink takes the
  // Atmos (JOC) substream.
  caps.pcm_ch = scan("PCM", "192", &caps.pcm_192k);
  caps.truehd_ch = scan("MAT,");
  caps.ddp_ch = scan("Dolby_Digital+", "ATMOS", &caps.ddp_atmos);
  caps.ac3_ch = scan("AC-3");
  caps.dtshd_ch = scan("DTS-HD");
  caps.dts_ch = scan("DTS,");
  return caps;
}

// VS10 output mode resolved at stream-open and consumed in CAMLCodec::OpenDecoder.
static std::atomic<unsigned int> s_vs10_pending_mode{DOLBY_VISION_OUTPUT_MODE_BYPASS};
void aml_dv_set_vs10_pending(unsigned int mode) { s_vs10_pending_mode = mode; }
unsigned int aml_dv_get_vs10_pending() { return s_vs10_pending_mode; }

// The video-plane output mode CAMLCodec::OpenDecoder actually resolved for the
// current stream (after VS10 tunnel resolution and non-DV-display coercion), or
// BYPASS when the DV core is not forcing an output (native SDR/HDR10/HLG). The
// GUI/OSD PQ-encoding gate in CRendererAML::Configure reads this so it follows
// the real output the sink receives (PQ for IPT/IPT_TUNNEL/HDR10, SDR for
// SDR10/SDR8) instead of guessing from the source hdrType + display capability.
// Atomic: written on the player thread from CAMLCodec::Open/CloseDecoder, read on
// the render thread (CRendererAML::Configure) and per output picture from
// CRendererAML::ConfigChanged.
static std::atomic<unsigned int> s_dv_output_mode{DOLBY_VISION_OUTPUT_MODE_BYPASS};
void aml_dv_set_output_mode(unsigned int mode, DISPLAYSTATE::DvWriter writer)
{
  const unsigned int old = s_dv_output_mode.exchange(mode);
  // 5.G2 GT-2: before the OutputChanged post, so main's re-encode finds it published
  DISPLAYSTATE::PublishRegimeDvMode(mode, writer);
  DISPLAYSTATE::PublishDvMode(old, mode, writer);
}
unsigned int aml_dv_get_output_mode() { return s_dv_output_mode; }

// Keep the OSD graphics peak in step with the output mode, matching the
// decoder-open path: the slider only applies to VS10 HDR10 output, and a
// nonzero amdv_graphic_max overrides the kernel's per-format graphics table
// for EVERY mode, so it must be cleared when leaving HDR10 output.
static void aml_dv_apply_osd_brightness(unsigned int mode)
{
  if (mode == DOLBY_VISION_OUTPUT_MODE_HDR10)
    aml_dv_set_hdr10_osd_brightness(OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_OSD_BRIGHTNESS));
  else
    aml_dv_set_hdr10_osd_brightness(0);
}

// Under follow-source the kernel's policy picks the output from the source format
// (amdv_policy_process_v2_stb: a DV source stays DV, HDR10/HLG keep the DV core
// running in HDR10 mode on an HDR display, SDR and HDR10+ bypass it), so publish
// what it resolved instead of predicting it. The dv_mode write runs that policy
// synchronously (set_amdv_mode), so the result is readable as soon as it returns.
static void aml_dv_publish_follow_source_mode(bool dvEnabled)
{
  // With the core disabled there is nothing to follow: native passthrough.
  const unsigned int mode =
      dvEnabled ? aml_dv_dolby_vision_mode() : DOLBY_VISION_OUTPUT_MODE_BYPASS;
  if (mode > DOLBY_VISION_OUTPUT_MODE_BYPASS)
    return;

  aml_dv_set_output_mode(mode, DISPLAYSTATE::DV_WRITER_VS10_FOLLOW);
  aml_dv_apply_target_overrides(mode);
  aml_dv_apply_osd_brightness(mode);
  CLog::Log(LOGINFO, "AMLUtils::aml_dv_set_vs10_mode - follow source resolved to output mode {}",
            mode);
}

// True when the DV output we are about to present needs a wire format the HDMI
// link is not currently carrying.
//
// The DRM mode string carries resolution and refresh rate only - never colour
// space or bit depth. Those are chosen by the kernel's
// meson_hdmitx_decide_color_attr(), which runs only when a DRM commit actually
// happens. Our modeset gate skips the commit whenever the mode string is
// unchanged (the BD-J black fix), so a DV stream starting at the refresh rate
// the GUI already uses never gets its wire format decided: the link stays on the
// GUI's 422,12bit while hdmitx sets the AVI InfoFrame to RGB DV-Std. The sink
// then receives a Dolby VSIF over a 12-bit 422 link and shows black, with decode
// and the DV core both perfectly healthy (measured on an AM9 Pro 2026-08-30 -
// deterministic from a cold boot, since the GUI comes up 422,12bit).
//
// TV-led DV tunnels as RGB/444 8-bit; LLDV (player-led) as YUV422 12-bit. Report
// a mismatch so the caller forces the commit that re-decides the attr. This can
// only fire on a DV engage whose wire is actually wrong - not on a menu segment
// swap, where the disc-session latch holds DV engaged and the wire already
// correct, so the mode-string skip keeps working exactly as designed.
// True when the DV output is low-latency (player-led), which tunnels as YUV422
// 12-bit; TV-led (standard) DV tunnels as YUV444/RGB 8-bit.
bool aml_dv_wire_format_is_lldv()
{
  return OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) == AML_DV_PLAYER_LED;
}

bool aml_dv_wire_format_mismatch()
{
  const unsigned int mode = aml_dv_get_output_mode();
  if (mode != DOLBY_VISION_OUTPUT_MODE_IPT && mode != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
    return false;

  CSysfsPath config{"/sys/class/amhdmitx/amhdmitx0/config"};
  if (!config.Exists())
    return false;

  const std::string cfg = config.Get<std::string>().value();
  const bool player_led = (OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) == AML_DV_PLAYER_LED);

  // One-line digest of what the link is actually carrying. The node opens
  // "Colour depth: N-bit\nColourspace: X\nColour range: ...", and a wire that
  // satisfies this check is exactly as interesting as one that does not: a
  // wrongly-satisfied check is otherwise invisible, because the caller then
  // simply does nothing.
  std::string wire = cfg.substr(0, cfg.find("Colour range"));
  StringUtils::Replace(wire, '\n', ' ');
  StringUtils::Trim(wire);

  const bool wire_ok = player_led ? (cfg.find("Colour depth: 12-bit") != std::string::npos)
                                  : (cfg.find("Colour depth: 8-bit") != std::string::npos);
  if (!wire_ok)
    CLog::Log(LOGINFO, "aml_dv_wire_format_mismatch: DV output mode {} needs a {} link, "
              "current wire is not ({}) - forcing the modeset that re-decides it",
              mode, player_led ? "YUV422 12-bit" : "RGB/444 8-bit", wire);
  else
    CLog::Log(LOGDEBUG, "aml_dv_wire_format_mismatch: DV output mode {} already on its "
              "{} link ({})", mode, player_led ? "YUV422 12-bit" : "RGB/444 8-bit", wire);
  return !wire_ok;
}

// Disc-session DV latch (see AMLUtils.h). Set/cleared by CDVDInputStreamBluray
// open/close, consumed by CVideoPlayer::OpenStream when resolving VS10.
static std::atomic<bool> s_dv_disc_session{false};
// Serialises the disc-session engage (GUI thread, from CreateNewWindow) against
// the release and the session end (player thread). Each is a check followed by
// ordered sysfs writes; unserialised, a release running inside an engage saw
// "not engaged yet" and returned, and the engage then finished - forcing DV
// output and the VSIF hold onto a native HDR10 title (the known black screen),
// or leaving forced DV behind after the session. Recursive because ending the
// session runs the release.
static std::recursive_mutex s_dv_disc_mutex;
// atomic: written on the CVideoPlayer thread, read from CAMLCodec::Open/CloseDecoder
// on the CVideoPlayerVideo thread (the in-playback codec-reopen path). Every
// session guard keys on this read.
static std::atomic<bool> s_dv_disc_engaged = false;
// Requested by aml_dv_pre_engage_disc_session(), applied by the first mode set
// that carries a DV picture. atomic: requested on the player thread, applied on
// the GUI thread (CreateNewWindow).
static std::atomic<bool> s_dv_disc_engage_pending{false};
// The engage applied for a file (no disc session). atomic: applied on the GUI
// thread, read and released on the video thread.
static std::atomic<bool> s_dv_file_engaged{false};
static void aml_dv_set_disc_session_now(bool active)
{
  std::unique_lock lock(s_dv_disc_mutex);
  const bool wasActive = s_dv_disc_session;
  s_dv_disc_session = active;
  if (!active)
    s_dv_disc_engage_pending = false;
  // Session over with the DV output engage still applied (e.g. stopped on a
  // DV segment): restore follow-source so the desktop/next playback signals
  // its own format instead of inheriting a forced DV output.
  if (wasActive && !active && s_dv_disc_engaged)
    aml_dv_release_disc_engage();
  // Kernel-side VSIF hold (amdv patch 0002): while the session is active,
  // every segment outputs DV (menus VS10-mapped, features native), so the
  // DOVI->SDR HDMI teardown at each decoder swap's no-source gap is a false
  // transition - the sink re-locks for seconds and swallows the start of
  // every title. Holding keeps the Dolby VSIF latched across the gaps; the
  // clear at disc close releases the normal SDR transition.
  CSysfsPath hold{"/sys/module/aml_media/parameters/dolby_vision_vsif_hold"};
  if (hold.Exists())
    hold.Set(active ? 'Y' : 'N');
  else if (active)
    // fork build on a stock/unpatched kernel: without the hold the DV output
    // silently reverts to per-segment VSIF drops (a multi-second sink
    // re-lock per menu<->title transition) - say so ONCE so field logs
    // explain the behavior instead of looking like a regression
    CLog::Log(LOGWARNING,
              "aml_dv_set_disc_session: kernel lacks dolby_vision_vsif_hold - "
              "per-segment DV signal drops will occur (kernel patch 0002 missing)");
  // A live VSVDB max-lum injection is held across in-session decoder closes
  // (CAMLCodec::CloseDecoder skips the clear while the session is active);
  // releasing the session performs the deferred clear so the desktop/other
  // apps see the panel's real EDID again.
  if (wasActive && !active)
    aml_dv_clear_vsvdb();
}

void aml_dv_set_disc_session(bool active)
{
  OUTPUT::COutputWorker::Get().Run(
      OUTPUT::Lane::DECODER, active ? "disc session open" : "disc session end",
      [active] { aml_dv_set_disc_session_now(active); }, 0, std::chrono::milliseconds(1000));
}
bool aml_dv_disc_session() { return s_dv_disc_session; }

// Session mode-hold (review §B / Sony report): while the CURRENT segment is
// menu-domain video inside a disc session, the resolution chooser keeps the
// incumbent display mode instead of re-clocking HDMI for the menu's refresh
// rate (a 59.94 menu on a 23.976 feature disc otherwise re-trains the sink
// at every menu<->title jump; menus tolerate cadence, a re-lock is worse).
// Set per-segment by CVideoPlayer::OpenStream, consumed by
// CRenderManager's resolution selection. atomic: written on the player
// thread, read wherever resolution is chosen.
static std::atomic<bool> s_disc_mode_hold{false};
void aml_set_disc_mode_hold(bool hold)
{
  if (s_disc_mode_hold.exchange(hold) != hold)
    CLog::Log(LOGDEBUG, "aml_set_disc_mode_hold: display mode hold {}",
              hold ? "ENGAGED (menu-domain segment)" : "released");
}
bool aml_disc_mode_hold() { return s_disc_mode_hold.load(); }

static bool s_frac_reclock_request = false;
void aml_set_frac_reclock_request(bool request) { s_frac_reclock_request = request; }
bool aml_frac_reclock_request() { return s_frac_reclock_request; }

// Has this disc session established a resolution from the disc's own content yet?
// Cleared at player teardown, set by the first held segment that picks one. atomic
// for the same reason as s_disc_mode_hold: written on the player thread, read
// wherever the resolution is chosen (render thread).
static std::atomic<bool> s_disc_mode_anchored{false};
bool aml_disc_mode_anchored() { return s_disc_mode_anchored.load(); }
void aml_set_disc_mode_anchored(bool anchored) { s_disc_mode_anchored = anchored; }

static void aml_dv_engage_disc_session_now()
{
  // Mirrors the DV-enable writes CAMLCodec::OpenDecoder performs per stream
  // (same values; the codec's later writes are idempotent).
  CSysfsPath("/sys/module/aml_media/parameters/dolby_vision_enable", 'Y');
  aml_dv_apply_vsvdb();
  const bool playerLed = OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) == AML_DV_PLAYER_LED;
  CSysfsPath ll_policy{"/sys/module/aml_media/parameters/dolby_vision_ll_policy"};
  if (ll_policy.Exists())
    ll_policy.Set(playerLed ? 1u /* DOLBY_VISION_LL_YUV422 */
                            : 0u /* DOLBY_VISION_LL_DISABLE */);
  CSysfsPath("/sys/module/aml_media/parameters/dolby_vision_policy",
             2u /* AMDV_FORCE_OUTPUT_MODE */);
  const unsigned int mode = aml_dv_resolve_tunnel_mode(DOLBY_VISION_OUTPUT_MODE_IPT);
  CSysfsPath("/sys/class/amdolby_vision/dv_mode", (mode + 1) % 6);
  if (s_dv_disc_session)
    s_dv_disc_engaged = true;
  else
    s_dv_file_engaged = true;
  // Mixed disc coming back from a released (non-DV) title: re-arm the session
  // VSIF hold that the release dropped. Idempotent at disc open, where
  // aml_dv_set_disc_session(true) has just armed it.
  if (s_dv_disc_session)
  {
    CSysfsPath hold{"/sys/module/aml_media/parameters/dolby_vision_vsif_hold"};
    if (hold.Exists())
      hold.Set('Y');
  }
  CLog::Log(LOGINFO, "aml_dv_pre_engage_disc_session: DV output engaged "
            "({} led)", playerLed ? "player" : "TV");
}

void aml_dv_pre_engage_disc_session()
{
  // Not now: engaging here raises the Dolby VSIF at the display mode the GUI is
  // in, and the first DV picture always gets a mode set of its own (the window's
  // HDR type changes, so CreateNewWindow forces one even at an unchanged
  // refresh rate). The sink then locks twice - into DV at the GUI's rate, and
  // again ~1s later at the film's (Halo S2, 60Hz -> 24p). Until that mode set
  // the decoder raises DV by itself, so the kernel still picks the DV wire for
  // it; the session guards take over from the mode set on.
  if (!s_dv_disc_engage_pending.exchange(true))
    CLog::Log(LOGINFO, "aml_dv_pre_engage_disc_session: DV output engage deferred "
              "to the first DV mode set");
}

static void aml_dv_engage_pending_disc_session_now()
{
  std::unique_lock lock(s_dv_disc_mutex);
  // re-check under the lock: a release or session end may have cleared it
  if (!s_dv_disc_engage_pending)
    return;
  s_dv_disc_engage_pending = false;
  // the stream's own resolved output (CAMLCodec::OpenDecoder) decides: a DV
  // title the user converts to HDR10/SDR (vs10.dv) must not be forced back to DV
  const unsigned int mode = aml_dv_get_output_mode();
  if (mode != DOLBY_VISION_OUTPUT_MODE_IPT && mode != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
  {
    CLog::Log(LOGINFO, "aml_dv_pre_engage_disc_session: stream outputs mode {}, not DV - "
              "disc engage not applied", mode);
    return;
  }
  if (!s_dv_disc_engaged && !s_dv_file_engaged)
    aml_dv_engage_disc_session_now();
}

bool aml_dv_engage_pending_disc_session(bool dvPicture, std::function<void()> then)
{
  if (!s_dv_disc_engage_pending || !dvPicture)
    return false;
  OUTPUT::COutputWorker& w = OUTPUT::COutputWorker::Get();
  // codec_dv #2 (12-12): main's CreateNewWindow (W up, mode sets on main: outputdrive_off,
  // displaystate_off, no coordinator) posts the engage instead of waiting behind V's DECODER
  // jobs. SETTINGS is FIFO, so it still follows anything main queued before; the job re-checks
  // the pending flag under s_dv_disc_mutex, so a release or session end in between wins. On W
  // and with W down it runs here, as Run did
  if (!w.OnWorker() &&
      w.PostIfRunning(OUTPUT::Lane::SETTINGS, "disc engage",
                      [then = std::move(then)]
                      {
                        aml_dv_engage_pending_disc_session_now();
                        if (then)
                          then();
                      }))
  {
    CLog::Log(LOGINFO, "aml_dv_engage_pending_disc_session: engage posted to W (not waited)");
    return true;
  }
  aml_dv_engage_pending_disc_session_now();
  return false;
}

bool aml_dv_disc_engage_pending() { return s_dv_disc_engage_pending.load(); }

void aml_dv_request_file_engage()
{
  if (!s_dv_disc_engage_pending.exchange(true))
    CLog::Log(LOGINFO, "aml_dv_request_file_engage: DV output engage deferred to the "
              "file's mode set");
}

// The ordered DV teardown. Shared by the disc-session release and by the
// stale-session recovery at startup, because getting this order wrong is what
// leaves a sink latched in DV over SDR pixels with no way back but a reboot.
static void dv_teardown_to_bypass()
{
  // 1. Drop the hold first, so the DOVI->SDR transition is allowed to be emitted
  //    rather than swallowed by patch 0002.
  CSysfsPath hold{"/sys/module/aml_media/parameters/dolby_vision_vsif_hold"};
  if (hold.Exists())
    hold.Set('N');

  // 2. The core must be enabled for any of the rest to take: set_amdv_mode()
  //    returns early on !dolby_vision_enable, and amdolby_vision_proc() - which
  //    drives the whole transition - is gated on is_amdv_enable(). Idempotent
  //    when it is already up, which is the normal case here.
  CSysfsPath("/sys/module/aml_media/parameters/dolby_vision_enable", 'Y');

  // 3. FORCE, *before* the mode write and not after. set_amdv_mode() does not
  //    use the value passed to it: it hands the mode to amdv_policy_process(),
  //    which under AMDV_FOLLOW_SOURCE re-derives it from the current source
  //    format - still DOVI here - and hands back IPT_TUNNEL, so a BYPASS written
  //    under follow-source changes nothing at all. Only the FORCE branch honours
  //    the requested mode.
  CSysfsPath("/sys/module/aml_media/parameters/dolby_vision_policy",
             AMDV_FORCE_OUTPUT_MODE);
  CSysfsPath("/sys/class/amdolby_vision/dv_mode",
             (DOLBY_VISION_OUTPUT_MODE_BYPASS + 1) % 6);

  // 4. Let the transition actually happen before pulling the core out from under
  //    it. The kernel's bypass branch needs MAX_TRANSITION_DELAY vsyncs before it
  //    emits send_hdmi_pkt(FORMAT_SDR) and calls enable_amdv(0) - and
  //    enable_amdv(0) is what runs patch 0005's hold clear and powers the core
  //    down. Disabling immediately stops amdolby_vision_proc() being called at
  //    all, so none of that ever runs: the VSIF stays latched and only a reboot
  //    clears it. Six vsyncs at 23.976 is 250ms, and a 24p title has just closed,
  //    so the bound has to clear that with room.
  constexpr const char* DV_STATUS = "/sys/module/aml_media/parameters/dolby_vision_status";
  CSysfsPath dv_status{DV_STATUS};
  if (!dv_status.Exists())
  {
    // Without the status we cannot tell whether the transition completed, and
    // the step below disables the core regardless - say so rather than fail mute.
    CLog::Log(LOGWARNING, "aml_dv_release_disc_engage: no dolby_vision_status - "
                          "cannot confirm the SDR transition before disabling DV");
  }
  else
  {
    // value_or(-1), NOT (0): a failed read must keep us waiting, because 0 is
    // "the teardown finished" and falling through on a read error lands on
    // exactly the branch that strands the VSIF.
    const auto start = std::chrono::steady_clock::now();
    while (aml_read_sysfs_int(DV_STATUS).value_or(-1) != 0 &&
           (std::chrono::steady_clock::now() - start) < std::chrono::milliseconds(400))
      usleep(10000);
    if (aml_read_sysfs_int(DV_STATUS).value_or(-1) != 0)
      CLog::Log(LOGWARNING, "aml_dv_release_disc_engage: DV core still busy after "
                            "400ms - the SDR transition may not have been emitted, "
                            "sink could stay DV-latched");
  }

  // 5. Only now hand the policy back and take the core down.
  CSysfsPath("/sys/module/aml_media/parameters/dolby_vision_policy",
             AMDV_FOLLOW_SOURCE);
  CSysfsPath("/sys/module/aml_media/parameters/dolby_vision_enable", 'N');

}


// Recover a disc session that never got its teardown - a Kodi crash, an OOM
// kill, or the JVM SIGABRT this box is known to hit on shutdown after BD-J.
//
// While the session holds DV engaged, CloseDecoder skips its own teardown, so
// aml_dv_release_disc_engage() is the ONLY path that reaches enable_amdv(0) -
// which is also the only thing that runs the kernel's own vsif-hold self-heal
// (patch 0005). If the process dies before it runs, the hold stays set, the mode
// stays at IPT_TUNNEL and the sink stays DV-latched over SDR/GUI pixels: black
// or corrupt on everything, surviving a Kodi restart and an HDMI power cycle.
// Before this ran at every segment close, so the window was small; now it is the
// whole session, and the kernel watchdog it replaced has no trigger left.
//
// So do it here instead: on every startup, clear a stale hold and, if the core
// is still parked on a DV output mode, run the same ordered teardown.
void aml_dv_recover_stale_disc_session()
{
  CSysfsPath hold{"/sys/module/aml_media/parameters/dolby_vision_vsif_hold"};
  CSysfsPath mode{"/sys/module/aml_media/parameters/dolby_vision_mode"};
  const bool heldOver = hold.Exists() && hold.Get<std::string>().value_or("N").rfind("Y", 0) == 0;
  const int curMode = mode.Exists() ? mode.Get<int>().value_or(DOLBY_VISION_OUTPUT_MODE_BYPASS)
                                    : DOLBY_VISION_OUTPUT_MODE_BYPASS;

  if (!heldOver && curMode == DOLBY_VISION_OUTPUT_MODE_BYPASS)
    return;

  CLog::Log(LOGWARNING, "aml_dv_recover_stale_disc_session: previous run left the DV "
                        "core engaged (vsif_hold={}, mode={}) - tearing it down",
            heldOver ? "Y" : "N", curMode);
  dv_teardown_to_bypass();
  aml_dv_apply_target_overrides(DOLBY_VISION_OUTPUT_MODE_BYPASS);
}

static void aml_dv_release_disc_engage_now()
{
  std::unique_lock lock(s_dv_disc_mutex);
  s_dv_disc_engage_pending = false;
  if (!s_dv_disc_engaged)
    return;
  s_dv_disc_engaged = false;
  // The passive "DV signal will drop" this case used to rely on is exactly
  // what the session VSIF hold prevents: without releasing, the sink stays in
  // DV mode against a native HDR10/SDR decode and shows black (observed with
  // the S&M UHD HDR Benchmark's HDR10 titles on an otherwise-DV disc).
  // ORDER HERE IS LOAD-BEARING. This is now the ONLY teardown for a disc
  // session - CloseDecoder skips its own while the session holds DV engaged -
  // and each step below gates the next. Getting it wrong leaves the sink latched
  // in DV over SDR/GUI pixels, which no amount of restarting Kodi recovers.
  //
  dv_teardown_to_bypass();
  // s_dv_disc_engaged is already false, so this is the write the per-segment
  // BYPASS calls deliberately skipped while the session was up.
  aml_dv_apply_target_overrides(DOLBY_VISION_OUTPUT_MODE_BYPASS);
  CLog::Log(LOGINFO, "aml_dv_release_disc_engage: DV output released to native "
            "signalling (non-DV title / session end; re-engages on next DV segment)");
}

void aml_dv_release_disc_engage()
{
  OUTPUT::COutputWorker::Get().Run(OUTPUT::Lane::DECODER, "disc release",
                                   [] { aml_dv_release_disc_engage_now(); }, 0,
                                   std::chrono::milliseconds(1000));
}

bool aml_dv_disc_engaged() { return s_dv_disc_engaged.load(); }

static std::atomic<bool> s_dv_source_is_dv{false};
void aml_dv_set_source_is_dv(bool isDv) { s_dv_source_is_dv = isDv; }
bool aml_dv_source_is_dv() { return s_dv_source_is_dv.load(); }

bool aml_dv_file_engaged() { return s_dv_file_engaged.load(); }

void aml_dv_release_file_engage()
{
  std::unique_lock lock(s_dv_disc_mutex);
  s_dv_disc_engage_pending = false;
  if (!s_dv_file_engaged)
    return;
  s_dv_file_engaged = false;
  dv_teardown_to_bypass();
  aml_dv_apply_target_overrides(DOLBY_VISION_OUTPUT_MODE_BYPASS);
  CLog::Log(LOGINFO, "aml_dv_release_file_engage: DV output released to native signalling");
}

void aml_dv_cancel_file_engage_request()
{
  std::unique_lock lock(s_dv_disc_mutex);
  if (!s_dv_disc_session)
    s_dv_disc_engage_pending = false;
}

unsigned int aml_vs10_by_setting(const std::string& setting)
{
  return OUTPUT::CSettingsMirror::Get().GetInt(setting);
}

unsigned int aml_vs10_by_hdrtype(StreamHdrType hdrType, unsigned int bitDepth)
{
  switch (hdrType)
  {
    case StreamHdrType::HDR_TYPE_NONE:
      return aml_vs10_by_setting(bitDepth == 10 ? CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10
                                                : CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8);
    case StreamHdrType::HDR_TYPE_HDR10:
      return aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
    case StreamHdrType::HDR_TYPE_HDR10PLUS:
      return aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS);
    case StreamHdrType::HDR_TYPE_HLG:
      return aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
    case StreamHdrType::HDR_TYPE_DOLBYVISION:
      return aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
    default:
      return DOLBY_VISION_OUTPUT_MODE_BYPASS;
  }
}

float aml_dv_refresh_multiples_limit(StreamHdrType hdrType)
{
  // REL21-2 (upstream 7aa144da85, redesigned for P's DECIDE): Dolby Vision is not carried above
  // 60 Hz (the sink's DV list stops at 2160p60), so a stream that will leave the box as DV may not
  // take a refresh-rate multiple above it. Predicted from the stream's HDR type as the decision
  // sees it (the hint's, after the open's VS10 rewrite, or the picture's): the start decides
  // before the decoder resolves its output mode. Every decide site calls this with the type
  // alone, so P's decision and main's shadow agree. A wrong "DV" only drops a >60 Hz multiple to
  // the exact rate; a wrong "not DV" is today's choice.
  if (!aml_dolby_vision_enabled())
    return 0.0f;
  const auto intoDv = [](unsigned int vs10)
  { return vs10 == DOLBY_VISION_OUTPUT_MODE_IPT || vs10 == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL; };
  const auto intoOther = [](unsigned int vs10)
  {
    return vs10 == DOLBY_VISION_OUTPUT_MODE_HDR10 || vs10 == DOLBY_VISION_OUTPUT_MODE_SDR10 ||
           vs10 == DOLBY_VISION_OUTPUT_MODE_SDR8;
  };
  bool dv;
  if (hdrType == StreamHdrType::HDR_TYPE_NONE)
  {
    // SDR: the VS10 mapping depends on the bit depth (SDR8/SDR10); capped if either goes into DV
    const unsigned int sdr8 = aml_vs10_by_hdrtype(hdrType, 8);
    const unsigned int sdr10 = aml_vs10_by_hdrtype(hdrType, 10);
    dv = intoDv(sdr8) || intoDv(sdr10) ||
         ((!intoOther(sdr8) || !intoOther(sdr10)) && aml_convert_to_dv_by_vs_engine(hdrType));
  }
  else
  {
    const unsigned int vs10 = aml_vs10_by_hdrtype(hdrType, 10);
    if (intoDv(vs10))
      dv = true;
    else if (intoOther(vs10))
      dv = false; // VS10 into HDR10 or SDR: no DV on the wire (the user's output choice wins)
    else if (hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION ||
             aml_convert_to_dv_by_vs_engine(hdrType))
      dv = true;
    else
      // HDR10/HDR10+ under the HDR10+ -> DV 8.1 conversion: its first keyframe decides; cap it
      dv = (hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
            hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS) &&
           OUTPUT::CSettingsMirror::Get().GetBool(
               CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT);
  }
  return dv ? 60.0f : 0.0f;
}

unsigned int aml_dv_dolby_vision_mode()
{
  CSysfsPath dolby_vision_mode{"/sys/module/aml_media/parameters/dolby_vision_mode"};
  if (dolby_vision_mode.Exists())
    return dolby_vision_mode.Get<unsigned int>().value();
  return DOLBY_VISION_OUTPUT_MODE_BYPASS;
}

static bool aml_dv_core_enabled()
{
  CSysfsPath dolby_vision_enable{"/sys/module/aml_media/parameters/dolby_vision_enable"};
  return dolby_vision_enable.Exists() &&
         StringUtils::EqualsNoCase(dolby_vision_enable.Get<std::string>().value_or("N"), "Y");
}

// D10 (5.B1-4): SDR2HDR/HDR2SDR apply at once with no player open, otherwise when playback ends;
// a setting that is off writes the kernel's defaults
static std::atomic<int> s_hdrMode{0};

void aml_set_hdr_mode(int mode)
{
  CSysfsPath("/sys/module/aml_media/parameters/hdr_mode", mode);
  s_hdrMode = mode;
}

bool aml_hdr_mode_to_sdr()
{
  return s_hdrMode.load() == 1;
}

static std::mutex s_hdrConvMutex;
static bool s_hdrConvPlayerOpen = false;
static bool s_hdrConvPending = false;

void aml_hdr_conversion_refresh(const char* origin)
{
  std::unique_lock lock(s_hdrConvMutex);
  if (s_hdrConvPlayerOpen)
  {
    s_hdrConvPending = true;
    CLog::Log(LOGINFO, "OUTPUT: hdr conversion {}: pending until playback ends", origin);
    return;
  }
  s_hdrConvPending = false;
  CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
  if (!winSystem || !DISPLAYSTATE::HdrDisplay(winSystem->IsHDRDisplay()))
    return;
  const bool sdr2hdr =
      OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_SDR2HDR);
  const bool hdr2sdr =
      OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_HDR2SDR);
  // a DV session owns dolby_vision_policy
  const bool dvHeld = aml_dv_disc_session() || aml_dv_disc_engaged() || aml_dv_file_engaged() ||
                      aml_dv_core_enabled();
  CSysfsPath("/sys/module/aml_media/parameters/sdr_mode", sdr2hdr ? 1 : 0);
  if (!dvHeld)
    CSysfsPath("/sys/module/aml_media/parameters/dolby_vision_policy", sdr2hdr ? 0 : 1);
  CSysfsPath("/sys/module/aml_media/parameters/hdr_policy", sdr2hdr ? 0 : 1);
  aml_set_hdr_mode(hdr2sdr ? 1 : 0);
  CLog::Log(LOGINFO, "OUTPUT: hdr conversion {}: sdr2hdr {} hdr2sdr {}{}", origin, sdr2hdr, hdr2sdr,
            dvHeld ? ", dolby_vision_policy left to the DV session" : "");
  WIRECLASS::CWireClassProbe::Get().Notify("hdr conversion", WIRECLASS::Source::UNKNOWN);
}

void aml_hdr_conversion_player_open(bool open)
{
  if (!OUTPUT::COutputWorker::Get().Active())
    return;
  bool pending;
  {
    std::unique_lock lock(s_hdrConvMutex);
    s_hdrConvPlayerOpen = open;
    pending = !open && s_hdrConvPending;
  }
  if (pending)
    OUTPUT::COutputWorker::Get().Run(OUTPUT::Lane::DECODER, "hdr conversion at exit",
                                     [] { aml_hdr_conversion_refresh("playback end"); }, 0,
                                     std::chrono::milliseconds(1000));
}

bool aml_dv_core_outputs_dv()
{
  if (!aml_dv_core_enabled())
    return false;
  const unsigned int mode = aml_dv_dolby_vision_mode();
  return mode == DOLBY_VISION_OUTPUT_MODE_IPT || mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;
}

bool aml_dv_core_leaves_native_wire()
{
  // Patch 0004's is_amdv_output_dv() still forces the tunnel format while the core
  // is enabled in BYPASS, so only a disabled core or a forced HDR10/SDR output gets
  // the native attr from meson_hdmitx_decide_color_attr.
  if (!aml_dv_core_enabled())
    return true;
  const unsigned int mode = aml_dv_dolby_vision_mode();
  return mode == DOLBY_VISION_OUTPUT_MODE_HDR10 || mode == DOLBY_VISION_OUTPUT_MODE_SDR10 ||
         mode == DOLBY_VISION_OUTPUT_MODE_SDR8;
}

AmlDvDecision aml_dv_resolve_output(const AmlDvInputs& in)
{
  // CAMLCodec::OpenDecoder's branches, in its order
  constexpr int FOLLOW_SOURCE = 1;
  constexpr int FORCE_OUTPUT_MODE = 2;
  AmlDvDecision d;
  const bool vs10Active = in.vs10Pending != DOLBY_VISION_OUTPUT_MODE_BYPASS;
  d.enable = in.deviceSupportsDv && !in.userDisabled && in.streamIsDv &&
             (in.displaySupportsDv || in.dvProfile == 5 ||
              (in.dvProfile == 20 && in.dvBlCompat == 0) || vs10Active);
  if (!d.enable)
    return d;

  d.llPolicy = in.playerLed || !in.displaySupportsDv ? 1 : 0;
  if (in.dvProfile == 0)
  {
    d.policy = FORCE_OUTPUT_MODE;
    const unsigned int vs10 = aml_dv_resolve_tunnel_mode(in.vs10Pending);
    if (vs10 != DOLBY_VISION_OUTPUT_MODE_BYPASS)
      d.outputMode = vs10;
    else if (in.playerLed)
      d.outputMode = DOLBY_VISION_OUTPUT_MODE_IPT;
    else
      d.outputMode = DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;
    return d;
  }

  unsigned int vs10 = in.vs10Pending;
  if (!in.displaySupportsDv && !in.stockConvert && vs10 != DOLBY_VISION_OUTPUT_MODE_SDR10 &&
      vs10 != DOLBY_VISION_OUTPUT_MODE_HDR10)
    vs10 = in.displaySupportsPq ? DOLBY_VISION_OUTPUT_MODE_HDR10 : DOLBY_VISION_OUTPUT_MODE_SDR10;
  if (vs10 == DOLBY_VISION_OUTPUT_MODE_SDR10 || vs10 == DOLBY_VISION_OUTPUT_MODE_HDR10)
  {
    d.policy = FORCE_OUTPUT_MODE;
    d.outputMode = vs10;
  }
  else if (in.stockConvert && !in.displaySupportsDv)
  {
    d.policy = FOLLOW_SOURCE;
    d.outputMode =
        in.displaySupportsPq ? DOLBY_VISION_OUTPUT_MODE_HDR10 : DOLBY_VISION_OUTPUT_MODE_SDR10;
  }
  else
  {
    d.outputMode = DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;
    d.fileEngage = !in.discSession && in.presentationValidated && !in.fileEngageOff;
  }
  return d;
}

AmlHdrOpenDecision aml_dv_resolve_stream_open(const AmlHdrOpenInputs& in)
{
  // CVideoPlayer::OpenStream: an HDR10+ conversion candidate opens native, unless a VS10
  // mapping to a non-DV output wins
  const bool vs10NonDvTarget = in.vs10Mode == DOLBY_VISION_OUTPUT_MODE_HDR10 ||
                               in.vs10Mode == DOLBY_VISION_OUTPUT_MODE_SDR10 ||
                               in.vs10Mode == DOLBY_VISION_OUTPUT_MODE_SDR8;
  const bool candidate = (in.hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
                          in.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS) &&
                         !vs10NonDvTarget && in.deviceSupportsDv && in.displaySupportsDv &&
                         in.hdr10plusConvert;
  AmlHdrOpenDecision d;
  d.vs10Pending = candidate ? DOLBY_VISION_OUTPUT_MODE_BYPASS : in.vs10Mode;
  d.hdrType = !candidate && (in.convertByVsEngine || d.vs10Pending != DOLBY_VISION_OUTPUT_MODE_BYPASS)
                  ? StreamHdrType::HDR_TYPE_DOLBYVISION
                  : in.hdrType;
  return d;
}

bool aml_dv_hdr10plus_candidate(bool deviceSupportsDv,
                                bool displaySupportsDv,
                                int dvProfile,
                                StreamHdrType hdrType,
                                bool hdr10plusConvert)
{
  return deviceSupportsDv && displaySupportsDv && dvProfile == 0 &&
         (hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
          hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS) &&
         hdr10plusConvert;
}

AmlHdrFirstFrameDecision aml_dv_resolve_first_frame(bool isHdr10Plus,
                                                    unsigned int vs10ForType,
                                                    bool convertByVsEngine)
{
  AmlHdrFirstFrameDecision d;
  if (isHdr10Plus)
    d.toProfile81 = true;
  else if (convertByVsEngine || vs10ForType != DOLBY_VISION_OUTPUT_MODE_BYPASS)
  {
    d.toVs10 = true;
    d.vs10Pending = vs10ForType;
  }
  return d;
}

unsigned int aml_dv_resolve_tunnel_mode(unsigned int mode)
{
  // The "Dolby Vision" VS10 output option is stored as IPT, but IPT is the
  // player-led low-latency form. With DV output left TV-led (the default;
  // dolby_vision_ll_policy is set to LL_DISABLE at decoder open) the sink
  // expects the standard sink-led tunnel, and forcing IPT there gives a blank
  // screen. Mirror the stock SDR2DV/HDR2DV fallback: player-led -> IPT,
  // TV-led -> IPT_TUNNEL.
  if (mode == DOLBY_VISION_OUTPUT_MODE_IPT &&
      OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) != AML_DV_PLAYER_LED)
    return DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;
  return mode;
}

void aml_dv_apply_target_overrides(unsigned int mode)
{
  // The loaded dovi.ko never reads set_target_min_lum/max_lum: its DM target is
  // hard-coded for HDR10/SDR output and taken from the VSVDB for player-led DV. So
  // these overrides do not change the picture. The only consumer is patch 0011,
  // which restates the max as the HDR10 mastering peak sent to the sink; the min is
  // always 0 (the reference-black setting is retired). Params are absent on a
  // stock kernel -> no-op.
  CSysfsPath min_override{"/sys/module/aml_media/parameters/amdv_target_min_override"};
  CSysfsPath max_override{"/sys/module/aml_media/parameters/amdv_target_max_override"};
  if (!min_override.Exists() || !max_override.Exists())
    return;

  // Hold the value across a latched disc session: every segment boundary runs
  // CloseDecoder -> OpenDecoder, and honouring its BYPASS would flip the value in
  // each gap. aml_dv_release_disc_engage clears the overrides at session end.
  if (mode == DOLBY_VISION_OUTPUT_MODE_BYPASS && aml_dv_disc_engaged())
    return;

  int max_nits = 0;
  if (mode == DOLBY_VISION_OUTPUT_MODE_HDR10)
  {
    // Only an explicit user value; 0 leaves the source's mastering values alone.
    // Not auto-detected: the VSVDB peak is an advertised player-led figure, and
    // nothing read from EDID should be restated to the sink behind the user's back.
    max_nits = OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_MAXNITS);
  }
  min_override.Set(0);
  max_override.Set(max_nits < 0 ? 0 : max_nits);
  if (max_nits > 0)
    CLog::Log(LOGINFO, "AMLUtils::{} - HDR10 output mastering peak override: {} nits",
              __FUNCTION__, max_nits);
}

void aml_dv_set_vs10_mode_now(unsigned int mode)
{
  // A BYPASS here drives the same kernel path CloseDecoder's per-segment write
  // does: six vsyncs later enable_amdv(0) runs, patch 0005 clears the session
  // VSIF hold, and DV signalling drops for the rest of the disc while Kodi still
  // believes the session holds it. Reachable live from ACTION_VS10_ORIGINAL.
  if (mode == DOLBY_VISION_OUTPUT_MODE_BYPASS && aml_dv_disc_engaged())
  {
    CLog::Log(LOGDEBUG, "aml_dv_set_vs10_mode: BYPASS suppressed - disc session "
                        "holds DV engaged");
    return;
  }
  CSysfsPath dolby_vision_enable{"/sys/module/aml_media/parameters/dolby_vision_enable"};
  CSysfsPath dolby_vision_policy{"/sys/module/aml_media/parameters/dolby_vision_policy"};
  bool dv_enabled(dolby_vision_enable.Exists() &&
                  StringUtils::EqualsNoCase(dolby_vision_enable.Get<std::string>().value(), "Y"));

  // VS10 conversion is a hardware video-layer (VD1) feature: the DV core maps
  // the YUV the amcodec decoder places on VD1. Software-decoded streams (codecs
  // the AML decoder declines, e.g. small MPEG-4/XVID) are composited by GLES
  // straight into the GUI/EGL plane and never reach VD1. Engaging the DV core
  // for them makes the sink de-tunnel plain SDR pixels as Dolby Vision ->
  // magenta/yellow chroma corruption. Refuse the conversion modes for SW
  // decode; Bypass (turn DV off) stays allowed so the toggle can still undo.
  if (mode != DOLBY_VISION_OUTPUT_MODE_BYPASS &&
      !CServiceBroker::GetDataCacheCore().IsVideoHwDecoder())
  {
    CLog::Log(LOGINFO, "AMLUtils::{} - refusing VS10 mode {} for software-decoded video (no hardware video layer)",
              "aml_dv_set_vs10_mode", mode);
    CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Info,
                                          CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(60357),
                                          CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(60358));
    return;
  }
  struct NotifyProbe
  {
    ~NotifyProbe() { WIRECLASS::CWireClassProbe::Get().Notify("vs10", WIRECLASS::Source::UNKNOWN); }
  } notifyProbe;

  mode = aml_dv_resolve_tunnel_mode(mode);
  aml_dv_apply_target_overrides(mode);

  aml_dv_apply_osd_brightness(mode);

  if (mode == DOLBY_VISION_OUTPUT_MODE_BYPASS)
  {
    // Stop forcing an output mode: let the pipeline follow the source. Mirrors
    // CAMLCodec::CloseDecoder's disable path.
    if (dv_enabled && dolby_vision_policy.Exists() &&
        dolby_vision_policy.Get<int>().value() == static_cast<int>(AMDV_FORCE_OUTPUT_MODE))
      dolby_vision_policy.Set(AMDV_FOLLOW_SOURCE);
    CSysfsPath("/sys/class/amdolby_vision/dv_mode", (DOLBY_VISION_OUTPUT_MODE_BYPASS + 1) % 6);
    CLog::Log(LOGINFO, "AMLUtils::{} - VS10 bypass (follow source)", "aml_dv_set_vs10_mode");
    aml_dv_publish_follow_source_mode(dv_enabled);
    // Follow-source resolved to BYPASS: this source is not DV, so the core has no
    // job left - and leaving it merely idle is NOT neutral for the HDMI wire.
    // Kernel patch 0004's is_amdv_output_dv() deliberately counts
    // BYPASS-with-the-core-enabled as DV (it covers the window at DV stream start
    // where the mode has not resolved yet), so decide_color_attr keeps forcing the
    // tunnel format: the link stays pinned at RGB/444 8-bit under TV-led or YUV422
    // 12-bit under player-led, and CAMLDRMUtils::leaving_dv_wire() rightly refuses
    // to spend a re-clock that would land straight back on it. That is what left
    // "Original" unable to restore the native wire however many times it was
    // pressed. Take the core down instead, through the same ordered teardown the
    // disc-session release uses - the VSIF-latch hazard is identical and the
    // ordering there is the version that survived it.
    //
    // A DV source never reaches this: the dv_mode write above runs the
    // follow-source policy synchronously, so re-reading the kernel here gives
    // what it actually resolved - IPT/IPT_TUNNEL for a DV source, HDR10 for an
    // HDR10 source on an HDR display - and only a genuine BYPASS takes the core
    // down. Measured on an AM9 Pro 2026-09-19: native DV resolved to 1 and HDR10
    // to 2 (both left the core up, the leaving path in CAMLDRMUtils handled the
    // wire), SDR resolved to BYPASS and tore down as intended.
    //
    // Do NOT lean on aml_dv_publish_follow_source_mode()'s own "mode > BYPASS"
    // early-out to make this distinction: BYPASS is 5, the HIGHEST value in the
    // enum, so that guard can never fire and the helper publishes every resolved
    // mode. Left alone deliberately - publishing IPT_TUNNEL/HDR10 is what the
    // OSD-encoding gate and the target overrides want - but it is not a filter.
    //
    // 2026-11-21: the HDR10 half of that measurement was the defect. HDR10 (and
    // HLG) resolve to mode 2, which keeps the core up mapping HDR10 -> HDR10 -
    // a state no film start ever produces: OpenDecoder only enables the core for
    // a DV stream (or a VS10 conversion), so a fresh HDR10 start runs with the
    // core OFF. Measured on the user's G12B ugoos: after VS10 DV -> Original on
    // an HDR10 film, dv_mode read HDR10 and playback was a slide show while every
    // Kodi counter read clean (no drops, no repeats, a-v 0); stop + start = core
    // off = smooth. Resolved to 2 on both am9pro and coreelec-br in the G-4
    // gate. So Original now returns ANY non-DV source to the fresh-start state,
    // and the published mode is re-done as BYPASS, the value OpenDecoder records
    // for a core-off start. "Non-DV" is the SOURCE (aml_dv_source_is_dv), never
    // the resolved mode: on a non-DV display a real DV source resolves to HDR10
    // too (the core converting DV -> HDR10, what OpenDecoder forces there), and
    // tearing that down would leave profile 5 - no HDR10 base layer - broken.
    // Measured 2026-11-21 on coreelec-br with its TV in standby (no DV in EDID).
    const unsigned int resolved = dv_enabled ? aml_dv_dolby_vision_mode()
                                             : DOLBY_VISION_OUTPUT_MODE_BYPASS;
    if (dv_enabled && (resolved == DOLBY_VISION_OUTPUT_MODE_BYPASS || !aml_dv_source_is_dv()))
    {
      CLog::Log(LOGINFO, "AMLUtils::{} - follow source resolved to {} on a non-DV "
                         "source - taking the DV core down so the wire can go native",
                "aml_dv_set_vs10_mode",
                resolved == DOLBY_VISION_OUTPUT_MODE_BYPASS ? std::string("BYPASS")
                                                            : "mode " + std::to_string(resolved));
      dv_teardown_to_bypass();
      if (resolved != DOLBY_VISION_OUTPUT_MODE_BYPASS)
        aml_dv_publish_follow_source_mode(false); // core off: publish BYPASS, as a start does
    }
    return;
  }

  // Force the requested VS10 output mode.
  dolby_vision_enable.Set('Y');
  // Re-assert the LED choice HERE, not only at decoder open.
  //
  // dolby_vision_ll_policy is a module param with no reset anywhere: CloseDecoder
  // leaves it set, and until now the only writers were CAMLCodec::OpenDecoder's
  // dv_enable branch and aml_dv_pre_engage_disc_session(). A live VS10 engage
  // therefore inherited whatever the LAST DV decoder open left behind, so the
  // driver's LED policy could contradict the user's current selection.
  //
  // Measured on an AM9 Pro 2026-09-19 against 20260917084023, the reporter's
  // sequence exactly: TV-led native DV (decoder open correctly writes LL_DISABLE)
  // -> stop -> select player-led -> convert SDR to DV with the live action. The
  // core went to IPT (the player-led form) while the driver stayed in LL_DISABLE,
  // and the sink's EOTF never left SDR - the DV signal did not engage at all.
  // The mirror case is just as reachable: with LL_YUV422 left over, a TV-led
  // IPT_TUNNEL engage signalled DV-LL over a 12-bit link.
  //
  // Written BEFORE the policy and mode writes, mirroring the ordering
  // aml_dv_pre_engage_disc_session() already uses. Only meaningful when the output
  // is actually DV: an HDR10/SDR conversion carries no DV signal, and the next DV
  // engage - here or at a decoder open - writes the param again regardless.
  if (mode == DOLBY_VISION_OUTPUT_MODE_IPT || mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
  {
    const bool playerLed = OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) == AML_DV_PLAYER_LED;
    CSysfsPath ll_policy{"/sys/module/aml_media/parameters/dolby_vision_ll_policy"};
    if (ll_policy.Exists())
    {
      const unsigned int want = playerLed ? 1u /* DOLBY_VISION_LL_YUV422 */
                                          : 0u /* DOLBY_VISION_LL_DISABLE */;
      ll_policy.Set(want);
      const int got = ll_policy.Get<int>().value_or(-1);
      CLog::Log(got == static_cast<int>(want) ? LOGDEBUG : LOGWARNING,
                "AMLUtils::{} - DV {} led: dolby_vision_ll_policy set to {}, reads back {}",
                "aml_dv_set_vs10_mode", playerLed ? "player" : "TV", want, got);
    }
  }
  dolby_vision_policy.Set(AMDV_FORCE_OUTPUT_MODE);
  // Published so CRendererAML::ConfigChanged re-resolves the GUI/OSD encoding
  // for the new output instead of keeping the stream-open one.
  CSysfsPath("/sys/class/amdolby_vision/dv_mode", (mode + 1) % 6);
  aml_dv_set_output_mode(mode, DISPLAYSTATE::DV_WRITER_VS10);
  CLog::Log(LOGINFO, "AMLUtils::{} - VS10 output mode {} (dv_mode {})",
            "aml_dv_set_vs10_mode", mode, (mode + 1) % 6);
}

bool aml_dv_set_vs10_mode(unsigned int mode)
{
  return OUTPUT::COutputWorker::Get().RunRequest(
      OUTPUT::Lane::MIDPLAY, "vs10", [mode] { DISPLAYSTATE::RunVs10Write(mode); }, {});
}

void aml_dv_apply_graphics_from_sink()
{
  // Kernel patch 0015: with the upstream sink min/max flag on, N keeps the DV
  // graphics (GUI) peak at the per-format table value (300 nits) instead of the
  // display's VSVDB peak. Absent on kernels without the patch.
  CSysfsPath param{"/sys/module/aml_media/parameters/amdv_graphics_from_sink"};
  if (!param.Exists())
    return;

  const auto settingsComponent = CServiceBroker::GetSettingsComponent();
  const auto settings = settingsComponent ? settingsComponent->GetSettings() : nullptr;
  if (!settings)
    return;

  const bool fromSink = OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_SINK_PEAK);
  param.Set(fromSink ? "Y" : "N");
  CLog::Log(LOGINFO, "AMLUtils::{} - DV graphics peak {}", __FUNCTION__,
            fromSink ? "follows the display" : "per-format (300 nits)");
}

namespace
{
constexpr const char* DV_SOURCE_TRANSPORT =
    "/sys/module/aml_media/parameters/xbmc_dv_source_transport";
constexpr const char* DV_SOURCE_NATIVE = "/sys/module/aml_media/parameters/xbmc_dv_source_native";
constexpr const char* DV_FIX_TIER = "/sys/module/aml_media/parameters/xbmc_dv_fix_tier";
constexpr const char* DV_OFFSET_FIX = "/sys/module/aml_media/parameters/xbmc_dv_offset_fix";
} // namespace

int aml_dv_fix_tier()
{
  // the kernel owns the SoC matrix (0051); it is fixed at probe
  static const int tier = []
  {
    // a kernel without 0051 (no param) or an unreadable one: tier 0
    const int value = aml_read_sysfs_int(DV_FIX_TIER).value_or(0);
    return value >= 0 && value <= 2 ? value : 0;
  }();
  return tier;
}

bool aml_dv_source_format_supported()
{
  static const bool supported = aml_dv_fix_tier() >= 1 && CSysfsPath(DV_SOURCE_TRANSPORT).Exists();
  return supported;
}

bool aml_dv_black_fix_exposed()
{
  static const bool exposed = aml_dv_fix_tier() == 1 && CSysfsPath(DV_OFFSET_FIX).Exists();
  return exposed;
}

void aml_dv_apply_black_fix()
{
  if (!aml_dv_black_fix_exposed())
    return;
  const bool on =
      OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_BLACK_FIX);
  CSysfsPath(DV_OFFSET_FIX).Set(on ? "Y" : "N");
  CLog::Log(LOGINFO, "AMLUtils::{} - DV black-level fix {}", __FUNCTION__, on ? "on" : "off");
}

void aml_dv_apply_source_format()
{
  if (!aml_dv_source_format_supported())
    return;
  const bool on =
      OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_SOURCE_FORMAT);
  CSysfsPath(DV_SOURCE_TRANSPORT).Set(on ? "Y" : "N");
  CLog::Log(LOGINFO, "AMLUtils::{} - DV film's own format {}", __FUNCTION__,
            on ? "on" : "off");
}

void aml_dv_set_source_native(bool native)
{
  if (!aml_dv_source_format_supported())
    return;
  CSysfsPath(DV_SOURCE_NATIVE).Set(native ? "Y" : "N");
}

void aml_dv_set_hdr10_osd_brightness(int nits)
{
  // OSD graphics peak luminance for VS10 HDR10 output. The donor wrote
  // dolby_vision_graphic_max; CE22's kernel exposes amdv_graphic_max instead.
  CSysfsPath("/sys/module/aml_media/parameters/dv_graphic_blend_test", 0);
  CSysfsPath("/sys/module/aml_media/parameters/amdv_graphic_max", nits);
}

// --- Dolby Vision VSVDB max-luminance override -------------------------------
// The display advertises its DV capabilities (primaries + max/min luminance) in
// a VSVDB block via EDID. CE22 can inject a replacement block through the stock
// aml_media params force_vsvdb + vsvdb_data (comma-separated decimal bytes).
// force_vsvdb semantics (hdmitx_edid_parse.c): 0 = use the TV's block,
// 1..4 = one of the kernel's canned preset blocks (1 would CLOBBER vsvdb_data
// with the "source-led" preset), 255 = use the vsvdb_data we wrote. Both params
// are plain module_params with no set-callback: they are only consumed at the
// tail of an EDID parse, so after writing them we ask hdmitx to re-read and
// re-parse the EDID (the "load <16 zeros>" debug command = fetch from RX).
// We read the display's own v2 VSVDB, patch only its 5-bit "Maximum Luminance
// (PQ)" field to the user's target, and re-inject it - so every other field
// (version/primaries) is preserved exactly. v2 layout matches
// DVDVideoCodecAmlogic::GetDisplayVsvdbMaxNits(): block = [0xEB, 0x01, OUI(3)]
// then payload at b[5]; version = (b[5]>>5)&7; max-lum index = (b[7]>>3)&0x1F.
#define FORCE_VSVDB_USE_DATA (unsigned int)(255)

// VSVDB v2 5-bit max-luminance (PQ) index -> nits (Dolby table).
static const int vsvdb_v2_max_lum_lut[32] = {
    96,   113,  132,  155,  181,  211,  245,  285,  332,  385,  447,
    518,  601,  696,  807,  934,  1082, 1252, 1450, 1678, 1943, 2250,
    2607, 3020, 3501, 4060, 4710, 5467, 6351, 7382, 8588, 10000};

// Read the display's advertised VSVDB block (hex after "VSVDB: " in dv_cap) into
// bytes[]; returns the byte count (0 on failure).
static size_t aml_read_display_vsvdb(int bytes[], size_t max)
{
  CSysfsPath dv_cap{"/sys/class/amhdmitx/amhdmitx0/dv_cap"};
  if (!dv_cap.Exists())
    return 0;
  std::string cap = dv_cap.Get<std::string>().value();
  const std::string tag = "VSVDB: ";
  size_t p = cap.find(tag);
  if (p == std::string::npos)
    return 0;
  size_t start = p + tag.size();
  size_t end = cap.find_first_of(" \t\r\n", start);
  std::string hex = cap.substr(start, (end == std::string::npos ? cap.size() : end) - start);
  size_t n = 0;
  for (size_t i = 0; (i + 1 < hex.size()) && (n < max); i += 2)
  {
    try { bytes[n++] = static_cast<int>(std::stoul(hex.substr(i, 2), nullptr, 16)); }
    catch (...) { return 0; }
  }
  return n;
}

// Ask hdmitx to re-fetch the display EDID over DDC and re-parse rx caps. This
// is what actually latches a force_vsvdb/vsvdb_data change without an HPD event.
static void aml_hdmitx_reload_edid()
{
  CSysfsPath("/sys/class/amhdmitx/amhdmitx0/edid",
             std::string("load 0000000000000000"));
}

static size_t aml_get_display_vsvdb(int bytes[], size_t max);
static bool aml_display_vsvdb_cached();
static void aml_display_vsvdb_drop_read();

void aml_dv_clear_vsvdb()
{
  // force_vsvdb is CONSUMED by the EDID parse (it reads back 0 while an
  // injection is live), so a live injection is detected by comparing the
  // parsed VSVDB (dv_cap) against the panel's cached genuine block; equal
  // means nothing is injected and the EDID round-trip is skipped.
  //
  // That comparison is only meaningful once we ALREADY hold the panel's real
  // block. With a cold cache and an injection still live - Kodi restarted
  // without a clean shutdown, e.g. after an OOM kill - reading it here would
  // populate the cache FROM the injected block, the comparison would then
  // trivially match, and we would return without clearing: the injection
  // persists for the whole session and every later reader gets the injected
  // values as "the panel's". Fall through to the unconditional clear instead,
  // and let the cache populate from the recovered EDID afterwards.
  if (!aml_display_vsvdb_cached())
  {
    CLog::Log(LOGINFO, "AMLUtils::{} - no cached panel VSVDB yet; clearing unconditionally",
              __FUNCTION__);
  }
  else
  {
    int cur[16], panel[16];
    const size_t curN = aml_read_display_vsvdb(cur, 16);
    const size_t panelN = aml_get_display_vsvdb(panel, 16);
    if (curN > 0 && curN == panelN && std::equal(cur, cur + curN, panel))
      return;
  }
  CSysfsPath force_vsvdb{"/sys/module/aml_media/parameters/force_vsvdb"};
  if (!force_vsvdb.Exists())
    return;
  force_vsvdb.Set(0);
  aml_hdmitx_reload_edid();
  // W's read may be the block just cleared
  aml_display_vsvdb_drop_read();
}

// The display's GENUINE VSVDB. dv_cap reflects the last-parsed EDID, so while
// an override is in force it reports our injected block, not the panel's - if
// we naively re-read it as the patch base, reverted settings (e.g. colour-space
// back to "display") would keep the previously-injected values. Cache the real
// block; if an override is already active with nothing cached (Kodi restart),
// drop the override and re-read the EDID once to recover the panel's block.
// Cache state for the panel's genuine VSVDB. Split out so aml_dv_clear_vsvdb()
// can tell "we know the panel's block" from "we have never read one", and so a
// display change can throw the block away - it describes one specific panel.
static std::mutex s_vsvdb_mutex;
static int s_vsvdb_cache[16];
static size_t s_vsvdb_cache_n = 0;
static bool s_vsvdb_cached = false;
// W's read after a hotplug or at start, not yet taken as the panel's block: the decoder side
// seeds the cache from it where it used to read the EDID itself (5.B1-3)
static int s_vsvdb_read[16];
static size_t s_vsvdb_read_n = 0;
static bool s_vsvdb_read_valid = false;

static bool aml_display_vsvdb_cached()
{
  std::unique_lock lock(s_vsvdb_mutex);
  return s_vsvdb_cached;
}

static void aml_display_vsvdb_drop_read()
{
  std::unique_lock lock(s_vsvdb_mutex);
  s_vsvdb_read_valid = false;
}

void aml_display_vsvdb_invalidate()
{
  // The cached block belongs to whichever panel was attached when it was read.
  // Without this, swapping TV or AVR mid-session leaves every consumer - the
  // Smart CMv4.0 bypass threshold and the VSVDB injection base - working from
  // the old display's capabilities until Kodi is restarted.
  std::unique_lock lock(s_vsvdb_mutex);
  if (s_vsvdb_cached)
    CLog::Log(LOGINFO, "AMLUtils::{} - display changed, dropping cached VSVDB", __FUNCTION__);
  s_vsvdb_cached = false;
  s_vsvdb_cache_n = 0;
  s_vsvdb_read_valid = false;
  s_vsvdb_read_n = 0;
}

// the panel's block from the EDID, dropping a live override first
static size_t aml_read_genuine_vsvdb(int bytes[16])
{
  CSysfsPath force_vsvdb{"/sys/module/aml_media/parameters/force_vsvdb"};
  if (force_vsvdb.Exists() && force_vsvdb.Get<unsigned int>().value() != 0)
  {
    force_vsvdb.Set(0);
    aml_hdmitx_reload_edid();
  }
  return aml_read_display_vsvdb(bytes, 16);
}

void aml_display_vsvdb_refill()
{
  // outputworker_off: the decoder side reads the EDID itself, as before
  if (!OUTPUT::COutputWorker::Get().Active())
    return;
  int b[16];
  size_t n;
  try
  {
    n = aml_read_genuine_vsvdb(b);
  }
  catch (const std::exception& e)
  {
    CLog::Log(LOGERROR, "AMLUtils::{} - {}", __FUNCTION__, e.what());
    return;
  }
  std::unique_lock lock(s_vsvdb_mutex);
  std::copy(b, b + n, s_vsvdb_read);
  s_vsvdb_read_n = n;
  s_vsvdb_read_valid = true;
  CLog::Log(LOGINFO, "AMLUtils::{} - {} bytes", __FUNCTION__, n);
}

static size_t aml_get_display_vsvdb(int bytes[], size_t max)
{
  bool cached;
  {
    std::unique_lock lock(s_vsvdb_mutex);
    cached = s_vsvdb_cached;
  }
  if (!cached)
  {
    int b[16];
    const size_t n = aml_read_genuine_vsvdb(b);
    std::unique_lock lock(s_vsvdb_mutex);
    std::copy(b, b + n, s_vsvdb_cache);
    s_vsvdb_cache_n = n;
    s_vsvdb_cached = (n > 0);
    std::copy(b, b + n, s_vsvdb_read);
    s_vsvdb_read_n = n;
    s_vsvdb_read_valid = true;
  }
  std::unique_lock lock(s_vsvdb_mutex);
  size_t n = std::min(s_vsvdb_cache_n, max);
  std::copy(s_vsvdb_cache, s_vsvdb_cache + n, bytes);
  return n;
}

void aml_dv_apply_vsvdb()
{
  if (!OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAXLUM_OVERRIDE))
  {
    aml_dv_clear_vsvdb();
    return;
  }

  // Shared display peak value (0 = auto), the optional colour-space override and
  // the optional black level. Any one of them on its own is a reason to inject;
  // only when ALL are off is there nothing to force onto the panel.
  //
  // The colour-space spinner has its own visibility rule (it shows whenever
  // 'Force peak onto display' is on) and no dependency on the peak, so gating
  // the whole injection on a non-zero peak made a colour space the user had
  // explicitly chosen silently do nothing.
  int nits = OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_MAXNITS);
  const int cs = OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_COLOURSPACE);
  // 0 = keep the panel's advertised black level, N = min-luminance index N-1.
  const int blk = OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MINLUM);
  if (nits <= 0 && cs == 0 && blk <= 0)
  {
    CLog::Log(LOGINFO, "AMLUtils::{} - display peak is auto (0), colour space and black level "
                       "are display - not injecting", __FUNCTION__);
    aml_dv_clear_vsvdb();
    return;
  }

  int b[16];
  size_t n = aml_get_display_vsvdb(b, 16);
  // Need the v2 payload byte b[7]; version is in b[5] bits 7:5.
  if (n < 8 || (((b[5] >> 5) & 0x07) != 2))
  {
    CLog::Log(LOGINFO, "AMLUtils::{} - no v2 VSVDB from display ({} bytes) - not injecting",
              __FUNCTION__, static_cast<int>(n));
    aml_dv_clear_vsvdb();
    return;
  }

  // Snap the requested nits to the nearest Dolby PQ max-luminance step and
  // patch the 5-bit "Maximum Luminance (PQ)" field (b[7] bits 7:3), keeping
  // the rest. Skipped entirely when the peak is auto - we are then here only
  // for a colour-space override and must leave the panel's own peak alone.
  // -1 = peak left as the display advertised it (auto peak + colour-space-only
  // injection); otherwise the LUT index we snapped to, for the log line below.
  int idx = -1;
  if (nits > 0)
  {
    int best = 0x7fffffff;
    idx = 0;
    for (int i = 0; i < 32; i++)
    {
      int d = vsvdb_v2_max_lum_lut[i] - nits;
      if (d < 0) d = -d;
      if (d < best) { best = d; idx = i; }
    }
    b[7] = (b[7] & 0x07) | ((idx & 0x1F) << 3);
  }

  // Optional black level: the 5-bit "Minimum Luminance (PQ)" field, b[6] bits 7:3
  // (target min PQ12 = 20 x index), keeping the low three bits (the backlight
  // minimum-luma index). With player-led DV the Dolby library maps black to
  // exactly this - dovi.ko's commit_reg reads the target min straight out of the
  // VSVDB, unlike amdv_target_min_override, which it never reads. A panel
  // advertising index 1 (0.0006 nit) therefore floors black at 10-bit code 68.
  // -1 = the panel's own figure kept.
  int minIdx = -1;
  if (blk >= 1 && blk <= 32)
  {
    minIdx = blk - 1;
    b[6] = (b[6] & 0x07) | ((minIdx & 0x1F) << 3);
  }

  // Optional colour-space / primary override: replace only the v2 primary fields
  // (Gx/Gy/Rx/Bx/Ry/By in bytes 8-11), preserving the display's version, DM-version,
  // capability and dv-type bits. 0 = keep the display's advertised primaries (max-lum
  // patch only). Values are the Dolby VSVDB v2 primary fields (coord minus per-channel
  // base, x256), i.e. Gx: 43=BT.2020 / 67=DCI-P3 / 76=BT.709. (cs is read above,
  // because it also decides whether we inject at all.)
  const char* csName = "display";
  if (cs >= 1 && cs <= 3 && n >= 12)
  {
    static const int primaries[3][6] = {
        // Rx, Ry, Gx, Gy, Bx, By
        {14, 17, 67, 48, 6, 7}, // DCI-P3
        {21, 10, 43, 76, 1, 3}, // BT.2020
        {3, 20, 76, 25, 6, 7},  // BT.709
    };
    static const char* const csNames[3] = {"DCI-P3", "BT.2020", "BT.709"};
    const int* p = primaries[cs - 1];
    csName = csNames[cs - 1];
    b[8] = ((p[2] & 0x7F) << 1) | (b[8] & 0x01);  // Gx (keep 12-bit 4:4:4 bit)
    b[9] = ((p[3] & 0x7F) << 1) | (b[9] & 0x01);  // Gy (keep 10-bit 4:4:4 bit)
    b[10] = ((p[0] & 0x1F) << 3) | (p[4] & 0x07); // Rx | Bx
    b[11] = ((p[1] & 0x1F) << 3) | (p[5] & 0x07); // Ry | By
  }

  // Emit the full block as comma-separated decimals for vsvdb_data, enable inject.
  std::string data;
  for (size_t i = 0; i < n; i++)
  {
    if (i) data += ",";
    data += std::to_string(b[i] & 0xff);
  }
  // Skip the write + EDID round-trip when the override is already LIVE (this
  // runs at every decoder open, not just setting changes). Liveness must be
  // checked against dv_cap - the last-parsed EDID - because the kernel
  // CONSUMES force_vsvdb during the parse: it reads back 0 with the injection
  // in force, so the old force/data readback guard never matched and every
  // disc segment re-latched the EDID, blanking the TV for seconds while
  // content played on (Superman menu->movie: studio logos behind black).
  // dv_cap also self-heals: a real HPD/EDID re-parse reverts it to the
  // panel's block, the compare fails, and the override is re-applied.
  {
    int cur[16];
    const size_t curN = aml_read_display_vsvdb(cur, 16);
    if (curN == n && std::equal(cur, cur + n, b))
      return;
  }
  CSysfsPath force_vsvdb{"/sys/module/aml_media/parameters/force_vsvdb"};
  CSysfsPath vsvdb_data{"/sys/module/aml_media/parameters/vsvdb_data"};

  vsvdb_data.Set(data);
  force_vsvdb.Set(FORCE_VSVDB_USE_DATA);
  aml_hdmitx_reload_edid();
  const std::string blkName =
      minIdx >= 0 ? StringUtils::Format("min idx {} (PQ12 {})", minIdx, 20 * minIdx) : "display";
  if (idx >= 0)
    CLog::Log(LOGINFO, "AMLUtils::{} - VSVDB override -> {} nits (idx {}), primaries {}, black {}, "
              "data [{}]", __FUNCTION__, vsvdb_v2_max_lum_lut[idx], idx, csName, blkName, data);
  else
    CLog::Log(LOGINFO, "AMLUtils::{} - VSVDB override -> display peak kept, primaries {}, black {}, "
              "data [{}]", __FUNCTION__, csName, blkName, data);
}

// CMv4.0 append live-apply generation. Bumped from the settings thread, read by
// the codec thread per packet (see CDVDVideoCodecAmlogic::ApplyCmv40Settings).
static std::atomic<unsigned int> s_cmv40SettingsGen{0};

void aml_dv_cmv40_settings_changed()
{
  s_cmv40SettingsGen.fetch_add(1, std::memory_order_release);
}

unsigned int aml_dv_cmv40_settings_generation()
{
  return s_cmv40SettingsGen.load(std::memory_order_acquire);
}

int aml_display_vsvdb_max_nits()
{
  // single source of truth for the VSVDB parse + v2 luminance LUT (the codec
  // layer used to duplicate both AND read dv_cap directly, which reports the
  // INJECTED block while a max-lum override is live - review finding F15)
  int b[16];
  size_t n = 0;
  if (!OUTPUT::COutputWorker::Get().Active())
    n = aml_get_display_vsvdb(b, 16);
  else
  {
    // no EDID writes off W: take W's read as the panel's block where the read here did, or,
    // with no read of W's since a clear, dv_cap as it is
    int own[16];
    size_t ownN = 0;
    bool needOwn;
    {
      std::unique_lock lock(s_vsvdb_mutex);
      needOwn = !s_vsvdb_cached && !s_vsvdb_read_valid;
    }
    if (needOwn)
      ownN = aml_read_display_vsvdb(own, 16);
    std::unique_lock lock(s_vsvdb_mutex);
    if (!s_vsvdb_cached)
    {
      const int* src = s_vsvdb_read_valid ? s_vsvdb_read : own;
      const size_t srcN = s_vsvdb_read_valid ? s_vsvdb_read_n : ownN;
      std::copy(src, src + srcN, s_vsvdb_cache);
      s_vsvdb_cache_n = srcN;
      s_vsvdb_cached = (srcN > 0);
    }
    n = s_vsvdb_cache_n;
    std::copy(s_vsvdb_cache, s_vsvdb_cache + n, b);
  }
  if (n < 8 || (((b[5] >> 5) & 0x07) != 2))
    return 0;
  const int idx = (b[7] >> 3) & 0x1F;
  return vsvdb_v2_max_lum_lut[idx];
}

// --- Dolby Vision L5 active-area detection ----------------------------------
// A background thread software-decodes the playing file at spread positions and
// finds the letterbox/pillarbox bars from luma. The detected offsets are published
// via atomics; CBitstreamConverter injects them into the DV RPU
// (dovi_rpu_set_active_area_offsets) - no kernel params, unlike the donor builds.
// Algorithm ported from pannal's DetectActiveAreaFromFile (adaptive threshold /
// consensus / AR-snap / IMAX guard / cache-aware throttle), with the sysfs writes
// and DataCacheCore coupling removed (RPU-side source-L5 precedence lives in
// CBitstreamConverter).

static std::atomic<bool> s_detectStable{false};
static std::atomic<int> s_detectState{DV_DETECT_FAILED};
static std::atomic<uint16_t> s_detectedTop{0};
static std::atomic<uint16_t> s_detectedBottom{0};
static std::atomic<uint16_t> s_detectedLeft{0};
static std::atomic<uint16_t> s_detectedRight{0};
static std::atomic<bool> s_detectCancel{false};
static std::atomic<bool> s_detectThrottleActive{false};
static std::atomic<bool> s_detectCacheStarved{false};
static std::atomic<int64_t> s_detectLastCacheCheckMs{0};
static std::thread s_detectThread;
static std::mutex s_detectFileMutex; // P writes the path, V reads it at a codec open
static std::string s_detectFilePath;

// Common aspect ratios x1000 for snapping.
static const uint32_t s_commonAR[] = {
    1333, 1370, 1667, 1778, 1850, 1896, 2000, 2200, 2350, 2390, 2400, 2550, 2760};

static constexpr int kDetectCacheCriticalPct = 40; // abort in-flight read below this
static constexpr int kDetectCacheTargetPct = 80;   // only seek when buffer this full
static constexpr int kDetectCacheFloorPct = 50;    // still below after waiting = too slow

static bool aml_dv_detect_active_area_enabled()
{
  return OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_L5_MODE) ==
         2; // Auto-detect
}

int aml_dv_detect_active_area_state()
{
  if (!aml_dv_detect_active_area_enabled())
    return DV_DETECT_INACTIVE;
  return s_detectState.load();
}

bool aml_dv_detect_active_area_get(uint16_t& top, uint16_t& bottom, uint16_t& left,
                                   uint16_t& right)
{
  top = s_detectedTop.load();
  bottom = s_detectedBottom.load();
  left = s_detectedLeft.load();
  right = s_detectedRight.load();
  return s_detectState.load() == DV_DETECT_OK;
}

static int64_t detect_steady_ms()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// ffmpeg interrupt callback: abort a cancelled scan, or an in-flight read that is
// draining playback's buffer below critical (rate-limited to 150ms).
static int detect_interrupt_cb(void* /*opaque*/)
{
  if (s_detectCancel.load())
    return 1;
  if (s_detectThrottleActive.load())
  {
    const int64_t now = detect_steady_ms();
    if (now - s_detectLastCacheCheckMs.load() >= 150)
    {
      s_detectLastCacheCheckMs.store(now);
      auto& components = CServiceBroker::GetAppComponents();
      const auto appPlayer = components.GetComponent<CApplicationPlayer>();
      if (appPlayer && appPlayer->IsPlaying() &&
          appPlayer->GetCacheLevel() < kDetectCacheCriticalPct)
      {
        s_detectCacheStarved.store(true);
        return 1;
      }
    }
  }
  return 0;
}

// AVIO callbacks for reading through Kodi's VFS (handles nfs://, smb://, etc.)
static int detect_avio_read(void* opaque, uint8_t* buf, int size)
{
  auto* file = static_cast<XFILE::CFile*>(opaque);
  int ret = file->Read(buf, size);
  return (ret == 0) ? AVERROR_EOF : ret;
}

static int64_t detect_avio_seek(void* opaque, int64_t pos, int whence)
{
  auto* file = static_cast<XFILE::CFile*>(opaque);
  if (whence == AVSEEK_SIZE)
    return file->GetLength();
  return file->Seek(pos, whence & ~AVSEEK_FORCE);
}

// Cache-aware throttle: block until the player's buffer reaches targetPct so our
// competing reads don't starve playback. Returns the level reached [0..100], or -1
// if cancelled; caps at maxWaitMs so a marginal source can't hang forever.
static int detect_wait_for_cache(int targetPct, int maxWaitMs)
{
  auto& components = CServiceBroker::GetAppComponents();
  const auto appPlayer = components.GetComponent<CApplicationPlayer>();
  const int step = 100;
  int waited = 0;
  for (;;)
  {
    if (s_detectCancel.load())
      return -1;
    if (!appPlayer || !appPlayer->IsPlaying())
      return 100;
    const int level = appPlayer->GetCacheLevel();
    if (level >= targetPct || waited >= maxWaitMs)
      return level;
    std::this_thread::sleep_for(std::chrono::milliseconds(step));
    waited += step;
  }
}

static void DetectActiveAreaFromFile(const std::string& filePath)
{
  AVFormatContext* fmtCtx = nullptr;
  AVCodecContext* codecCtx = nullptr;
  AVFrame* frame = nullptr;
  AVPacket* pkt = nullptr;
  AVIOContext* avioCtx = nullptr;
  XFILE::CFile file;
  uint8_t* avioBuf = nullptr;
  const int bufSize = 32768;
  int videoIdx = -1;
  uint16_t detTop = 0, detBottom = 0, detLeft = 0, detRight = 0;

  // Disc playlists (bluray://, dvd://) can't be resolved by the AVIO wrapper.
  if (StringUtils::StartsWithNoCase(filePath, "bluray://") ||
      StringUtils::StartsWithNoCase(filePath, "dvd://"))
  {
    s_detectState.store(DV_DETECT_SKIPPED);
    goto cleanup;
  }

  // Cache-aware throttle: build a safety margin before competing for the device.
  {
    const int lvl = detect_wait_for_cache(kDetectCacheTargetPct, 12000);
    if (lvl < 0)
      goto cleanup; // cancelled
    if (lvl < kDetectCacheFloorPct)
    {
      CLog::Log(LOGINFO, "DetectActiveArea: cache stuck at {}% - too slow to scan, skipping", lvl);
      s_detectState.store(DV_DETECT_SKIPPED);
      goto cleanup;
    }
  }
  s_detectThrottleActive.store(true);

  if (!file.Open(filePath, XFILE::READ_NO_CACHE))
  {
    CLog::Log(LOGWARNING, "DetectActiveArea: failed to open {}", CURL::GetRedacted(filePath));
    goto cleanup;
  }

  avioBuf = static_cast<uint8_t*>(av_malloc(bufSize));
  if (!avioBuf)
    goto cleanup;
  avioCtx = avio_alloc_context(avioBuf, bufSize, 0, &file, detect_avio_read, nullptr,
                               detect_avio_seek);
  if (!avioCtx)
  {
    av_freep(&avioBuf);
    goto cleanup;
  }
  fmtCtx = avformat_alloc_context();
  if (!fmtCtx)
    goto cleanup;
  fmtCtx->pb = avioCtx;
  // avformat_open_input() sets this itself when pb is pre-supplied, but the
  // cancel check below can reach avformat_close_input() on a never-opened
  // context - without the flag that path frees our custom pb (and hands the
  // stack CFile to ffurl_close); the manual avio_context_free() in cleanup
  // then double-frees it -> SIGSEGV (hit when a detection is cancelled and
  // torn down at a menu->title change). Set it explicitly so we own avioCtx
  // on every exit path; cleanup frees it (and its buffer) as sole owner.
  fmtCtx->flags |= AVFMT_FLAG_CUSTOM_IO;
  fmtCtx->interrupt_callback.callback = detect_interrupt_cb;
  fmtCtx->interrupt_callback.opaque = nullptr;

  if (s_detectCancel.load())
    goto cleanup;
  if (avformat_open_input(&fmtCtx, filePath.c_str(), nullptr, nullptr) < 0)
    goto cleanup;

  // MPEG-TS/m2ts have no reliable seek index -> stale frames. Skip.
  if (fmtCtx->iformat && fmtCtx->iformat->name &&
      (strstr(fmtCtx->iformat->name, "mpegts") || strstr(fmtCtx->iformat->name, "m2ts")))
  {
    s_detectState.store(DV_DETECT_SKIPPED);
    goto cleanup;
  }

  if (avformat_find_stream_info(fmtCtx, nullptr) < 0)
    goto cleanup;

  for (unsigned i = 0; i < fmtCtx->nb_streams; i++)
  {
    if (fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
    {
      videoIdx = i;
      break;
    }
  }
  if (videoIdx < 0)
    goto cleanup;

  {
    const AVCodec* codec =
        avcodec_find_decoder(fmtCtx->streams[videoIdx]->codecpar->codec_id);
    if (!codec)
      goto cleanup;
    codecCtx = avcodec_alloc_context3(codec);
    if (!codecCtx)
      goto cleanup;
    avcodec_parameters_to_context(codecCtx, fmtCtx->streams[videoIdx]->codecpar);
    codecCtx->thread_count = 2;
    codecCtx->skip_frame = AVDISCARD_NONKEY;    // keyframes only - fast
    codecCtx->skip_loop_filter = AVDISCARD_ALL;
    if (avcodec_open2(codecCtx, codec, nullptr) < 0)
      goto cleanup;
  }

  frame = av_frame_alloc();
  pkt = av_packet_alloc();
  if (!frame || !pkt)
    goto cleanup;

  // Pre-cropped content: encoded resolution significantly non-16:9 => no bars.
  {
    uint32_t refH = (uint32_t)codecCtx->width * 9 / 16;
    uint32_t refW = (uint32_t)codecCtx->height * 16 / 9;
    int tbGap = ((int)refH > codecCtx->height) ? ((int)refH - codecCtx->height) / 2 : 0;
    int lrGap = ((int)refW > codecCtx->width) ? ((int)refW - codecCtx->width) / 2 : 0;
    if (tbGap > 20 || lrGap > 20)
    {
      // Hard-cropped: no bars are baked into the coded frame, but the display
      // scaler adds them when it centres the frame in a 16:9 output. Publish the
      // geometric offsets instead of scanning (the codec normally handles this
      // path up-front from m_hints; this is the safety net).
      CLog::Log(LOGINFO, "DetectActiveArea: pre-cropped {}x{} - using geometric offsets",
                codecCtx->width, codecCtx->height);
      aml_dv_set_geometric_active_area(codecCtx->width, codecCtx->height);
      goto cleanup;
    }
  }

  // Sample at 7 spread positions; retry at +1% to escape fades/title cards.
  {
    const int seekPercents[] = {0, 15, 30, 45, 60, 75, 88};
    const int numSeeks = 7;
    const int maxRetries = 8;
    const uint32_t minContrast = 10;
    uint16_t samples_top[7] = {}, samples_bottom[7] = {};
    uint16_t samples_left[7] = {}, samples_right[7] = {};
    int validSamples = 0;
    int lastWidth = 0, lastHeight = 0;
    const int agreeTolerance = 5;
    uint32_t staleRow0 = UINT32_MAX, staleMid = UINT32_MAX, staleLast = UINT32_MAX;
    int staleCount = 0;
    int staleSeek = -1;
    const int maxStale = 3;
    bool staleAbort = false;

    auto pickBest = [](uint16_t* v, int n) -> uint16_t {
      uint16_t best = v[0];
      int bestCount = 0;
      for (int i = 0; i < n; i++)
      {
        int count = 0;
        for (int j = 0; j < n; j++)
          if (v[j] == v[i])
            count++;
        if (count > bestCount)
        {
          bestCount = count;
          best = v[i];
        }
      }
      if (bestCount >= 2)
        return best;
      std::sort(v, v + n);
      return v[n / 2];
    };

    auto countSupport = [&agreeTolerance](uint16_t* v, int n, uint16_t picked) -> int {
      int support = 0;
      for (int i = 0; i < n; i++)
        if (std::abs((int)v[i] - (int)picked) <= agreeTolerance)
          support++;
      return support;
    };

    for (int s = 0; s < numSeeks && validSamples < numSeeks; s++)
    {
      if (s_detectCancel.load() || s_detectCacheStarved.load())
        break;
      if (s > 0 && detect_wait_for_cache(kDetectCacheTargetPct, 8000) < 0)
        break; // cancelled

      bool usable = false;
      for (int retry = 0; retry <= maxRetries && !usable; retry++)
      {
        // P5-44: a stop joins this thread (aml_dv_detect_active_area_stop), so every loop
        // here ends at the cancel; the drain below would software-decode the buffered 4K
        // frames (~0.5 s measured at a stop during a DV start, ugoos, 2026-11-09)
        if (s_detectCancel.load() || s_detectCacheStarved.load())
          break;
        int seekPct = seekPercents[s] + retry;
        if (seekPct > 90)
          break;
        if (fmtCtx->duration > 0)
        {
          avcodec_flush_buffers(codecCtx);
          av_seek_frame(fmtCtx, -1, fmtCtx->duration * seekPct / 100, AVSEEK_FLAG_BACKWARD);
        }
        else if (s > 0 || retry > 0)
          break; // unseekable - one attempt only

        bool gotFrame = false;
        for (int vidPkts = 0; vidPkts < 50 && !gotFrame && !s_detectCancel.load();)
        {
          if (av_read_frame(fmtCtx, pkt) < 0)
            break;
          if (pkt->stream_index != videoIdx)
          {
            av_packet_unref(pkt);
            continue;
          }
          vidPkts++;
          avcodec_send_packet(codecCtx, pkt);
          av_packet_unref(pkt);
          if (avcodec_receive_frame(codecCtx, frame) == 0)
            gotFrame = true;
        }
        if (s_detectCancel.load())
          break;
        if (!gotFrame)
        {
          avcodec_send_packet(codecCtx, nullptr);
          if (avcodec_receive_frame(codecCtx, frame) == 0)
            gotFrame = true;
        }
        if (!gotFrame || !frame->data[0] || frame->width < 64 || frame->height < 64)
          continue;

        lastWidth = frame->width;
        lastHeight = frame->height;
        const int stride = frame->linesize[0];
        const uint8_t* yData = frame->data[0];
        const bool isP010 =
            (frame->format == AV_PIX_FMT_P010LE || frame->format == AV_PIX_FMT_P010BE);
        const bool is10bit = isP010 || frame->format == AV_PIX_FMT_YUV420P10LE ||
                             frame->format == AV_PIX_FMT_YUV420P10BE;
        const int shift = isP010 ? 8 : (is10bit ? 2 : 0);
        auto getY = [&](int row, int col) -> uint32_t {
          if (is10bit)
            return reinterpret_cast<const uint16_t*>(yData + row * stride)[col] >> shift;
          return yData[row * stride + col];
        };

        uint32_t row0Y = getY(0, lastWidth / 2);
        uint32_t midY = getY(lastHeight / 2, lastWidth / 2);
        uint32_t lastY = getY(lastHeight - 1, lastWidth / 2);
        uint32_t borderY = std::min(row0Y, lastY);
        uint32_t vContrast = (midY > borderY) ? (midY - borderY) : 0;
        uint32_t col0Y = getY(lastHeight / 2, 0);
        uint32_t colLastY = getY(lastHeight / 2, lastWidth - 1);
        uint32_t colBorderY = std::min(col0Y, colLastY);
        uint32_t hContrast = (midY > colBorderY) ? (midY - colBorderY) : 0;
        uint32_t contrast = std::max(vContrast, hContrast);

        if (row0Y == staleRow0 && midY == staleMid && lastY == staleLast)
        {
          // counted once per position: the +1% retries of a short film stay in one GOP
          if (s != staleSeek && ++staleCount >= maxStale)
          {
            CLog::Log(LOGWARNING, "DetectActiveArea: identical frames - seeks broken, aborting");
            staleAbort = true;
            break;
          }
        }
        else
        {
          staleCount = 0;
          staleRow0 = row0Y;
          staleMid = midY;
          staleLast = lastY;
        }
        staleSeek = s;
        if (contrast < minContrast)
          continue;
        usable = true;
      }

      if (staleAbort)
      {
        s_detectState.store(DV_DETECT_FAILED);
        goto cleanup;
      }
      if (!usable)
        continue;

      const int stride = frame->linesize[0];
      const uint8_t* yData = frame->data[0];
      const bool isP010 =
          (frame->format == AV_PIX_FMT_P010LE || frame->format == AV_PIX_FMT_P010BE);
      const bool is10bit = isP010 || frame->format == AV_PIX_FMT_YUV420P10LE ||
                           frame->format == AV_PIX_FMT_YUV420P10BE;
      const int shift = isP010 ? 8 : (is10bit ? 2 : 0);
      const int sampleW = std::min(64, lastWidth / 2);
      const int sampleStartX = lastWidth / 2 - sampleW / 2;
      auto getY = [&](int row, int col) -> uint32_t {
        if (is10bit)
          return reinterpret_cast<const uint16_t*>(yData + row * stride)[col] >> shift;
        return yData[row * stride + col];
      };

      // Adaptive threshold: midpoint between border and content luma.
      uint32_t borderAvg = 0, contentAvg = 0;
      for (int i = 0; i < sampleW; i++)
        borderAvg += getY(0, sampleStartX + i);
      for (int i = 0; i < sampleW; i++)
        contentAvg += getY(lastHeight / 2, sampleStartX + i);
      borderAvg /= sampleW;
      contentAvg /= sampleW;
      uint32_t scanThreshold = (borderAvg + contentAvg) / 2;

      // dark up to the middle until a picture line is found: that is not "no bar"
      uint16_t sTop = static_cast<uint16_t>(lastHeight / 2);
      uint16_t sBottom = sTop;
      uint16_t sLeft = 0, sRight = 0;
      for (int row = 0; row < lastHeight / 2; row++)
      {
        uint32_t sum = 0;
        for (int i = 0; i < sampleW; i++)
          sum += getY(row, sampleStartX + i);
        if (sum / sampleW > scanThreshold)
        {
          sTop = static_cast<uint16_t>(row);
          break;
        }
      }
      for (int row = lastHeight - 1; row >= lastHeight / 2; row--)
      {
        uint32_t sum = 0;
        for (int i = 0; i < sampleW; i++)
          sum += getY(row, sampleStartX + i);
        if (sum / sampleW > scanThreshold)
        {
          sBottom = static_cast<uint16_t>(lastHeight - 1 - row);
          break;
        }
      }
      // L/R only when frame is narrower than 16:9 (pillarbox possible).
      if (lastWidth * 1000 / lastHeight < 1778)
      {
        const int sampleH = std::min(64, lastHeight / 2);
        const int sampleStartY = lastHeight / 2 - sampleH / 2;
        uint32_t lrBorderAvg = 0, lrContentAvg = 0;
        for (int i = 0; i < sampleH; i++)
          lrBorderAvg += getY(sampleStartY + i, 0);
        for (int i = 0; i < sampleH; i++)
          lrContentAvg += getY(sampleStartY + i, lastWidth / 2);
        lrBorderAvg /= sampleH;
        lrContentAvg /= sampleH;
        uint32_t lrThreshold = (lrBorderAvg + lrContentAvg) / 2;
        for (int col = 0; col < lastWidth / 2; col++)
        {
          uint32_t sum = 0;
          for (int i = 0; i < sampleH; i++)
            sum += getY(sampleStartY + i, col);
          if (sum / sampleH > lrThreshold)
          {
            sLeft = static_cast<uint16_t>(col);
            break;
          }
        }
        for (int col = lastWidth - 1; col >= lastWidth / 2; col--)
        {
          uint32_t sum = 0;
          for (int i = 0; i < sampleH; i++)
            sum += getY(sampleStartY + i, col);
          if (sum / sampleH > lrThreshold)
          {
            sRight = static_cast<uint16_t>(lastWidth - 1 - col);
            break;
          }
        }
      }

      samples_top[validSamples] = sTop;
      samples_bottom[validSamples] = sBottom;
      samples_left[validSamples] = sLeft;
      samples_right[validSamples] = sRight;
      validSamples++;
      CLog::Log(LOGDEBUG, "DetectActiveArea: sample {}: T={} B={} L={} R={}", validSamples,
                sTop, sBottom, sLeft, sRight);
    }

    // a cancelled scan publishes nothing: its stopper (a stop, or the next file's start,
    // which has already reset the offsets) owns the state
    if (s_detectCancel.load())
      goto cleanup;
    if (s_detectCacheStarved.load())
    {
      s_detectState.store(DV_DETECT_SKIPPED);
      goto cleanup;
    }
    if (validSamples == 0)
      goto cleanup;

    // Require enough coverage (at most 1 failed position).
    {
      const int minUsable = numSeeks - 1;
      if (validSamples < minUsable)
      {
        CLog::Log(LOGINFO, "DetectActiveArea: insufficient coverage ({}/{}) - skipping",
                  validSamples, numSeeks);
        s_detectState.store(DV_DETECT_SKIPPED);
        goto cleanup;
      }
    }

    detTop = pickBest(samples_top, validSamples);
    detBottom = pickBest(samples_bottom, validSamples);

    // T/B consensus (majority; symmetric fallback; corroboration; else IMAX bail).
    {
      int required = (validSamples + 1) / 2;
      if (required < 2)
        required = 2;
      int topSupport = countSupport(samples_top, validSamples, detTop);
      int botSupport = countSupport(samples_bottom, validSamples, detBottom);
      bool topOk = topSupport >= required;
      bool botOk = botSupport >= required;
      bool corroborated = !topOk && !botOk && topSupport >= 2 && botSupport >= 2 &&
                          std::abs((int)detTop - (int)detBottom) <= agreeTolerance;
      if (corroborated)
        detTop = detBottom = (topSupport >= botSupport) ? detTop : detBottom;
      else if (!topOk && !botOk && validSamples >= 3)
      {
        CLog::Log(LOGINFO, "DetectActiveArea: no T/B consensus - skipping");
        s_detectState.store(DV_DETECT_SKIPPED);
        goto cleanup;
      }
      else if (topOk && !botOk)
        detBottom = detTop;
      else if (botOk && !topOk)
        detTop = detBottom;
    }

    // Variable-AR guard: significant bars but any sample full-frame => IMAX, bail.
    if (detTop > 0 || detBottom > 0)
    {
      uint16_t minSignificant = static_cast<uint16_t>(lastHeight / 40);
      if (detTop >= minSignificant || detBottom >= minSignificant)
      {
        for (int i = 0; i < validSamples; i++)
        {
          if (samples_top[i] <= agreeTolerance || samples_bottom[i] <= agreeTolerance)
          {
            CLog::Log(LOGINFO, "DetectActiveArea: variable AR - skipping to avoid IMAX crop");
            s_detectState.store(DV_DETECT_SKIP_IMAX);
            goto cleanup;
          }
        }
      }
    }

    // the bars are centred, and a dark picture edge only makes one look larger
    if (std::abs((int)detTop - (int)detBottom) > agreeTolerance)
      detTop = detBottom = std::min(detTop, detBottom);

    detLeft = pickBest(samples_left, validSamples);
    detRight = pickBest(samples_right, validSamples);

    // L/R: majority support AND symmetric, else drop.
    {
      int lrRequired = (validSamples + 1) / 2;
      if (lrRequired < 2)
        lrRequired = 2;
      int leftSupport = countSupport(samples_left, validSamples, detLeft);
      int rightSupport = countSupport(samples_right, validSamples, detRight);
      if (leftSupport < lrRequired || rightSupport < lrRequired ||
          (detLeft && detRight &&
           std::abs((int)detLeft - (int)detRight) > (int)std::max(detLeft, detRight) / 10))
        detLeft = detRight = 0;
    }

    // Validate and snap to a common aspect ratio.
    if (detTop || detBottom || detLeft || detRight)
    {
      const int activeW = lastWidth - detLeft - detRight;
      const int activeH = lastHeight - detTop - detBottom;
      bool filmShape = false;
      if (activeW > 0 && activeH > 0)
      {
        const uint32_t arX1000 = static_cast<uint32_t>(int64_t{activeW} * 1000 / activeH);
        const uint32_t frameAR = (lastWidth * 1000) / lastHeight;
        filmShape = arX1000 >= 1200 && arX1000 <= 2900;
        if (filmShape)
        {
          uint32_t bestAR = arX1000, bestDist = UINT32_MAX;
          for (auto ar : s_commonAR)
          {
            uint32_t dist = (arX1000 > ar) ? (arX1000 - ar) : (ar - arX1000);
            if (dist < bestDist)
            {
              bestDist = dist;
              bestAR = ar;
            }
          }
          if (bestDist * 100 > arX1000 * 5)
            bestAR = arX1000;
          if (bestAR >= frameAR)
          {
            uint32_t snapH = (lastWidth * 1000 + bestAR / 2) / bestAR;
            if (snapH > (uint32_t)lastHeight)
              snapH = lastHeight;
            uint16_t tb = static_cast<uint16_t>((lastHeight - snapH) / 2);
            detTop = tb;
            detBottom = tb;
            detLeft = 0;
            detRight = 0;
          }
          else
          {
            uint32_t snapW = (lastHeight * bestAR + 500) / 1000;
            if (snapW > (uint32_t)lastWidth)
              snapW = lastWidth;
            uint16_t lr = static_cast<uint16_t>((lastWidth - snapW) / 2);
            detLeft = lr;
            detRight = lr;
            detTop = 0;
            detBottom = 0;
          }
          CLog::Log(LOGINFO, "DetectActiveArea: {}x{} -> T={} B={} L={} R={} ({} samples)",
                    lastWidth, lastHeight, detTop, detBottom, detLeft, detRight, validSamples);
        }
      }
      // not measured, which is not the same as no bars: those would overrule the film's L5
      if (!filmShape)
      {
        CLog::Log(LOGINFO, "DetectActiveArea: T={} B={} L={} R={} is no film's shape - skipping",
                  detTop, detBottom, detLeft, detRight);
        s_detectState.store(DV_DETECT_SKIPPED);
        goto cleanup;
      }
    }
  }

  s_detectedTop.store(detTop);
  s_detectedBottom.store(detBottom);
  s_detectedLeft.store(detLeft);
  s_detectedRight.store(detRight);
  s_detectState.store(DV_DETECT_OK);
  s_detectStable.store(true);
  if (detTop || detBottom || detLeft || detRight)
    CLog::Log(LOGINFO, "DetectActiveArea: L5 offsets ready T={} B={} L={} R={}", detTop,
              detBottom, detLeft, detRight);

cleanup:
  s_detectThrottleActive.store(false);
  if (s_detectCacheStarved.load() && s_detectState.load() == DV_DETECT_RUNNING)
    s_detectState.store(DV_DETECT_SKIPPED);
  if (s_detectState.load() == DV_DETECT_RUNNING)
    s_detectState.store(DV_DETECT_FAILED);
  if (frame)
    av_frame_free(&frame);
  if (pkt)
    av_packet_free(&pkt);
  if (codecCtx)
    avcodec_free_context(&codecCtx);
  if (fmtCtx)
    avformat_close_input(&fmtCtx);
  if (avioCtx)
  {
    // AVFMT_FLAG_CUSTOM_IO means ffmpeg never freed pb, so we own it. Free the
    // (possibly ffmpeg-reallocated) buffer first, then the context - neither is
    // freed by avio_context_free() on its own.
    av_freep(&avioCtx->buffer);
    avio_context_free(&avioCtx);
  }
}

void aml_dv_detect_set_file(const std::string& path)
{
  std::unique_lock lock(s_detectFileMutex);
  s_detectFilePath = path;
}

void aml_dv_detect_active_area_start()
{
  s_detectCancel.store(false);
  s_detectThrottleActive.store(false);
  s_detectCacheStarved.store(false);
  s_detectStable.store(false);
  s_detectState.store(DV_DETECT_FAILED);
  s_detectedTop.store(0);
  s_detectedBottom.store(0);
  s_detectedLeft.store(0);
  s_detectedRight.store(0);

  std::string filePath;
  {
    std::unique_lock lock(s_detectFileMutex);
    filePath = s_detectFilePath;
  }
  if (filePath.empty())
    filePath = g_application.CurrentFile(); // fallback
  if (filePath.empty())
  {
    CLog::Log(LOGWARNING, "DetectActiveArea: no file path available");
    return;
  }

  if (s_detectThread.joinable())
  {
    s_detectCancel.store(true);
    s_detectThread.join();
    s_detectCancel.store(false);
  }
  s_detectState.store(DV_DETECT_RUNNING);
  s_detectThread = std::thread([filePath]() { DetectActiveAreaFromFile(filePath); });
}

void aml_dv_detect_active_area_stop()
{
  s_detectCancel.store(true);
  s_detectStable.store(false);
  s_detectState.store(DV_DETECT_FAILED);
  if (s_detectThread.joinable())
    s_detectThread.join();
}

void aml_dv_set_geometric_active_area(int codedW, int codedH)
{
  // Hard-cropped (non-16:9 coded frame) content, e.g. 3840x1600, is centred in a
  // 16:9 output so the display scaler adds letterbox/pillarbox bars the source RPU
  // L5 cannot describe (the whole coded frame is active). Derive those bars purely
  // geometrically - the frame vs its 16:9 envelope - and publish them as the
  // active-area offsets, so BitstreamConverter injects them (matching the donor
  // builds' kernel level5_h_o). No pixel scan / background decode needed.
  uint16_t top = 0, bottom = 0, left = 0, right = 0;
  if (codedW > 0 && codedH > 0)
  {
    const int refH = codedW * 9 / 16; // 16:9 envelope height at this width
    const int refW = codedH * 16 / 9; // 16:9 envelope width at this height
    if (refH > codedH) // wider than 16:9 -> letterbox (top/bottom bars)
      top = bottom = static_cast<uint16_t>((refH - codedH) / 2);
    else if (refW > codedW) // taller than 16:9 -> pillarbox (left/right bars)
      left = right = static_cast<uint16_t>((refW - codedW) / 2);
  }
  s_detectedTop.store(top);
  s_detectedBottom.store(bottom);
  s_detectedLeft.store(left);
  s_detectedRight.store(right);
  s_detectState.store((top || bottom || left || right) ? DV_DETECT_OK : DV_DETECT_SKIP_NON16X9);
  s_detectStable.store(true);
  CLog::Log(LOGINFO, "AMLUtils::{} - geometric active area {}x{} -> T={} B={} L={} R={}",
            __FUNCTION__, codedW, codedH, top, bottom, left, right);
}

// DV L5 "osdst": the GUI thread reports OSD/subtitle visibility here; the video
// thread reads the combined state so the RPU L5 masking can be lifted while an
// overlay is shown (otherwise OSD/subs in the letterbox bar region get masked).
static std::atomic<bool> s_dvOsdVisible{false};
static std::atomic<bool> s_dvSubsVisible{false};
static std::atomic<bool> s_dvPlaneSubsVisible{false};
static std::atomic<bool> s_dvSubsEnabled{false};

void aml_dv_set_osd_visible(bool visible)
{
  s_dvOsdVisible.store(visible);
}

void aml_dv_set_subtitles_visible(bool visible)
{
  s_dvSubsVisible.store(visible);
}

void aml_dv_set_plane_subtitles_visible(bool visible)
{
  s_dvPlaneSubsVisible.store(visible);
}

void aml_dv_set_subtitles_enabled(bool enabled)
{
  s_dvSubsEnabled.store(enabled);
}

bool aml_dv_l5_overlay_visible()
{
  return s_dvOsdVisible.load() || s_dvSubsVisible.load() || s_dvPlaneSubsVisible.load() ||
         s_dvSubsEnabled.load();
}

namespace
{
std::atomic<int64_t> s_pollReturnUs{0};
std::atomic<bool> s_lastPresentRendered{false};

int64_t steady_us()
{
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
} // namespace

void aml_note_poll_return()
{
  s_pollReturnUs = steady_us();
}

int64_t aml_poll_return_us()
{
  return s_pollReturnUs.load();
}

void aml_note_present(bool rendered)
{
  s_lastPresentRendered = rendered;
}

bool aml_last_present_rendered()
{
  return s_lastPresentRendered.load();
}

namespace
{
std::mutex s_holdMutex;
std::condition_variable s_holdCond;
int s_holdDepth = 0;
bool s_presenterRunning = false;
unsigned int s_parkedEpoch = 0;
std::atomic<unsigned int> s_displayEpoch{1};
std::atomic<bool> s_videoPresenter{false};
int s_wakeFd = -1;
std::vector<AmlEpochHold> s_holds; // the holds held now
AmlEpochHold s_epochHold; // the hold whose release started s_epochHoldEpoch
unsigned int s_epochHoldEpoch = 0;
// test (5.B2-1): special://profile/outputdrive_cstall holds "<ms>"; C withholds its ack of a
// mode set's park that long, so a value over 2 s reaches the park timeout
int s_cstallMs = 0;
int s_cstallNth = 0; //!< 0: every mode set
int s_cstallSets = 0;
unsigned int s_cstallEpoch = 0;
std::chrono::steady_clock::time_point s_cstallUntil;
// test (5H-G2 parkflip): see aml_presenter_set_test_parkflip
std::atomic<int> s_pfMs{0};
std::atomic<bool> s_pfArm{false}; //!< the next UI commit is the park's
std::atomic<bool> s_pfTook{false}; //!< C took a commit for the armed park
std::atomic<bool> s_pfMainStall{false};
unsigned int s_pfEpoch = 0; //!< under s_holdMutex
std::chrono::steady_clock::time_point s_pfStart;
// 5.B2-1: the holds taken while a mode set's hold is held, logged at its release
unsigned int s_parkSet = 0;
int s_parkSetTid = 0;
int s_parkCount = 0;
std::string s_parkSites;
//! 5.B2-5b: the epoch the outer mode set hold started
unsigned int s_parkSetEpoch = 0;
} // namespace

bool aml_presenter_hold_acquire(const char* site, unsigned int* heldEpoch)
{
  // test (5H-G2 parkflip): before the hold mutex (C's loop takes it every pass), wait for C's next
  // UI commit, so this park meets a UI flip in flight
  bool parkFlip = false;
  if (const int pfMs = s_pfMs.load(); pfMs > 0 && site && strcmp(site, "mode set") == 0)
  {
    s_pfTook = false;
    s_pfArm = true;
    const auto armed = std::chrono::steady_clock::now();
    while (!s_pfTook.load() &&
           std::chrono::steady_clock::now() - armed < std::chrono::milliseconds(500))
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    s_pfArm = false;
    parkFlip = s_pfTook.load();
    if (parkFlip)
      s_pfMainStall = true;
    else
      CLog::Log(LOGWARNING, "PARKFLIP no UI commit in 500 ms (void)");
  }
  std::unique_lock lock = LOCKWAIT::Take(s_holdMutex, LOCKWAIT::HOLD);
  s_holdDepth++;
  s_holds.push_back({site, static_cast<int>(gettid()), 0});
  if (!s_parkSetTid && site && strcmp(site, "mode set") == 0)
  {
    s_parkSetTid = static_cast<int>(gettid());
    s_parkCount = 0;
    s_parkSites.clear();
    ++s_parkSet;
  }
  if (s_parkSetTid)
  {
    ++s_parkCount;
    s_parkSites += (s_parkSites.empty() ? "" : ",") + std::string(site ? site : "?");
  }
  // 5.B2-7: W's park is the only hold; a nested one is an inline fallback (C did not answer).
  // 5.B3-7b: W's hotplug park holds its Restore's mode set park, by design
  const bool restoreInHotplug = s_holdDepth == 2 && site && strcmp(site, "mode set") == 0 &&
                                s_holds.front().site &&
                                strcmp(s_holds.front().site, "hotplug") == 0 &&
                                s_holds.front().tid == static_cast<int>(gettid());
  if (s_holdDepth > 1 && OUTPUT::PlaneOffOnC() && !restoreInHotplug)
    CLog::Log(LOGERROR, "PARK depth {} site={} under site={}", s_holdDepth, site ? site : "?",
              s_holds.front().site ? s_holds.front().site : "?");
  const unsigned int epoch = ++s_displayEpoch;
  if (heldEpoch)
    *heldEpoch = epoch;
  if (s_parkSetTid == static_cast<int>(gettid()) && s_parkCount == 1)
    s_parkSetEpoch = epoch;
  if (parkFlip)
  {
    s_pfEpoch = epoch;
    s_pfStart = std::chrono::steady_clock::now();
  }
  if (!s_presenterRunning)
    return true;
  if (s_cstallMs > 0 && site && strcmp(site, "mode set") == 0 &&
      (s_cstallNth == 0 || ++s_cstallSets == s_cstallNth))
  {
    s_cstallEpoch = epoch;
    s_cstallUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(s_cstallMs);
    CLog::Log(LOGWARNING, "OUTPUTDRIVE: test park ack withheld {} ms (epoch {})", s_cstallMs,
              epoch);
  }
  if (s_wakeFd >= 0)
  {
    const uint64_t one = 1;
    if (write(s_wakeFd, &one, sizeof(one)) < 0)
      CLog::Log(LOGDEBUG, "aml_presenter_hold_acquire - wake failed: {}", strerror(errno));
  }
  // The coordinator never waits on this thread, so it acknowledges within one
  // iteration (a vsync, 50 ms without vblanks). The bound only guards a hang:
  // a display transaction that never runs is worse than one that races a QBUF.
  const auto start = std::chrono::steady_clock::now();
  bool warned = false;
  // 5.B2-5b (review N1): an ack of a later epoch is one too, as C stays held across them (epochs
  // only grow); off keeps today's wait for this exact epoch
  const bool laterAckCounts = OUTPUT::ModeSetsOnW();
  while (s_presenterRunning &&
         (laterAckCounts ? s_parkedEpoch < epoch : s_parkedEpoch != epoch))
  {
    s_holdCond.wait_for(lock, std::chrono::milliseconds(20));
    const auto waited = std::chrono::steady_clock::now() - start;
    if (!warned && waited > std::chrono::milliseconds(100))
    {
      CLog::Log(LOGWARNING, "aml_presenter_hold_acquire - coordinator slow to park (epoch {})",
                epoch);
      warned = true;
    }
    if (waited > std::chrono::seconds(2))
    {
      CLog::Log(LOGERROR, "RPTIMEOUT presenter_hold: aml_presenter_hold_acquire - coordinator "
                          "did not park in 2 s, proceeding (epoch {})", epoch);
      return false;
    }
  }
  return true;
}

bool aml_presenter_hold_rewait(unsigned int epoch, int ms)
{
  std::unique_lock lock = LOCKWAIT::Take(s_holdMutex, LOCKWAIT::HOLD);
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (s_presenterRunning && s_holdDepth > 0 && s_parkedEpoch < epoch)
  {
    if (std::chrono::steady_clock::now() >= until)
    {
      lock.unlock();
      CLog::Log(LOGERROR,
                "RPTIMEOUT presenter_rewait: coordinator did not park in {} ms (epoch {})", ms,
                epoch);
      return false;
    }
    s_holdCond.wait_for(lock, std::chrono::milliseconds(20));
  }
  return s_holdDepth > 0 || !s_presenterRunning;
}

bool aml_presenter_parked()
{
  std::unique_lock lock = LOCKWAIT::Take(s_holdMutex, LOCKWAIT::HOLD);
  if (s_holdDepth <= 0)
    return false;
  if (!s_presenterRunning)
    return true;
  // epochs only grow (one per acquire and release)
  return s_parkSetTid != 0 && s_parkedEpoch >= s_parkSetEpoch;
}

void aml_presenter_hold_release()
{
  std::string parks;
  std::unique_lock lock = LOCKWAIT::Take(s_holdMutex, LOCKWAIT::HOLD);
  if (s_holdDepth > 0)
    s_holdDepth--;
  const unsigned int epoch = ++s_displayEpoch;
  // a thread releases its holds in reverse order (CAmlPresenterHold is scoped)
  const int tid = static_cast<int>(gettid());
  for (auto it = s_holds.rbegin(); it != s_holds.rend(); ++it)
  {
    if (it->tid == tid)
    {
      s_epochHold = *it;
      s_epochHold.releaseNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
      s_epochHoldEpoch = epoch;
      if (s_parkSetTid == tid && it->site && strcmp(it->site, "mode set") == 0)
      {
        parks = StringUtils::Format("PARK set={} n={} sites={}", s_parkSet, s_parkCount,
                                    s_parkSites);
        s_parkSetTid = 0;
      }
      s_holds.erase(std::next(it).base());
      break;
    }
  }
  lock.unlock();
  if (!parks.empty())
    CLog::Log(LOGINFO, "{}", parks);
}

bool aml_presenter_check_hold(unsigned int& epoch, bool park, AmlEpochHold* hold)
{
  std::unique_lock lock = LOCKWAIT::Take(s_holdMutex, LOCKWAIT::HOLD);
  epoch = s_displayEpoch.load();
  if (hold)
    *hold = s_epochHoldEpoch == epoch ? s_epochHold : AmlEpochHold{};
  if (s_holdDepth == 0)
    return false;
  if (park && s_parkedEpoch != epoch)
  {
    if (epoch == s_cstallEpoch && std::chrono::steady_clock::now() < s_cstallUntil)
      return true;
    s_parkedEpoch = epoch;
    s_holdCond.notify_all();
    if (s_pfEpoch != 0 && epoch == s_pfEpoch)
    {
      CLog::Log(LOGWARNING, "PARKFLIP ack epoch={} waited_ms={} (the flip in flight ended)", epoch,
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - s_pfStart)
                    .count());
      s_pfEpoch = 0;
    }
  }
  return true;
}

unsigned int aml_presenter_epoch()
{
  return s_displayEpoch.load();
}

namespace
{
std::atomic<bool> s_displayStateOn{false};
std::atomic<uint64_t> s_timingInputsGen{0};
std::vector<std::string> s_vconfigureSkip; // written once, before s_vconfigureLatched
std::atomic<bool> s_vconfigureLatched{false};
std::atomic<bool> s_vconfigureOn{false};
// 5.V3; written once, before s_geometryTickLatched
std::vector<std::string> s_geometryTickSkip;
SGeometryTickHooks s_geometryTickHooks;
std::atomic<bool> s_geometryTickLatched{false};
std::atomic<bool> s_geometryTickOn{false};
std::atomic<bool> s_geometryTickInputs{false}; //!< on and no geometrytick_skip V3-3

// a skipped 5.V3 sub-step takes the ones that need it along (plan §2)
void AddGeometryTickSkipDependents(std::vector<std::string>& list)
{
  static constexpr std::pair<const char*, const char*> needs[] = {
      {"V3-3", "V3-4"}, {"V3-3", "V3-5"}, {"V3-3", "V3-7"}, {"V3-4", "V3-5"},
      {"V3-4", "V3-7"}, {"V3-5", "V3-4"}};
  const auto listed = [&](const char* substep)
  { return std::find(list.begin(), list.end(), substep) != list.end(); };
  for (bool added = true; added;)
  {
    added = false;
    for (const auto& [substep, dependent] : needs)
    {
      if (listed(substep) && !listed(dependent))
      {
        list.emplace_back(dependent);
        added = true;
      }
    }
  }
}

// test hooks for 5.V3's gates (Q1), read with the latch (on or off)
SGeometryTickHooks ReadGeometryTickHooks()
{
  SGeometryTickHooks hooks;
  if (aml_test_hook("geometrytick_shadow"))
  {
    hooks.shadow = true;
    CLog::Log(LOGWARNING, "GEOMETRYTICK test: shadow (parsed only: shadow A is V3-2's, B V3-3's)");
  }
  if (aml_test_hook("geometrytick_rateshadow"))
  {
    hooks.rateShadow = true;
    CLog::Log(LOGWARNING,
              "GEOMETRYTICK test: rate shadow (parsed only: V3-4's, OUTDIAG-V3 builds)");
  }
  if (const auto line = OUTPUT::ReadTestSwitch("geometrytick_gfxhold"))
  {
    hooks.gfxHoldMs = std::max(0, std::atoi(line->c_str()));
    CLog::Log(LOGWARNING, "GEOMETRYTICK test: gfx lock held {} ms at a notice", hooks.gfxHoldMs);
  }
  if (aml_test_hook("geometrytick_fsbeforenotice"))
  {
    hooks.fsBeforeNotice = true;
    CLog::Log(LOGWARNING, "GEOMETRYTICK test: fullscreen before the notice");
  }
  if (aml_test_hook("geometrytick_reopenpending"))
  {
    hooks.reopenPending = true;
    CLog::Log(LOGWARNING, "GEOMETRYTICK test: a reopen while the notice is pending");
  }
  if (const auto line = OUTPUT::ReadTestSwitch("geometrytick_vadj1fail"))
  {
    hooks.vadj1FailCalls = std::max(0, std::atoi(line->c_str()));
    CLog::Log(LOGWARNING, "GEOMETRYTICK test: the first {} vadj1 enables fail",
              hooks.vadj1FailCalls);
  }
  return hooks;
}
} // namespace

void aml_displaystate_init()
{
  static std::once_flag once;
  std::call_once(once,
                 []
                 {
                   const bool off = OUTPUT::COutputWorker::SwitchedOff() ||
                                    XFILE::CFile::Exists("special://profile/displaystate_off");
                   s_displayStateOn = !off;
                   CLog::Log(LOGINFO, "OUTPUT: display state {}", off ? "off" : "on");

                   // never OutputDriveOn() here: it calls this init
                   bool vconfigure = false;
                   const char* reason;
                   if (off)
                     reason = "display state off";
                   else if (!aml_presentation_validated())
                     reason = "not a validated SoC";
                   else if (XFILE::CFile::Exists("special://profile/vconfigure_off"))
                     reason = "vconfigure_off";
                   else
                   {
                     reason = "display state, validated SoC";
                     vconfigure = true;
                   }
                   s_vconfigureSkip = OUTPUT::ReadSkipList("vconfigure_skip", "VCONFIGURE");
                   s_vconfigureOn = vconfigure;
                   s_vconfigureLatched.store(true, std::memory_order_release);
                   CLog::Log(LOGINFO, "VCONFIGURE {} ({})", vconfigure ? "on" : "off", reason);

                   // 5.V3's switch, in vconfigure's form; never aml_geometrytick_on() here
                   const bool listed = aml_geometrytick_validated();
                   bool geometryTick = false;
                   if (!vconfigure)
                     reason = "vconfigure off";
                   else if (XFILE::CFile::Exists("special://profile/geometrytick_off"))
                     reason = "geometrytick_off";
                   else if (listed)
                   {
                     reason = "listed SoC";
                     geometryTick = true;
                   }
                   else
                     reason = "not in list";
                   s_geometryTickSkip = OUTPUT::ReadSkipList("geometrytick_skip", "GEOMETRYTICK");
                   if (!s_geometryTickSkip.empty())
                   {
                     AddGeometryTickSkipDependents(s_geometryTickSkip);
                     CLog::Log(LOGWARNING, "GEOMETRYTICK skip with dependents: {}",
                               StringUtils::Join(s_geometryTickSkip, ","));
                   }
                   s_geometryTickHooks = ReadGeometryTickHooks();
                   s_geometryTickOn = geometryTick;
                   s_geometryTickInputs =
                       geometryTick && std::find(s_geometryTickSkip.begin(),
                                                 s_geometryTickSkip.end(),
                                                 "V3-3") == s_geometryTickSkip.end();
                   s_geometryTickLatched.store(true, std::memory_order_release);
                   CLog::Log(LOGINFO, "GEOMETRYTICK {} ({})", geometryTick ? "on" : "off",
                             reason);
                 });
}

bool aml_displaystate_on()
{
  return s_displayStateOn.load(std::memory_order_relaxed);
}

bool aml_vconfigure_on()
{
  return s_vconfigureLatched.load(std::memory_order_acquire) &&
         s_vconfigureOn.load(std::memory_order_relaxed);
}

bool aml_vconfigure_skip(const std::string& substep)
{
  return s_vconfigureLatched.load(std::memory_order_acquire) && !substep.empty() &&
         std::find(s_vconfigureSkip.begin(), s_vconfigureSkip.end(), substep) !=
             s_vconfigureSkip.end();
}

bool aml_geometrytick_on()
{
  return s_geometryTickLatched.load(std::memory_order_acquire) &&
         s_geometryTickOn.load(std::memory_order_relaxed);
}

bool aml_geometrytick_inputs_on()
{
  return s_geometryTickLatched.load(std::memory_order_acquire) &&
         s_geometryTickInputs.load(std::memory_order_relaxed);
}

bool aml_geometrytick_skip(const std::string& substep)
{
  return s_geometryTickLatched.load(std::memory_order_acquire) && !substep.empty() &&
         std::find(s_geometryTickSkip.begin(), s_geometryTickSkip.end(), substep) !=
             s_geometryTickSkip.end();
}

SGeometryTickHooks aml_geometrytick_hooks()
{
  if (!s_geometryTickLatched.load(std::memory_order_acquire))
    return {};
  return s_geometryTickHooks;
}

namespace
{
// 5.E2 (plan §3); written once, before s_transactionLatched
std::vector<std::string> s_transactionSkip;
STransactionHooks s_transactionHooks;
const char* s_transactionReason = "not latched";
std::atomic<bool> s_transactionLatched{false};
std::atomic<bool> s_transactionOn{false};
std::atomic<bool> s_transactionShadowOn{false};
// 5.E2-7: the real loss path's session predicate (docs/phase5_e2_7_impl.md D1), and why not
std::atomic<bool> s_transactionLossBase{false};
const char* s_transactionLossReason = "not latched";
// 5.E2-7b: the frozen inbox's session predicate (docs/phase5_e2_7b_impl.md D1, r3 N-L2)
std::atomic<bool> s_transactionInbox{false};
// 5.G-1: the mid-play transaction switch (docs/phase5_g0_design.md §4.0)
std::atomic<bool> s_transactionMidPlay{false};

int TransactionHookMs(const char* name)
{
  const auto line = OUTPUT::ReadTestSwitch(name);
  if (!line)
    return 0;
  const int value = std::max(0, std::atoi(line->c_str()));
  CLog::Log(LOGWARNING, "TRANSACTION test: {} {}", name, value);
  return value;
}

bool TransactionHookFlag(const char* name)
{
  if (!aml_test_hook(name))
    return false;
  CLog::Log(LOGWARNING, "TRANSACTION test: {}", name);
  return true;
}

std::string TransactionHookWord(const char* name)
{
  const auto line = OUTPUT::ReadTestSwitch(name);
  if (!line)
    return {};
  std::string word = *line;
  StringUtils::Trim(word);
  CLog::Log(LOGWARNING, "TRANSACTION test: {} {}", name, word);
  return word;
}

// plan §9: parsed and logged only; the step that wires each one reads it
STransactionHooks ReadTransactionHooks()
{
  STransactionHooks hooks;
  hooks.seekDelayMs = TransactionHookMs("transaction_seekdelay");
  hooks.exc1 = TransactionHookFlag("transaction_exc1");
  hooks.noPicture = TransactionHookWord("transaction_nopicture");
  hooks.audioTimeCapS = std::atof(TransactionHookWord("transaction_audiotimecap").c_str());
  hooks.reopenDelayMs = TransactionHookMs("transaction_reopendelay");
  hooks.boundaryNoHold = TransactionHookFlag("transaction_boundarynohold");
  hooks.restoreCapsDelayMs = TransactionHookMs("transaction_restorecapsdelay");
  hooks.aeDevChange = TransactionHookFlag("transaction_aedevchange");
  hooks.noVideo = TransactionHookFlag("transaction_novideo");
  hooks.resumeDelayMs = TransactionHookMs("transaction_resumedelay");
  hooks.keepAlive = TransactionHookWord("transaction_keepalive");
  hooks.noticeAt = TransactionHookWord("transaction_noticeat");
  hooks.requestAt = TransactionHookWord("transaction_requestat");
  hooks.resumeWaitMs = TransactionHookMs("transaction_resumewait");
  hooks.exitFreeze = TransactionHookFlag("transaction_exitfreeze");
  hooks.forceLegacy = TransactionHookWord("transaction_forcelegacy");
  hooks.lossAt = TransactionHookWord("transaction_lossat");
  hooks.capForce = TransactionHookFlag("transaction_capforce");
  hooks.audioFullForce = TransactionHookFlag("transaction_audiofullforce");
  hooks.stopAt = TransactionHookWord("transaction_stopat");
  hooks.commitFail = TransactionHookFlag("transaction_commitfail");
  hooks.notCommitted = TransactionHookFlag("transaction_notcommitted");
  hooks.startDelayMs = TransactionHookMs("transaction_startdelay");
  hooks.adoptStallMs = TransactionHookMs("transaction_adoptstall");
  hooks.commitStallMs = TransactionHookMs("transaction_commitstall");
  hooks.adoptThrow = TransactionHookWord("transaction_adoptthrow");
  hooks.decideHoldMs = TransactionHookMs("transaction_decidehold");
  hooks.queueHoldMs = TransactionHookMs("transaction_queuehold");
  hooks.postHoldMs = TransactionHookMs("transaction_posthold");
  hooks.startingHoldMs = TransactionHookMs("transaction_startinghold");
  {
    std::vector<std::string> words =
        StringUtils::Split(TransactionHookWord("transaction_startcasdelay"), ' ');
    words.erase(std::remove(words.begin(), words.end(), ""), words.end());
    if (words.size() == 2 && (words[0] == "before" || words[0] == "after"))
    {
      hooks.startCasDelayAt = words[0];
      hooks.startCasDelayMs = std::max(0, std::atoi(words[1].c_str()));
    }
  }
  hooks.capsChange = TransactionHookFlag("transaction_capschange");
  hooks.lateDrop = TransactionHookFlag("transaction_latedrop");
  return hooks;
}
} // namespace

void aml_transaction_latch()
{
  static std::once_flag once;
  std::call_once(
      once,
      []
      {
        // the prerequisites with an accessor in today's code (plan §3); the rest are named
        // n/a with where they are decided, and do not take part in the decision yet
        const bool worker = !OUTPUT::COutputWorker::SwitchedOff();
        const bool displayState = aml_displaystate_on();
        const bool outputDrive = OUTPUT::OutputDriveOn();
        const bool hotplug = OUTPUT::HotplugWorkerOn();
        const bool vconfigure = aml_vconfigure_on();
        const bool geometryTick = aml_geometrytick_on();
        const bool timeline = PRESENTATION::TimelineClockActive().load();
        const bool off = XFILE::CFile::Exists("special://profile/transaction_off");
        const bool shadowOff = XFILE::CFile::Exists("special://profile/transaction_shadow_off");

        bool on = false;
        const char* reason;
        if (off)
          reason = "transaction_off";
        else if (!aml_presentation_validated())
          reason = "not a validated SoC";
        else if (!worker)
          reason = "outputworker off";
        else if (!displayState)
          reason = "display state off";
        else if (!outputDrive)
          reason = "outputdrive off";
        else if (!hotplug)
          reason = "hotplugworker off";
        else if (!vconfigure)
          reason = "vconfigure off";
        else if (!geometryTick)
          reason = "geometrytick off";
        else
        {
          // 5.G-6d: on by default where the matrix holds; transaction_off (above) is the exit
          reason = "default, n/a items not evaluated";
          on = true;
        }
        const auto onOff = [](bool v) { return v ? "on" : "off"; };
        // the per-open and per-stream switch files, as found at the latch (the open re-reads them)
        std::string files;
        for (const char* f : {"startgate_off", "heldstart_off", "scheduled_start_off",
                              "streamsplit_video_off", "disctime_off", "geometrytick_off",
                              "vconfigure_skip", "geometrytick_skip",
                              "outputdrive_skip", "wireprobe_off", "presentation_unvalidated",
                              "presentation_validated"})
          files += StringUtils::Format("{}{} {}", files.empty() ? "" : ", ", f,
                                       XFILE::CFile::Exists(std::string("special://profile/") + f)
                                           ? "present"
                                           : "absent");
        s_transactionSkip = OUTPUT::ReadSkipList("transaction_skip", "TRANSACTION");
        s_transactionHooks = ReadTransactionHooks();
        s_transactionReason = reason;
        s_transactionOn = on;
        // the shadow's bookkeeping is validated-only too (unvalidated audit step 2)
        s_transactionShadowOn = !off && !shadowOff && aml_presentation_validated();
        // 5.E2-7 (D1): the real loss path also needs keepsink, the coordinator and the tick
        // owner, read from the same inputs their owners read (ActiveAE INIT, GLES CreateNewWindow)
        const bool validated = aml_presentation_validated();
        const bool keepsink =
            validated && !XFILE::CFile::Exists("special://profile/keepsink_off");
        const auto settingsComponent = CServiceBroker::GetSettingsComponent();
        const bool coordinator = validated && settingsComponent &&
                                 settingsComponent->GetAdvancedSettings() &&
                                 settingsComponent->GetAdvancedSettings()
                                     ->m_videoPresentationCoordinator;
        const bool tickOwner = coordinator && validated &&
                               !XFILE::CFile::Exists("special://profile/tickowner_off");
        const char* lossReason;
        if (!on)
          lossReason = "transaction off";
        else if (shadowOff)
          lossReason = "transaction_shadow_off";
        else if (!keepsink)
          lossReason = "keepsink off";
        else if (!coordinator)
          lossReason = "coordinator off";
        else if (!tickOwner)
          lossReason = "tickowner off";
        else
          lossReason = "on";
        s_transactionLossReason = lossReason;
        s_transactionLossBase = on && !shadowOff && keepsink && coordinator && tickOwner;
        // 5.E2-7b (r3 N-L2): the codec term read once here, not per frozen pass (it stats a file)
        const bool codecSpeedFix = aml_codec_speed_fix();
        const bool inboxSkipped =
            std::find(s_transactionSkip.begin(), s_transactionSkip.end(), "inbox") !=
            s_transactionSkip.end();
        const bool resumeSkipped =
            std::find(s_transactionSkip.begin(), s_transactionSkip.end(), "resume") !=
            s_transactionSkip.end();
        s_transactionInbox = s_transactionLossBase.load() && !resumeSkipped && !inboxSkipped &&
                             codecSpeedFix;
        // the real loss path and fold (the loss base includes the transaction and its shadows).
        // 5.G-6: no opt-in: on with them; midplaytx_off is the exit
        const bool midPlayOff = XFILE::CFile::Exists("special://profile/midplaytx_off");
        const bool foldSkipped = std::find(s_transactionSkip.begin(), s_transactionSkip.end(),
                                           "fold") != s_transactionSkip.end();
        s_transactionMidPlay =
            s_transactionLossBase.load() && !resumeSkipped && !foldSkipped && !midPlayOff;
        s_transactionLatched.store(true, std::memory_order_release);
        CLog::Log(LOGINFO,
                  "TRANSACTION {} ({}) matrix=outputworker {}, displaystate {}, outputdrive {}, "
                  "hotplugworker {}, vconfigure {}, geometrytick {} ({}), "
                  "timelineclock {} (at the latch; not a condition: a dark boot starts it later, "
                  "the open's scheduled start reads it live), "
                  "coordinator n/a (no accessor; outputdrive requires it), "
                  "tickowner n/a (no accessor; GLES m_tickOwner), "
                  "keepsink n/a (no accessor; ActiveAE m_keepOutputAcrossDisplay), "
                  "files: {}, transaction_off {}, shadow {}",
                  onOff(on), reason, onOff(worker), onOff(displayState), onOff(outputDrive),
                  onOff(hotplug), onOff(vconfigure), onOff(geometryTick),
                  aml_geometrytick_validated() ? "listed SoC" : "not listed", onOff(timeline),
                  files, off ? "present" : "absent",
                  onOff(s_transactionShadowOn.load()));
        // 5.E2-7: the loss path's own line (the line above is E2-1's, unchanged)
        CLog::Log(LOGINFO,
                  "TRANSACTION real loss path {} ({}): keepsink {}, coordinator {}, tickowner {}, "
                  "skip resume {}",
                  s_transactionLossBase.load() && !aml_transaction_skip("resume") ? "on" : "off",
                  s_transactionLossBase.load() && aml_transaction_skip("resume")
                      ? "transaction_skip resume"
                      : lossReason,
                  onOff(keepsink), onOff(coordinator), onOff(tickOwner),
                  aml_transaction_skip("resume") ? "yes" : "no");
        // 5.E2-7b: the inbox's own line, on transaction sessions only (transaction_off keeps
        // E2-7's latch lines exactly)
        if (on)
          CLog::Log(LOGINFO, "TRANSACTION inbox {} ({})", s_transactionInbox.load() ? "on" : "off",
                    s_transactionInbox.load()      ? "the real loss path, codec speed fix on"
                    : !s_transactionLossBase.load() ? lossReason
                    : resumeSkipped                 ? "transaction_skip resume"
                    : inboxSkipped                  ? "transaction_skip inbox"
                                                    : "no codec speed fix");
        if (on)
          CLog::Log(LOGINFO, "TRANSACTION midplaytx {} ({})",
                    s_transactionMidPlay.load() ? "on" : "off",
                    s_transactionMidPlay.load()     ? "the real loss path, fold on"
                    : midPlayOff                    ? "midplaytx_off"
                    : !s_transactionLossBase.load() ? lossReason
                    : resumeSkipped                 ? "transaction_skip resume"
                                                    : "transaction_skip fold");
      });
}

bool aml_transaction_loss_base()
{
  return s_transactionLatched.load(std::memory_order_acquire) &&
         s_transactionLossBase.load(std::memory_order_relaxed);
}

bool aml_transaction_loss_real()
{
  return aml_transaction_loss_base() && !aml_transaction_skip("resume");
}

bool aml_transaction_loss_in_start()
{
  return aml_transaction_loss_real() && !aml_transaction_skip("lossinstart");
}

bool aml_transaction_fold()
{
  return aml_transaction_on() && aml_transaction_shadow_on() && !aml_transaction_skip("fold");
}

bool aml_transaction_amend()
{
  return aml_transaction_fold() && !aml_transaction_skip("amend");
}

bool aml_disc_screen_hold()
{
  static const bool off = XFILE::CFile::Exists("special://profile/discscreenhold_off");
  return aml_transaction_fold() && !off;
}

bool aml_transaction_inbox()
{
  return s_transactionLatched.load(std::memory_order_acquire) &&
         s_transactionInbox.load(std::memory_order_relaxed);
}

bool aml_midplaytx_on()
{
  return s_transactionLatched.load(std::memory_order_acquire) &&
         s_transactionMidPlay.load(std::memory_order_relaxed);
}

const char* aml_transaction_loss_reason()
{
  return s_transactionLatched.load(std::memory_order_acquire) ? s_transactionLossReason
                                                              : "not latched";
}

bool aml_transaction_on()
{
  return s_transactionLatched.load(std::memory_order_acquire) &&
         s_transactionOn.load(std::memory_order_relaxed);
}

const char* aml_transaction_reason()
{
  return s_transactionLatched.load(std::memory_order_acquire) ? s_transactionReason
                                                              : "not latched";
}

bool aml_transaction_shadow_on()
{
  return s_transactionLatched.load(std::memory_order_acquire) &&
         s_transactionShadowOn.load(std::memory_order_relaxed);
}

bool aml_transaction_skip(const std::string& substep)
{
  return s_transactionLatched.load(std::memory_order_acquire) && !substep.empty() &&
         std::find(s_transactionSkip.begin(), s_transactionSkip.end(), substep) !=
             s_transactionSkip.end();
}

STransactionHooks aml_transaction_hooks()
{
  if (!s_transactionLatched.load(std::memory_order_acquire))
    return {};
  return s_transactionHooks;
}

void aml_timing_inputs_bump()
{
  if (aml_displaystate_on())
    s_timingInputsGen.fetch_add(1, std::memory_order_release);
}

uint64_t aml_timing_inputs_gen()
{
  return s_timingInputsGen.load(std::memory_order_acquire);
}

void aml_presenter_set_test_cstall(int ms, int nth)
{
  std::unique_lock lock = LOCKWAIT::Take(s_holdMutex, LOCKWAIT::HOLD);
  s_cstallMs = ms;
  s_cstallNth = nth;
}

void aml_presenter_set_test_parkflip(int ms)
{
  if (s_pfMs.exchange(ms) != ms && ms > 0)
    CLog::Log(LOGWARNING, "PARKFLIP armed: a mode set's park meets a UI flip held {} ms", ms);
}

int aml_presenter_test_parkflip_commit()
{
  bool armed = true;
  if (!s_pfArm.compare_exchange_strong(armed, false))
    return 0;
  s_pfTook = true;
  const int ms = s_pfMs.load();
  CLog::Log(LOGWARNING, "PARKFLIP flip withheld {} ms (the park's UI commit)", ms);
  return ms;
}

bool aml_presenter_test_parkflip_mainstall()
{
  return s_pfMainStall.exchange(false);
}

void aml_presenter_set_running(bool running)
{
  std::unique_lock lock = LOCKWAIT::Take(s_holdMutex, LOCKWAIT::HOLD);
  s_presenterRunning = running;
  s_holdCond.notify_all();
}

void aml_presenter_set_wake_fd(int fd)
{
  std::unique_lock lock = LOCKWAIT::Take(s_holdMutex, LOCKWAIT::HOLD);
  s_wakeFd = fd;
}

void aml_presenter_wake()
{
  std::unique_lock lock = LOCKWAIT::Take(s_holdMutex, LOCKWAIT::HOLD);
  if (s_wakeFd < 0)
    return;
  const uint64_t one = 1;
  if (write(s_wakeFd, &one, sizeof(one)) < 0 && errno != EAGAIN)
    CLog::Log(LOGDEBUG, "aml_presenter_wake: {}", strerror(errno));
}

void aml_set_video_presenter_active(bool active)
{
  s_videoPresenter = active;
}

bool aml_video_presenter_active()
{
  return s_videoPresenter;
}

bool aml_video_started()
{
  CSysfsPath videostarted{"/sys/class/tsync/videostarted"};
  return (StringUtils::EqualsNoCase(videostarted.Get<std::string>().value_or("0x0"), "0x1"));
}

namespace
{
std::atomic_bool s_keepFrameArmed{false};
std::atomic_bool s_frameKept{false};
std::atomic<unsigned int> s_disableVideoGeneration{0};
} // namespace

void aml_keep_frame_arm(bool arm)
{
  s_keepFrameArmed = arm;
}

bool aml_keep_frame_take_arm()
{
  return s_keepFrameArmed.exchange(false);
}

void aml_set_frame_kept(bool kept)
{
  static std::chrono::steady_clock::time_point keptSince;
  if (s_frameKept.exchange(kept) == kept)
    return;
  if (kept)
    keptSince = std::chrono::steady_clock::now();
  else
    CLog::Log(LOGINFO, "aml_set_frame_kept: kept picture replaced by the new decoder after {} ms",
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - keptSince)
                  .count());
}

bool aml_frame_kept()
{
  return s_frameKept;
}

void aml_drop_kept_frame(const char* why)
{
  s_keepFrameArmed = false;
  if (!s_frameKept.exchange(false))
    return;
  // disable_video=1 switches VD1 off and frees the keeper's pinned buffers
  CSysfsPath("/sys/class/video/disable_video", 1);
  ++s_disableVideoGeneration;
  CLog::Log(LOGINFO, "aml_drop_kept_frame: kept picture blanked ({})", why);
}

unsigned int aml_disable_video_generation()
{
  return s_disableVideoGeneration;
}

int aml_hdmi_sink_locked()
{
  CSysfsPath sinkLock{"/sys/class/amhdmitx/amhdmitx0/sink_lock"};
  if (!sinkLock.Exists())
    return -1;
  const std::string state = sinkLock.Get<std::string>().value_or("");
  if (state.find("locked=1") != std::string::npos)
    return 1;
  if (state.find("locked=0") != std::string::npos)
    return 0;
  return -1; // na, busy, err
}

namespace
{
constexpr const char* HPD_STATE = "/sys/class/amhdmitx/amhdmitx0/hpd_state";
constexpr const char* HPD_CB_STATE = "/sys/module/aml_drm/parameters/hpd_cb_state";
constexpr const char* HPD_CB_SEQ = "/sys/module/aml_drm/parameters/hpd_cb_seq";
constexpr const char* HPD_RESTORE = "/sys/module/aml_drm/parameters/hpd_restore";

// a sysfs number; nullopt when the node is missing or does not hold one
std::optional<unsigned long> ReadSysfsNumber(const char* path)
{
  CSysfsPath node{path};
  if (!node.Exists())
    return std::nullopt;
  const std::string text = node.Get<std::string>().value_or("");
  if (text.empty())
    return std::nullopt;
  char* end = nullptr;
  errno = 0;
  const unsigned long value = std::strtoul(text.c_str(), &end, 10);
  if (errno != 0 || end == text.c_str() || *end != '\0')
    return std::nullopt;
  return value;
}
} // namespace

const char* aml_hpd_source_name(HpdSource source)
{
  switch (source)
  {
    case HpdSource::CB:
      return "cb";
    case HpdSource::HPD_STATE:
      return "hpd_state";
    default:
      return "drm";
  }
}

bool aml_hpd_cb_present()
{
  return CSysfsPath(HPD_CB_STATE).Exists() && CSysfsPath(HPD_CB_SEQ).Exists();
}

int aml_hdmitx_hpd_state()
{
  const auto state = ReadSysfsNumber(HPD_STATE);
  return state ? (*state ? 1 : 0) : -1;
}

bool aml_hpd_read(HpdRead& read, bool useCb)
{
  read = HpdRead{};
  if (useCb && aml_hpd_cb_present())
  {
    // the kernel writes the pair as a seqcount under its callback mutex (5.KH): odd while it
    // writes, +2 per callback, so a state between two equal even reads is one callback's
    read.source = HpdSource::CB;
    std::optional<unsigned long> before, state, after;
    for (read.tries = 1; read.tries <= 8; ++read.tries)
    {
      before = ReadSysfsNumber(HPD_CB_SEQ);
      state = ReadSysfsNumber(HPD_CB_STATE);
      after = ReadSysfsNumber(HPD_CB_SEQ);
      if (before && state && after && *before == *after && !(*before & 1))
      {
        read.state = *state ? 1 : 0;
        read.seq = static_cast<unsigned int>(*before);
        read.valid = true;
        return true;
      }
    }
    read.tries = 8;
    read.seq = static_cast<unsigned int>(after.value_or(0));
    CLog::Log(LOGERROR, "HPD read: hpd_cb_seq torn on all {} tries (last {} -> {})", read.tries,
              before ? std::to_string(*before) : "-", after ? std::to_string(*after) : "-");
    return false;
  }
  read.tries = 1;
  read.valid = true;
  const int state = aml_hdmitx_hpd_state();
  if (state >= 0)
  {
    read.source = HpdSource::HPD_STATE;
    read.state = state;
  }
  return true;
}

bool aml_hpd_restore_present()
{
  return CSysfsPath(HPD_RESTORE).Exists();
}

std::optional<bool> aml_hpd_restore()
{
  CSysfsPath node{HPD_RESTORE};
  if (!node.Exists())
    return std::nullopt;
  const std::string value = node.Get<std::string>().value_or("");
  if (StringUtils::EqualsNoCase(value, "Y") || value == "1")
    return true;
  if (StringUtils::EqualsNoCase(value, "N") || value == "0")
    return false;
  CLog::Log(LOGERROR, "hpdRestore unreadable (\"{}\")", value);
  return std::nullopt;
}

bool aml_set_hpd_restore(bool restore)
{
  CSysfsPath node{HPD_RESTORE};
  if (!node.Exists())
    return false;
  try
  {
    node.Set<std::string>(restore ? "Y" : "N");
  }
  catch (const std::exception&)
  {
    return false; // logged by CSysfsPath
  }
  return true;
}

int aml_amdv_wait(StreamHdrType hdrType)
{
  if (hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
  {
    CSysfsPath amdv_wait_delay{"/sys/module/aml_media/parameters/amdv_wait_delay"};
    if (amdv_wait_delay.Exists())
      return amdv_wait_delay.Get<int>().value_or(0);
  }

  return 0;
}

void aml_set_3d_video_mode(unsigned int mode, bool framepacking_support, int view_mode)
{
  int fd;
  if ((fd = open("/dev/amvideo", O_RDWR)) >= 0)
  {
    if (ioctl(fd, AMSTREAM_IOC_SET_3D_TYPE, mode) != 0)
      CLog::Log(LOGERROR, "AMLUtils::{} - unable to set 3D video mode {:#x}", __FUNCTION__, mode);
    close(fd);

    CSysfsPath("/sys/module/aml_media/parameters/g_framepacking_support", framepacking_support ? 1 : 0);
    CSysfsPath("/sys/module/amvdec_h264mvc/parameters/view_mode", view_mode);
  }
}

int aml_full_stereo_eye_height(const std::string& stereoMode, int width, int height)
{
  constexpr float MAX_SBS_EYE_ASPECT = 2.6f;
  constexpr float MIN_TAB_EYE_ASPECT = 1.3f;

  if (height <= 0)
    return 0;

  const float aspect = static_cast<float>(width) / height;
  if (stereoMode == "left_right" && aspect > MAX_SBS_EYE_ASPECT)
    return height;

  if (stereoMode == "top_bottom" && aspect < MIN_TAB_EYE_ASPECT)
    return height / 2;

  return 0;
}

// ---------------------------------------------------------------------------
// Player Information view (idea from CroqueMr's CB1 Player Information). See
// AMLUtils.h. Strictly read-only: every sysfs access below is a read, and the
// only caller of the reads is a job-manager job, rate-limited to one per second
// and only issued while the video debug overlay is on screen.
// ---------------------------------------------------------------------------
namespace
{
struct AMLPlayerInfoStream
{
  uint32_t token{0};
  bool open{false};
  bool started{false};
  std::string decoder;
  std::string codec;
  int width{0};
  int height{0};
  double fps{0.0};
  int bitDepth{0};
  StreamHdrType hdrType{StreamHdrType::HDR_TYPE_NONE};
  AVColorTransferCharacteristic trc{AVCOL_TRC_UNSPECIFIED};
  int dvProfile{0};
  int dvLevel{0};
  int dvCompat{0};
  bool dvBl{false};
  bool dvEl{false};
  bool dvRpu{false};
  std::string mastering;
  bool fel{false};
  bool hdr10plus{false};
  bool hdr10plusToDv{false};
  bool dualStream{false};
  int openedProfile{0};
  int cmv40{-1};
};

std::mutex s_piStreamLock;
AMLPlayerInfoStream s_piStream;
uint32_t s_piNextToken{0};
std::mutex s_piLinesLock;
AMLPlayerInfoLines s_piLines;
std::atomic<bool> s_piRefreshQueued{false};
std::atomic<int64_t> s_piLastRefreshMs{0};

const char* PiPrimariesName(const AVMasteringDisplayMetadata& m)
{
  // Classify by the green primary x (FFmpeg order R, G, B).
  const double gx = av_q2d(m.display_primaries[1][0]);
  if (gx > 0.16 && gx < 0.18)
    return "BT.2020";
  if (gx > 0.255 && gx < 0.275)
    return "P3";
  if (gx > 0.29 && gx < 0.31)
    return "BT.709";
  return "custom";
}

const char* PiVs10ModeName(unsigned int mode)
{
  switch (mode)
  {
    case DOLBY_VISION_OUTPUT_MODE_IPT:
      return "Dolby Vision (IPT)";
    case DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL:
      return "Dolby Vision (tunnel)";
    case DOLBY_VISION_OUTPUT_MODE_HDR10:
      return "HDR10";
    case DOLBY_VISION_OUTPUT_MODE_SDR10:
      return "SDR 10-bit";
    case DOLBY_VISION_OUTPUT_MODE_SDR8:
      return "SDR 8-bit";
    default:
      return "bypass";
  }
}

const char* PiCmv40Name(int mode)
{
  switch (mode)
  {
    case 0:
      return "off";
    case 1:
      return "append if no L2";
    case 2:
      return "append";
    case 3:
      return "Smart (per frame)";
    case 4:
      return "Auto (per title)";
    case 5:
      return "strip to CMv2.9";
    default:
      return "n/a";
  }
}

std::string PiSourceFormat(const AMLPlayerInfoStream& s)
{
  if (s.dvProfile > 0)
  {
    std::string f = StringUtils::Format("Dolby Vision P{}", s.dvProfile);
    if (s.dvProfile == 8 || s.dvCompat > 0)
      f += StringUtils::Format(".{}", s.dvCompat);
    if (s.dvLevel > 0)
      f += StringUtils::Format(" L{}", s.dvLevel);
    if (s.dvEl)
      f += s.started ? (s.fel ? " BL+EL FEL" : " BL+EL MEL") : " BL+EL";
    else if (s.dvBl)
      f += " BL+RPU";
    else
      f += " RPU";
    if (s.dualStream)
      f += " (dual stream)";
    if (s.openedProfile > 0 && s.openedProfile != s.dvProfile)
      f += StringUtils::Format(", decoded as P{}", s.openedProfile);
    if (s.hdr10plus)
      f += " + HDR10+";
    return f;
  }
  if (s.trc == AVCOL_TRC_SMPTE2084)
    return (s.hdr10plus || s.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS) ? "HDR10+" : "HDR10";
  if (s.trc == AVCOL_TRC_ARIB_STD_B67)
    return "HLG";
  return "SDR";
}

std::map<std::string, std::string> PiReadHdmitxConfig()
{
  // "VIC: 93 3840x2160p24hz\nColour depth: 12-bit\nColourspace: YUV422\n..."
  std::map<std::string, std::string> out;
  CSysfsPath config{"/sys/class/amhdmitx/amhdmitx0/config"};
  if (!config.Exists())
    return out;
  for (const std::string& line : StringUtils::Split(config.Get<std::string>().value_or(""), "\n"))
  {
    const size_t colon = line.find(':');
    if (colon == std::string::npos)
      continue;
    std::string key = line.substr(0, colon);
    std::string value = line.substr(colon + 1);
    StringUtils::Trim(key);
    StringUtils::Trim(value);
    out[key] = value;
  }
  return out;
}

void PiBuildLines()
{
  AMLPlayerInfoStream s;
  {
    std::lock_guard<std::mutex> lock(s_piStreamLock);
    s = s_piStream;
  }

  AMLPlayerInfoLines l;
  const auto settingsComponent = CServiceBroker::GetSettingsComponent();
  const auto settings = settingsComponent ? settingsComponent->GetSettings() : nullptr;

  if (!s.open)
  {
    l.source = "Source: no Amlogic video stream open";
  }
  else
  {
    l.source = StringUtils::Format("Source: {} ({}) {}x{} {:.3f} fps {}-bit", s.codec, s.decoder,
                                   s.width, s.height, s.fps, s.bitDepth);
    l.hdr = "HDR: " + PiSourceFormat(s);
    l.mastering = s.mastering.empty() ? "Mastering: none signalled" : "Mastering: " + s.mastering;

    // Processing route, from the output mode CAMLCodec::OpenDecoder resolved.
    const unsigned int outMode = aml_dv_get_output_mode();
    const bool dvOut = outMode == DOLBY_VISION_OUTPUT_MODE_IPT ||
                       outMode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;
    const std::string src = PiSourceFormat(s);
    std::string route;
    if (s.hdr10plusToDv)
      route = "HDR10+ -> Dolby Vision 8.1 (RPU built from HDR10+)";
    else if (s.dvProfile > 0)
    {
      if (dvOut)
        route = "Dolby Vision via DV core";
      else if (outMode == DOLBY_VISION_OUTPUT_MODE_BYPASS)
        route = "DV core off, base layer only";
      else
        route = StringUtils::Format("VS10 Dolby Vision -> {}", PiVs10ModeName(outMode));
    }
    else if (outMode == DOLBY_VISION_OUTPUT_MODE_BYPASS)
      route = "native, VS10 off";
    else
      route = StringUtils::Format("VS10 {} -> {}", src, PiVs10ModeName(outMode));
    if ((dvOut || s.hdr10plusToDv) && settings)
      route += settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) == AML_DV_PLAYER_LED
                   ? " | player-led (LLDV) requested"
                   : " | TV-led requested";
    if (aml_dv_disc_session())
      route += " | disc DV session";
    l.processing = "Processing: " + route;

    // DV metadata processing: only meaningful with a real RPU in the stream.
    std::vector<std::string> meta;
    const bool rpu = s.hdr10plusToDv || s.dvProfile == 5 || s.dvProfile == 7 || s.dvProfile == 8;
    if (rpu)
    {
      meta.push_back(StringUtils::Format("CMv4.0 {}", PiCmv40Name(s.cmv40)));
      if (settings)
      {
        const int l5 = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_L5_MODE);
        if (l5 == 1)
          meta.emplace_back("L5 zeroed");
        else if (l5 == 2)
        {
          uint16_t t = 0, b = 0, lf = 0, r = 0;
          const bool ok = aml_dv_detect_active_area_get(t, b, lf, r);
          switch (aml_dv_detect_active_area_state())
          {
            case DV_DETECT_OK:
              meta.push_back(StringUtils::Format("L5 auto T{} B{} L{} R{}", t, b, lf, r));
              break;
            case DV_DETECT_RUNNING:
              meta.emplace_back("L5 auto (detecting)");
              break;
            case DV_DETECT_SKIP_NON16X9:
            case DV_DETECT_SKIP_IMAX:
            case DV_DETECT_SKIPPED:
              meta.emplace_back("L5 auto (skipped, source L5 kept)");
              break;
            default:
              meta.emplace_back(ok ? "L5 auto" : "L5 auto (no result)");
              break;
          }
        }
        else
          meta.emplace_back("L5 from source");
      }
    }
    // The VSVDB the DV core is working from right now (dv_cap holds the injected
    // block while an override is live, the panel's otherwise).
    int vb[16];
    const size_t vn = aml_read_display_vsvdb(vb, 16);
    if (vn >= 8)
    {
      const int ver = (vb[5] >> 5) & 0x07;
      std::string v = ver == 2 ? StringUtils::Format("VSVDB v2 {} nits",
                                                     vsvdb_v2_max_lum_lut[(vb[7] >> 3) & 0x1F])
                               : StringUtils::Format("VSVDB v{}", ver);
      if (settings &&
          settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAXLUM_OVERRIDE))
        v += " (override on)";
      meta.push_back(v);
    }
    l.dvMeta = meta.empty() ? "DV metadata: none (no Dolby Vision RPU)"
                            : "DV metadata: " + StringUtils::Join(meta, " | ");
  }

  // Output: what hdmitx reports on the link.
  auto cfg = PiReadHdmitxConfig();
  if (cfg.empty())
    l.output = "HDMI: not available";
  else
  {
    std::string vic = cfg["VIC"];
    const size_t sp = vic.find(' ');
    if (sp != std::string::npos)
      vic = vic.substr(sp + 1);
    l.output = StringUtils::Format("HDMI {} | {} {} | EOTF {} | {}", vic, cfg["Colourspace"],
                                   cfg["Colour depth"], cfg["EOTF"], cfg["Colourimetry"]);
  }

  std::string wire;
  const std::string eotf = cfg["EOTF"];
  if (eotf == "DV-Std")
    wire = "Dolby Vision, TV-led (standard VSIF, RGB tunnel)";
  else if (eotf == "DV-LL")
    wire = "Dolby Vision low-latency, player-led";
  else if (eotf == "HDR10+")
    wire = "HDR10+";
  else if (eotf == "HDR10")
    wire = "HDR10 (PQ)";
  else if (eotf == "HLG")
    wire = "HLG";
  else if (eotf == "SDR")
    wire = "SDR";
  else
    wire = eotf.empty() ? "unknown" : eotf;
  std::string core = "off";
  if (aml_dv_core_enabled())
  {
    core = StringUtils::Format("on, mode {}", PiVs10ModeName(aml_dv_dolby_vision_mode()));
    CSysfsPath ll{"/sys/module/aml_media/parameters/dolby_vision_ll_policy"};
    if (ll.Exists())
      core += StringUtils::Format(", ll_policy {}", ll.Get<int>().value_or(-1));
  }
  l.outputDv = StringUtils::Format("Signal: {} | DV core {}", wire, core);

  std::lock_guard<std::mutex> lock(s_piLinesLock);
  s_piLines = std::move(l);
}
} // namespace

uint32_t aml_player_info_open(const CDVDStreamInfo& hints, const char* decoderName, int cmv40)
{
  AMLPlayerInfoStream s;
  s.open = true;
  s.cmv40 = cmv40;
  s.decoder = decoderName ? decoderName : "";
  s.codec = avcodec_get_name(hints.codec);
  s.width = hints.width;
  s.height = hints.height;
  s.fps = (hints.fpsrate > 0 && hints.fpsscale > 0)
              ? static_cast<double>(hints.fpsrate) / hints.fpsscale
              : 0.0;
  s.bitDepth = hints.bitdepth;
  s.hdrType = hints.hdrType;
  s.trc = hints.colorTransferCharacteristic;
  s.dvProfile = hints.dovi.dv_profile;
  s.dvLevel = hints.dovi.dv_level;
  s.dvCompat = hints.dovi.dv_bl_signal_compatibility_id;
  s.dvBl = hints.dovi.bl_present_flag;
  s.dvEl = hints.dovi.el_present_flag;
  s.dvRpu = hints.dovi.rpu_present_flag;
  std::vector<std::string> m;
  if (hints.masteringMetadata)
  {
    const AVMasteringDisplayMetadata& md = *hints.masteringMetadata;
    if (md.has_luminance)
      m.push_back(StringUtils::Format("{:.0f}/{:.4f} nits", av_q2d(md.max_luminance),
                                      av_q2d(md.min_luminance)));
    if (md.has_primaries)
      m.emplace_back(PiPrimariesName(md));
  }
  if (hints.contentLightMetadata)
    m.push_back(StringUtils::Format("MaxCLL {} MaxFALL {}", hints.contentLightMetadata->MaxCLL,
                                    hints.contentLightMetadata->MaxFALL));
  s.mastering = StringUtils::Join(m, " | ");

  std::lock_guard<std::mutex> lock(s_piStreamLock);
  s.token = ++s_piNextToken;
  if (s.token == 0)
    s.token = ++s_piNextToken;
  s_piStream = std::move(s);
  return s_piStream.token;
}

void aml_player_info_started(uint32_t token, bool fel, bool hdr10plus, bool hdr10plusToDv,
                             bool dualStream, int openedProfile)
{
  std::lock_guard<std::mutex> lock(s_piStreamLock);
  if (token == 0 || token != s_piStream.token)
    return;
  s_piStream.started = true;
  s_piStream.fel = fel;
  s_piStream.hdr10plus = hdr10plus;
  s_piStream.hdr10plusToDv = hdr10plusToDv;
  s_piStream.dualStream = dualStream;
  s_piStream.openedProfile = openedProfile;
}

void aml_player_info_set_fel(uint32_t token, bool fel)
{
  std::lock_guard<std::mutex> lock(s_piStreamLock);
  if (token == 0 || token != s_piStream.token)
    return;
  s_piStream.fel = fel;
}

void aml_player_info_set_cmv40(uint32_t token, int effectiveMode)
{
  std::lock_guard<std::mutex> lock(s_piStreamLock);
  if (token == 0 || token != s_piStream.token)
    return;
  s_piStream.cmv40 = effectiveMode;
}

void aml_player_info_close(uint32_t token)
{
  std::lock_guard<std::mutex> lock(s_piStreamLock);
  if (token == 0 || token != s_piStream.token)
    return;
  s_piStream = AMLPlayerInfoStream{};
}

AMLPlayerInfoLines aml_player_info_get()
{
  // Render thread: copy the cached lines; refresh them off-thread at most 1/s.
  const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
  if (nowMs - s_piLastRefreshMs.load() >= 1000 && !s_piRefreshQueued.exchange(true))
  {
    s_piLastRefreshMs = nowMs;
    if (auto jobs = CServiceBroker::GetJobManager())
      jobs->Submit(
          []
          {
            // a failed sysfs read can throw (optional::value()); the flag
            // must still clear or the overlay stays stale until restart
            try
            {
              PiBuildLines();
            }
            catch (const std::exception& e)
            {
              CLog::Log(LOGDEBUG, "Player information refresh failed: {}", e.what());
            }
            s_piRefreshQueued = false;
          });
    else
      s_piRefreshQueued = false;
  }

  std::lock_guard<std::mutex> lock(s_piLinesLock);
  if (s_piLines.source.empty())
  {
    AMLPlayerInfoLines pending;
    pending.source = "Player information: reading...";
    return pending;
  }
  return s_piLines;
}
