/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "RenderManager.h"

#include <dlfcn.h>
#include <unistd.h>

/* to use the same as player */
#include "../VideoPlayer/DVDClock.h"
#include "HdrGraphics.h"
#include "RenderFactory.h"
#include "RenderFlags.h"
#include "ServiceBroker.h"
#include "application/Application.h"
#include "cores/DataCacheCore.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/StereoscopicsManager.h"
#include "guilib/WindowIDs.h"
#include "messaging/ApplicationMessenger.h"
#include "rendering/capture/CaptureBlit.h"
#include "rendering/capture/CaptureMetadata.h"
#include "rendering/capture/CaptureService.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/SingleLock.h"
#if defined(HAS_LIBAMCODEC)
#include "HwDecRender/PresentationCoordinator.h"
#include "HwDecRender/RendererAML.h"
#include "cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecAmlogic.h"
#include "filesystem/File.h"
#include "filesystem/SpecialProtocol.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingSection.h"
#include "settings/lib/SettingsManager.h"
#include "utils/AMLUtils.h"
#include "windowing/amlogic/DisplayState.h"
#include "windowing/amlogic/GraphicsRegime.h"
#include "windowing/amlogic/GraphicsTick.h"
#include "windowing/amlogic/GuiSnapshot.h"
#include "windowing/amlogic/LockWait.h"
#include "windowing/amlogic/OutputWorker.h"
#include "windowing/amlogic/SettingsMirror.h"
#include "windowing/amlogic/ThreadRole.h"
#include "windowing/amlogic/WinSystemAmlogic.h"
#else
#define MAINCOUPLING(what) static_cast<void>(0)
#define MAINCOUPLING_ACCESSOR(what) static_cast<void>(0)
// non-AML builds: the AML display hooks used below compile to no-ops so this
// cross-platform file stays buildable/upstreamable (review finding F11)
static inline void aml_dv_set_subtitles_visible(bool) {}
static inline bool aml_video_started() { return true; }
static inline bool aml_disc_mode_hold() { return false; }
static inline bool aml_disc_mode_anchored() { return true; }
static inline void aml_set_disc_mode_anchored(bool) {}
static inline unsigned int aml_presenter_epoch() { return 0; }
static inline void aml_set_video_presenter_active(bool) {}
static inline bool aml_presentation_validated() { return false; }
static inline bool aml_codec_speed_fix() { return false; }
static inline void aml_set_frac_reclock_request(bool) {}
#endif
#include "utils/StreamDetails.h"
#include "utils/StringUtils.h"
#include "utils/PresentationTimeline.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <typeinfo>
#include <mutex>
#include <utility>
#include <vector>

#include <time.h>

using namespace std::chrono_literals;

namespace
{
int64_t SteadyNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

#if defined(HAS_LIBAMCODEC)
// 5.B2-2's switch, one value for both of its sites
bool HeldStartPendingWindow()
{
  static const bool on = OUTPUT::OutputDriveOn() && !OUTPUT::OutputDriveSkip("B2-2");
  return on;
}

// test: special://profile/displaystate_mainstall holds "<after-set|framemove|straddle> <ms>"; main
// sleeps there, after an RM-decided mode set, at the top of every FrameMove, or in UpdateResolution
// before its consume lock (5.E2-8b: a pass held across OPEN)
const std::pair<std::string, int>& MainStallConfig()
{
  static const auto stall = []
  {
    std::pair<std::string, int> result{"", 0};
    XFILE::CFile file;
    std::vector<uint8_t> buf;
    if (aml_test_hook("displaystate_mainstall") &&
        file.LoadFile("special://profile/displaystate_mainstall", buf) > 0)
    {
      std::string line(buf.begin(), buf.end());
      line = line.substr(0, line.find('\n'));
      const auto space = line.rfind(' ');
      if (space != std::string::npos)
      {
        result = {line.substr(0, space), std::atoi(line.c_str() + space + 1)};
        CLog::Log(LOGWARNING, "TIMING: test stall of {} ms on main at \"{}\"", result.second,
                  result.first);
      }
    }
    return result;
  }();
  return stall;
}

// the hook names where (without its sleep)
bool TestMainStallAt(const char* where)
{
  const auto& stall = MainStallConfig();
  return stall.second > 0 && stall.first == where;
}

// true when it slept
bool TestMainStall(const char* where)
{
  if (!TestMainStallAt(where))
    return false;
  std::this_thread::sleep_for(std::chrono::milliseconds(MainStallConfig().second));
  return true;
}

// after a write of an input of PublishDisplayTiming (5.V1-4)
void TimingInputsWritten()
{
  aml_timing_inputs_bump();
}

// test: special://profile/vconfigure_mainstall holds "<form> <event> <ms>"; main stalls once per
// arming of the event: form sleep (no lock), overlay (the next overlay pass, inside its lock),
// statelock (holding m_statelock), and the three locks main holds for long by design that no
// video-side thread may need (5H-G2, draft 42 §13): gfxlock (the graphic context), settinglock
// (every setting's exclusive lock, as a SetValue holds one across its callbacks) and resource
// (W's player-call guard, m_resourceSection). 5.V3's geometry (V3-4) is armed by each special://temp/
// geometrystall_now (main deletes it), so W's and V's changes land while main sleeps; settings
// (V3-7) sleeps on P's outbound thread before the per-file settings load
struct SVStall
{
  std::string form;
  std::string event;
  int ms = 0;
};

const SVStall& VStall()
{
  static const SVStall stall = []
  {
    static constexpr const char* forms[] = {"sleep",   "overlay",     "statelock",
                                            "gfxlock", "settinglock", "resource"};
    static constexpr const char* events[] = {"start", "firstpic", "flush",        "outputchanged",
                                             "stop",  "nextfile", "afterpublish", "after-set",
                                             "playing", "geometry", "settings", "parkflip"};
    SVStall result;
    const auto line = OUTPUT::ReadTestSwitch("vconfigure_mainstall");
    if (!line)
      return result;
    const std::vector<std::string> fields = StringUtils::Split(*line, ' ');
    if (fields.size() == 3 &&
        std::find_if(std::begin(forms), std::end(forms),
                     [&](const char* f) { return fields[0] == f; }) != std::end(forms) &&
        std::find_if(std::begin(events), std::end(events),
                     [&](const char* e) { return fields[1] == e; }) != std::end(events))
      result = {fields[0], fields[1], std::atoi(fields[2].c_str())};
    // 5H-G2: parkflip arms the park side in AMLUtils; main runs the form when the park took a
    // UI commit (FrameMove)
    if (result.ms > 0 && result.event == "parkflip")
      aml_presenter_set_test_parkflip(result.ms);
    if (result.ms > 0 && result.event == "settings")
      CLog::Log(LOGWARNING,
                "GEOMETRYTICK test stall {} of {} ms on the outbound thread before the settings load "
                "(V3-7)",
                result.form, result.ms);
    else if (result.ms > 0)
      CLog::Log(LOGWARNING, "VCONFIGURE test stall {} of {} ms on main at \"{}\"", result.form,
                result.ms, result.event);
    else
      CLog::Log(LOGWARNING, "VCONFIGURE test stall \"{}\" not known, ignored", *line);
    return result;
  }();
  return stall;
}

bool VStallAt(const char* event)
{
  const SVStall& stall = VStall();
  return stall.ms > 0 && stall.event == event;
}

// test: special://profile/vconfigure_forceswap: V's next picture after main entered the
// afterpublish stall reconfigures as if its params changed
bool TestForceSwap()
{
  static const bool on = []
  {
    const bool result = aml_test_hook("vconfigure_forceswap");
    if (result)
      CLog::Log(LOGWARNING, "VCONFIGURE test: a forced reconfigure in the afterpublish stall");
    return result;
  }();
  return on;
}

// RMHOLD (5.V2): main's hold of m_statelock or m_presentlock, timed from the take to the release;
// only a thread's outermost hold is timed. A long hold is an ERROR only under vconfigure at a site
// whose work has moved off main (moved false: a long site its sub-step has yet to move)
thread_local int t_holdDepth = 0;
thread_local bool t_holdInjected = false;

class CMainHold
{
public:
  explicit CMainHold(const char* site, bool moved = true) : m_site(site), m_moved(moved)
  {
    if (OUTPUT::ThreadRole() != OUTPUT::ROLE_MAIN)
      return;
    m_counted = true;
    if (t_holdDepth++ == 0)
      m_startNs = SteadyNs();
  }
  ~CMainHold() { End(); }
  CMainHold(const CMainHold&) = delete;
  CMainHold& operator=(const CMainHold&) = delete;

  //! at the release, where it comes before the end of the scope
  void End()
  {
    if (!m_counted)
      return;
    m_counted = false;
    if (--t_holdDepth > 0)
      return;
    const double ms = static_cast<double>(SteadyNs() - m_startNs) / 1e6;
    const bool injected = std::exchange(t_holdInjected, false);
    if (ms <= 5.0)
      return;
    const char* tag = "";
    if (injected)
      tag = " (test stall)";
    else if (!aml_vconfigure_on())
      tag = " (off path)";
    else if (!m_moved)
      tag = " (not moved)";
    CLog::Log(*tag ? LOGDEBUG : LOGERROR, "RMHOLD {} held {:.1f} ms on main{}", m_site, ms, tag);
  }

private:
  const char* m_site;
  bool m_moved;
  bool m_counted = false;
  int64_t m_startNs = 0;
};

const char* RendererKind(const CBaseRenderer* renderer)
{
  if (!renderer)
    return "none";
  // the mangled name: skip the length prefix
  const char* name = typeid(*renderer).name();
  while (*name >= '0' && *name <= '9')
    ++name;
  return name;
}
#else
bool TestMainStall(const char*)
{
  return false;
}

bool TestMainStallAt(const char*)
{
  return false;
}

void TimingInputsWritten()
{
}

bool VStallAt(const char*)
{
  return false;
}

bool TestForceSwap()
{
  return false;
}

class CMainHold
{
public:
  explicit CMainHold(const char*, bool = true) {}
  void End() {}
};
#endif

// 5.V2-2: UnInit and Flush on main run their GL outside the RM locks
bool V22On()
{
#if defined(HAS_LIBAMCODEC)
  return aml_vconfigure_on() && !aml_vconfigure_skip("V2-2");
#else
  return false;
#endif
}

// 5.V2-4: V configures an Amlogic picture's renderer (with B2-3's committed timing); 5.V2-4b:
// the video side composes its timing. One unit: either skip turns both off
bool V24On()
{
#if defined(HAS_LIBAMCODEC)
  if (!aml_vconfigure_on())
    return false;
  static const bool on = DISPLAYSTATE::CommitTimingOn() && !aml_vconfigure_skip("V2-4") &&
                         !aml_vconfigure_skip("V2-4b");
  return on;
#else
  return false;
#endif
}

// 5.V2-7 (MC-41): the overlays travel with the frame
// 5.V2-8 (MC-32): P's flush at a file change posts only the overlay flush to main
bool V28On()
{
#if defined(HAS_LIBAMCODEC)
  return aml_vconfigure_on() && !aml_vconfigure_skip("V2-8");
#else
  return false;
#endif
}

bool V27On()
{
#if defined(HAS_LIBAMCODEC)
  return aml_vconfigure_on() && !aml_vconfigure_skip("V2-7");
#else
  return false;
#endif
}

// 5.V3-4 (MC-27, MC-45): C writes VD1, V owns the decoder side (§2: on the legacy branch GC
// applies the row before the set)
bool V34On()
{
#if defined(HAS_LIBAMCODEC)
  return aml_geometrytick_on() && !aml_geometrytick_skip("V3-4") && V24On() && V27On() &&
         OUTPUT::ModeSetsOnW();
#else
  return false;
#endif
}

// 5.V3-6 (MC-26): V's buffer waits read no GUI power state; per process (the latch), not per
// session: a file's first buffer request comes before its configure turns the session on
bool V36On()
{
#if defined(HAS_LIBAMCODEC)
  return aml_geometrytick_on() && !aml_geometrytick_skip("V3-6");
#else
  return false;
#endif
}

// 5.V3-7: live per-file settings (Q2, Q3): a landing and a same-parameter next file record the
// file's view mode; C holds a newer file's request until that file's first frame
bool V37On()
{
#if defined(HAS_LIBAMCODEC)
  return V34On() && !aml_geometrytick_skip("V3-7");
#else
  return false;
#endif
}

#if defined(HAS_LIBAMCODEC)
// 5.V2-3: B2-8's re-encode runs the GUI encoding outside the RM locks
bool V23On()
{
  return aml_vconfigure_on() && !aml_vconfigure_skip("V2-3");
}

//! 5.V2-3: one line per main pass of the GUI encoding (time: the main pass line's, for configure)
void LogGuiEncoding(const char* trigger,
                    uint64_t epoch,
                    const char* encoding,
                    unsigned int playerGen,
                    unsigned int fileGen,
                    int64_t startNs,
                    const char* locks)
{
  CLog::Log(LOGINFO,
            "VCONFIGURE ApplyGuiEncoding on main trigger {} epoch {} player={} file={} "
            "encoding {}{} ({})",
            trigger, epoch, playerGen, fileGen, encoding,
            startNs ? StringUtils::Format(" in {:.1f} ms",
                                          static_cast<double>(SteadyNs() - startNs) / 1e6)
                    : "",
            locks);
}
#endif

// Disc-session mode hold: keep the incumbent display RESOLUTION (no HDMI
// re-clock for a menu's resolution - strict sinks re-train on every re-clock),
// but adopt the CONTENT'S refresh rate. Holding the GUI's 60Hz over a disc's
// 23.976 menu-domain bumpers plays 24p at 60Hz = judder; choosing the content
// refresh at the incumbent resolution (e.g. 1080p24hz) gives native cadence
// with only the session's single, small refresh switch - no per-segment and no
// per-resolution re-clock. Falls back to the incumbent mode UNCHANGED when the
// content fps is unknown, or when no same-resolution mode matches the content
// rate (refresh whitelist) - so the hold can never itself cause a resolution
// re-clock, the strict-sink protection it exists for.
RESOLUTION ChooseHeldResolution(
    float fps, RESOLUTION incumbent, bool is3D, int width, int height, float multiplesLimit)
{
  if (fps <= 0.0f)
    return incumbent;

  // ANCHOR THE SESSION ON THE DISC, NOT ON THE GUI.
  //
  // At the first video segment the "incumbent" is still the GUI's own mode, which
  // carries no information about the disc. Holding against it pins every
  // menu-domain segment to a resolution the disc may not use at all, and defers the
  // disc's real resolution switch to the first segment the hold is off for - the
  // feature - where it re-clocks HDMI on top of playback that has already started.
  // Measured on Superman UHD: all four segments are 3840x2160, yet the session was
  // held at 1920x1080 for 31.8s and then took a 1080p24 -> 2160p24 modeset 1.5s
  // into the movie, stalling video for 1.4s (the decoder stops being handed buffers
  // across a modeset) while audio ran on - the user sees a late picture over
  // running sound. And because the held mode still adopts the content REFRESH, the
  // hold had already spent a 1080p60 -> 1080p24 re-clock at the menu: it ADDED a
  // re-lock rather than saving one, which is the opposite of its purpose.
  //
  // So let the first segment choose from its own content and anchor there; every
  // later held segment holds against that. On a disc whose segments share a
  // resolution - the normal case - the session then costs exactly one re-clock,
  // taken on the first bumper where nothing is playing yet, and the feature's mode
  // string is unchanged so it takes no modeset at all.
  //
  // Deliberately NOT re-evaluated per segment: that would restore the per-segment
  // resolution thrash the hold exists to prevent. Anchor once, then hold.
  if (!aml_disc_mode_anchored())
  {
    if (width <= 0 || height <= 0)
      return incumbent; // dimensions not known yet - do not anchor on a guess
    aml_set_disc_mode_anchored(true);
    const RESOLUTION anchored =
        CResolutionUtils::ChooseBestResolution(fps, width, height, is3D, multiplesLimit);
    CLog::Log(LOGINFO, "ChooseHeldResolution - disc session mode hold: anchoring the session on "
                       "the first segment's own resolution ({}x{})", width, height);
    return anchored;
  }

  CLog::Log(LOGDEBUG, "ChooseHeldResolution - disc session mode hold: incumbent resolution at "
                      "content refresh");
  auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  const RESOLUTION_INFO cur = gfx.GetResInfo(incumbent);
  const RESOLUTION best =
      CResolutionUtils::ChooseBestResolution(fps, cur.iScreenWidth, cur.iScreenHeight, is3D,
                                             multiplesLimit);
  const RESOLUTION_INFO bestInfo = gfx.GetResInfo(best);
  if (bestInfo.iScreenWidth == cur.iScreenWidth && bestInfo.iScreenHeight == cur.iScreenHeight)
    return best;
  return incumbent;
}
} // namespace

void CRenderManager::CClockSync::Reset()
{
  m_error = 0;
  m_ref = 0;
  m_refValid = false;
  m_adjustSeeded = false;
  m_disabledFrames = 0;
  m_idleMoves = 0;
  m_seedSum = 0;
  m_seedCount = 0;
  m_seedPrevValid = false;
  m_errCount = 0;
  m_syncOffset = 0;
  m_fold = 0;
  m_enabled = false;
}

CRenderManager::CRenderManager(CDVDClock &clock, IRenderMsg *player) :
  m_dvdClock(clock),
  m_playerPort(player)
{
  m_render_timeout = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderTimeout;
#if defined(HAS_LIBAMCODEC)
  m_commitTiming = DISPLAYSTATE::CommitTimingOn();
#endif
  // the test hooks' files are read here, never under an RM lock
  VStallAt("");
  TestForceSwap();
}

CRenderManager::~CRenderManager()
{
  StopCoordinator();
  // presentation #4: C is out of this manager before it goes
  FinishCDetach(false);
  LogLead(m_fileGen);
  // UnInit normally ended the session already; this covers a manager torn down
  // without it, as the renderer's own destructor used to.
  if (m_pRenderer)
    m_pRenderer->EndRenderSession();
  m_pRenderer.reset();
}

void CRenderManager::GetVideoRect(CRect& source, CRect& dest, CRect& view) const
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
  {
#if defined(HAS_LIBAMCODEC)
    unsigned int rgen = 0;
    if (const auto* aml = dynamic_cast<const CRendererAML*>(m_pRenderer.get());
        aml && GeometryTickSession() && aml->VideoGeometryFromC(source, dest, view, rgen))
      return;
#endif
    m_pRenderer->GetVideoRect(source, dest, view);
  }
}

void CRenderManager::RendererVideoRect(const CBaseRenderer& renderer,
                                       CRect& source,
                                       CRect& dest,
                                       CRect& view) const
{
#if defined(HAS_LIBAMCODEC)
  unsigned int rgen = 0;
  if (const auto* aml = dynamic_cast<const CRendererAML*>(&renderer);
      aml && m_videoRectOnC && aml->VideoGeometryFromC(source, dest, view, rgen))
    return;
#endif
  renderer.GetVideoRect(source, dest, view);
}

float CRenderManager::GetAspectRatio() const
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->GetAspectRatio();
  else
    return 1.0f;
}

unsigned int CRenderManager::GetOrientation() const
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->GetOrientation();
  else
    return 0;
}

void CRenderManager::NoteFileOrigin(unsigned int fileGen, bool nextFile, bool fullscreen)
{
  m_diagNextFile = nextFile;
  CLog::Log(LOGINFO, "GEOMDIAG file origin player={} file={} ({}) fullscreen option {}",
            m_playerGen, fileGen, nextFile ? "next" : "first", fullscreen ? 1 : 0);
}

void CRenderManager::SettingsLanded(unsigned int fileGen)
{
  if (!V37On())
    return;
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  // not yet configured for this file: its configure reads the landed values (r1 B2: no
  // session test, the decoder side goes on V after the configure)
  if (fileGen != m_fileGen || m_viewModeFileGen != fileGen)
    return;
  const CVideoSettings settings = m_playerPort->GetVideoSettings();
  RecordViewMode(settings.m_ViewMode, settings, "settings landed");
}

void CRenderManager::SettingsLoadTestStall()
{
#if defined(HAS_LIBAMCODEC)
  if (!VStallAt("settings"))
    return;
  const SVStall& stall = VStall();
  if (stall.form != "sleep")
    return;
  CLog::Log(LOGWARNING,
            "GEOMETRYTICK test stall sleep {} ms on the outbound thread at \"settings\" player={} "
            "file={}",
            stall.ms, m_playerGen, m_fileGen.load());
  std::this_thread::sleep_for(std::chrono::milliseconds(stall.ms));
#endif
}

void CRenderManager::NoteSettingsLanded(unsigned int fileGen)
{
  const int64_t now = SteadyNs();
  const char* population = m_diagNextFile ? "next" : "first";
  if (fileGen != m_fileGen.load())
  {
    CLog::Log(LOGINFO, "GEOMDIAG settings landed player={} file={} after the file changed",
              m_playerGen, fileGen);
    return;
  }
  m_diagLandedNs = now;
  m_diagLandedFile = fileGen;
  if (m_diagReleaseFile.load() == fileGen)
    CLog::Log(LOGINFO,
              "GEOMDIAG settings landed player={} file={} ({}): landing - first release {:+.3f} "
              "ms",
              m_playerGen, fileGen, population,
              static_cast<double>(now - m_diagReleaseNs.load()) / 1e6);
  else
    CLog::Log(LOGINFO,
              "GEOMDIAG settings landed player={} file={} ({}): before the first release",
              m_playerGen, fileGen, population);
}

void CRenderManager::LogLead(unsigned int fileGen)
{
  uint32_t counts[LEAD_BINS];
  uint64_t n = 0;
  for (int i = 0; i < LEAD_BINS; i++)
    n += counts[i] = m_diagLead[i].exchange(0, std::memory_order_relaxed);
  if (!n)
    return;
  int median = 0;
  for (uint64_t below = 0; median < LEAD_BINS - 1; median++)
  {
    below += counts[median];
    if (2 * below >= n)
      break;
  }
  std::string bins;
  for (int i = 0; i < LEAD_BINS; i++)
    if (counts[i])
      bins += StringUtils::Format(" {}{}:{}", i, i == LEAD_BINS - 1 ? "+" : "", counts[i]);
  CLog::Log(LOGINFO,
            "GEOMDIAG RM lead player={} file={} QBUFs {}: median {} frames queued, by count{}",
            m_playerGen, fileGen, n, median, bins);
}

void CRenderManager::SetVideoSettings(const CVideoSettings& settings)
{
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    if (m_pRenderer)
    {
      m_pRenderer->SetVideoSettings(settings);
    }
  }
  // 5.H: after m_statelock (this runs on the player's callback thread too, and C waits on
  // m_statelock): it reads only atomics; V takes the settings from the process info
  DecoderSettingsChanged();
}

void CRenderManager::RecordViewMode(int viewMode,
                                    const CVideoSettings& settings,
                                    const char* site)
{
  if (!V34On())
    return;
  m_viewModeRequest.gen++;
  m_viewModeRequest.fileGen = m_fileGen;
  if (V37On())
    CLog::Log(LOGINFO, "VIEWMODE record {} file {} gen {} mode {} zoom {:.3f}", site,
              m_viewModeRequest.fileGen, m_viewModeRequest.gen, viewMode,
              settings.m_CustomZoomAmount);
  m_viewModeRequest.viewMode = viewMode;
  m_viewModeRequest.customZoomAmount = settings.m_CustomZoomAmount;
  m_viewModeRequest.customPixelRatio = settings.m_CustomPixelRatio;
  m_viewModeRequest.customVerticalShift = settings.m_CustomVerticalShift;
  m_viewModeRequest.customNonLinStretch = settings.m_CustomNonLinStretch;
}

void CRenderManager::FillGeometryIn(SGeometryIn& in)
{
#if defined(HAS_LIBAMCODEC)
  const auto* aml = dynamic_cast<const CRendererAML*>(m_pRenderer.get());
  if (!aml)
    return;
  if (m_cRenderer != m_pRenderer)
  {
    if (m_cRenderer)
      m_cReleased.push_back(std::move(m_cRenderer));
    m_cRenderer = m_pRenderer;
  }
  in.renderer = m_pRenderer;
  in.rgen = m_rgen;
  in.request = m_fullScreenRequest.load(std::memory_order_acquire);
  in.viewMode = m_viewModeRequest;
  in.v37 = V37On();
  in.fileGen = m_fileGen;
  aml->GetConfigureFacts(in);
#endif
}

void CRMTrackedSection::Note(const void* site)
{
  m_sinceNs.store(SteadyNs(), std::memory_order_relaxed);
  m_site.store(site, std::memory_order_relaxed);
#if defined(HAS_LIBAMCODEC)
  m_role.store(OUTPUT::ThreadRole(), std::memory_order_relaxed);
  // the accessor just before this take names it, when it names this lock
  const OUTPUT::SCouplingSite* named = OUTPUT::t_couplingSite;
  OUTPUT::t_couplingSite = nullptr;
  m_named.store(named && std::strcmp(named->what, m_what) == 0 ? named : nullptr,
                std::memory_order_relaxed);
#endif
  m_tid.store(static_cast<int>(gettid()), std::memory_order_relaxed);
}

void CRMTrackedSection::ResumeOwner(const SRMLockOwner& owner)
{
  if (!owner.tid)
    return;
  m_sinceNs.store(SteadyNs(), std::memory_order_relaxed);
  m_site.store(owner.site, std::memory_order_relaxed);
  m_named.store(owner.named, std::memory_order_relaxed);
  m_role.store(owner.role, std::memory_order_relaxed);
  m_tid.store(owner.tid, std::memory_order_relaxed);
}

std::string CRenderManager::LockOwnerText(const SRMLockOwner& owner, int64_t atNs)
{
  if (!owner.tid)
    return "owner=none";
  const char* role = "?";
#if defined(HAS_LIBAMCODEC)
  role = OUTPUT::ThreadRoleName(owner.role);
#endif
  Dl_info info = {};
  std::string site;
#if defined(HAS_LIBAMCODEC)
  if (owner.named)
  {
    const auto* named = static_cast<const OUTPUT::SCouplingSite*>(owner.named);
    const char* file = std::strrchr(named->file, '/');
    site = StringUtils::Format("{}:{} ", file ? file + 1 : named->file, named->line);
  }
#endif
  if (owner.site && dladdr(owner.site, &info) && info.dli_fname)
    site += StringUtils::Format("{}+{:#x}", info.dli_fname,
                               reinterpret_cast<uintptr_t>(owner.site) -
                                   reinterpret_cast<uintptr_t>(info.dli_fbase));
  else
    site += StringUtils::Format("{}", owner.site);
  return StringUtils::Format("owner role={} tid={} site={} held_us={}", role, owner.tid, site,
                             owner.sinceNs ? (atNs - owner.sinceNs) / 1000 : -1);
}

void CRenderManager::TakeCReferences()
{
  // 5.V3-4: C's references, after C stopped (reset outside the locks, as V's swap does)
  std::shared_ptr<CBaseRenderer> cRenderer;
  std::vector<std::shared_ptr<CBaseRenderer>> cReleased;
  {
    std::unique_lock lock(m_statelock);
    cRenderer = std::move(m_cRenderer);
    cReleased.swap(m_cReleased);
  }
  // a decoder C's wake tail parked (m_wakeCodecHeld): C is detached, so no tail moves it now
  ReleaseCodecFromC(nullptr);
  DrainCodecsFromC();
}

void CRenderManager::DrainCLeftovers(bool keepForMain)
{
  if (!m_cDetached.load())
    return;
  if (!m_detachOwed.exchange(false))
    return;
  m_cDetached = false;
  if (!keepForMain)
  {
    TakeCReferences();
    return;
  }
  // review L5: off main, nothing is destroyed: the renderers go to main (ReleaseCLeftovers), a
  // decoder C's wake tail parked joins the ones V's WorkerDuties resets
  {
    std::unique_lock lock(m_statelock);
    if (m_cRenderer)
      m_cLeftovers.push_back(std::move(m_cRenderer));
    for (auto& renderer : m_cReleased)
      m_cLeftovers.push_back(std::move(renderer));
    m_cReleased.clear();
    m_cLeftoversOwed = !m_cLeftovers.empty();
  }
  ReleaseCodecFromC(nullptr);
}

void CRenderManager::ReleaseCLeftovers()
{
  if (!m_cLeftoversOwed)
    return;
  std::vector<std::shared_ptr<CBaseRenderer>> leftovers;
  {
    std::unique_lock lock(m_statelock, std::try_to_lock);
    // main never waits for this: the next pass takes them
    if (!lock.owns_lock())
      return;
    leftovers.swap(m_cLeftovers);
    m_cLeftoversOwed = false;
  }
}

void CRenderManager::ReleaseCodecFromC(std::shared_ptr<CAMLCodec>&& codec)
{
  if (!codec && !m_wakeCodecHeld)
    return;
  std::unique_lock lock(m_presentlock);
  if (codec)
    m_codecReleased.push_back(std::move(codec));
  if (m_wakeCodecHeld)
    m_codecReleased.push_back(std::move(m_wakeCodecHeld));
}

void CRenderManager::DrainCodecsFromC()
{
  std::vector<std::shared_ptr<CAMLCodec>> codecs;
  {
    std::unique_lock lock(m_presentlock);
    codecs.swap(m_codecReleased);
  }
}

bool CRenderManager::GeometryTailOnC(SPresentResult& result)
{
#if defined(HAS_LIBAMCODEC)
  auto* aml = dynamic_cast<CRendererAML*>(result.geom.renderer.get());
  if (!aml)
    return false;
  const bool wrote = aml->GeometryOnC(&result.geom, result.qbufCodec, result.qbufShown);
  ReleaseCodecFromC(std::move(result.qbufCodec));
  result.geom.renderer.reset(); // m_cRenderer still holds it
  return wrote;
#else
  return false;
#endif
}

void CRenderManager::WakeWorkerOnC()
{
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock(m_presentlock);
  NotifyWorker();
}

bool CRenderManager::GeometryWakeOnC(const char*& busy, SRMLockOwner& owner,
                                     SGeomWakeSteps& steps)
{
  busy = nullptr;
  owner = SRMLockOwner();
  steps = SGeomWakeSteps();
  steps.start = SteadyNs();
#if defined(HAS_LIBAMCODEC)
  // RC21 coreelec-br K1 n5994: C waited 116 ms here mid-playback ("GEOMDIAG C tails ... wake
  // max 116262 us", the GTLAT body's no-tick phase), six ticks missed and the frames dropped.
  // A wake tail is no frame's: on a lock another thread holds it is skipped, never waited for
  // (the tick tail runs the geometry at the next tick)
  // a decoder held from a busy wake first: never two, so none is ever the last owner on C
  if (m_wakeCodecHeld)
  {
    std::unique_lock lock(m_presentlock, std::try_to_lock);
    if (!lock.owns_lock())
    {
      busy = "presentlock";
      owner = m_presentlock.Owner();
      return false;
    }
    m_codecReleased.push_back(std::move(m_wakeCodecHeld));
  }
  steps.held = SteadyNs();
  std::shared_ptr<CBaseRenderer> renderer;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock, std::try_to_lock);
    if (!lock.owns_lock())
    {
      busy = "statelock";
      owner = m_statelock.Owner();
      return false;
    }
    if (!GeometryTickSession())
      return false;
    renderer = m_cRenderer;
  }
  steps.statelock = SteadyNs();
  auto* aml = dynamic_cast<CRendererAML*>(renderer.get());
  if (!aml)
    return false;
  std::shared_ptr<CAMLCodec> codec;
  const bool wrote = aml->GeometryOnC(nullptr, codec, false);
  const CRendererAML::SCStamps& stamps = aml->CStamps();
  steps.enter = stamps.enter;
  steps.apply = stamps.apply;
  steps.snapshot = stamps.snapshot;
  steps.state = stamps.state;
  steps.rects = stamps.rects;
  steps.applied = stamps.end;
  if (codec)
  {
    std::unique_lock lock(m_presentlock, std::try_to_lock);
    if (lock.owns_lock())
      m_codecReleased.push_back(std::move(codec));
    else
    {
      m_wakeCodecHeld = std::move(codec);
      busy = "presentlock (decoder kept)";
      owner = m_presentlock.Owner();
    }
  }
  steps.end = SteadyNs();
  return wrote;
#else
  return false;
#endif
}

bool CRenderManager::GeometryTickRenderer() const
{
  return m_presenterMode && V34On();
}

void CRenderManager::SetDecoderSideOnV(bool on)
{
  m_decoderSideOnV = on;
#if defined(HAS_LIBAMCODEC)
  UpdateGraphicsRoute();
#endif
}

#if defined(HAS_LIBAMCODEC)
const char* CRenderManager::GraphicsTickRefusal()
{
  // GT-D1 (Q5, D6): known at the open, so a DVD never starts the route; its SPU's EndRoute
  // (AddVideoPicture) stays as the fallback
  if (m_dvdInput)
    return "DVD";
  if (!aml_transaction_on())
    return "transaction_off";
  if (!aml_vconfigure_on())
    return "vconfigure_off";
  // M1: the route draws the overlays that travel with the frame
  if (!V27On())
    return "V2-7";
  // G and C place them with C's rects
  if (!V34On())
    return "geometrytick_off";
  if (!GeometryTickSession() || !OverlaysTravel())
    return "not on the presenter path";
  if (!aml_presentation_validated())
    return "unvalidated SoC";
  {
    std::unique_lock lock(m_statelock);
    if (!dynamic_cast<CRendererAML*>(m_pRenderer.get()))
      return "not the AML renderer";
  }
  // D-G2-2: stereo output keeps main's route
  GUISNAPSHOT::SSnapshot snapshot;
  if (GUISNAPSHOT::Read(snapshot) && snapshot.stereoMode != static_cast<int>(RenderStereoMode::OFF))
    return "stereo";
  if (const char* why = CServiceBroker::GetWinSystem()->GraphicsTickRefusal())
    return why;
  return GRAPHICSTICK::EndedWhy();
}

void CRenderManager::UpdateGraphicsRoute()
{
  if (!GRAPHICSTICK::Requested())
    return;
  const char* why = GraphicsTickRefusal();
  const unsigned int file = m_fileGen;
  if (!why)
  {
    m_gtickOnFile = file;
    GRAPHICSTICK::SetRoute(true, "configure");
    // GT-6: C writes the knobs for the session
    DISPLAYSTATE::KnobRouteOn();
  }
  // a route that ends mid-file stays ended for the file, today's routes take over
  else if (m_gtickOnFile == file && GRAPHICSTICK::RouteOn())
    GRAPHICSTICK::EndRoute(why);
  else
    GRAPHICSTICK::SetRoute(false, why);
}
#endif

// after a settings or view mode change: V applies the decoder side (L6)
void CRenderManager::DecoderSettingsChanged()
{
  if (!m_decoderSideOnV || !m_presenterMode)
    return;
  m_decoderSettingsGen.fetch_add(1, std::memory_order_relaxed);
  std::unique_lock lock(m_presentlock);
  NotifyWorker();
}

bool CRenderManager::Configure(const VideoPicture& picture, float fps, unsigned int orientation, int buffers)
{

  if (m_amdv_wait_delay.load() == -1)
  {
    int unarmed = -1;
    m_amdv_wait_delay.compare_exchange_strong(unarmed, aml_amdv_wait(picture.hdrType));
  }

  // check if something has changed
  // 5.E2-7 (L-9): which term asked for the reconfigure; the terms keep HEAD's order and
  // short-circuit
  const char* changeReason = nullptr;
  uint64_t p533Skipped = 0;
#if defined(HAS_LIBAMCODEC)
  bool regimeRepublish = false;
#endif
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);

    if (!m_bRenderGUI)
    {
      TagModeFirstConfigure();
      return true;
    }

    if (m_pRenderer == nullptr)
      changeReason = "renderer";
    else if (!m_picture.IsSameParams(picture))
      changeReason = "params";
    else if (m_orientation != orientation)
      changeReason = "orientation";
    else if (m_NumberBuffers != buffers)
      changeReason = "buffers";
#if defined(HAS_LIBAMCODEC)
    // 5.E2-7 (P5-33, D9): while a VS10 DV publish is owed to B2-8 the DV mode is not this
    // picture's reconfigure (B2-8 re-encodes the GUI for it); tested before the call
    else if ((p533Skipped = DISPLAYSTATE::P533Owed()) == 0 && m_pRenderer->ConfigChanged(picture))
#else
    else if (m_pRenderer->ConfigChanged(picture))
#endif
    {
      changeReason = "ConfigChanged";
#if defined(HAS_LIBAMCODEC)
      // 5.G2 GT-2 (M7): only the Amlogic renderer's class (a software-decode renderer applies none)
      regimeRepublish = dynamic_cast<CRendererAML*>(m_pRenderer.get()) != nullptr;
#endif
    }
    else if (TestForceSwap() && m_testForceSwap.exchange(false))
      changeReason = "forceswap";
    if (!changeReason)
    {
#if defined(HAS_LIBAMCODEC)
      if (p533Skipped && p533Skipped != m_p533Logged.exchange(p533Skipped))
        CLog::Log(LOGINFO, "P533 skip epoch {}", p533Skipped);
#endif
      // 5.E2-9c D3 (r5 L2): the hint decision's compare before the "fps" raise; D4: a late
      // picture with its facts raises nothing
      const bool hintSame =
          TxHintConfigureLocked(fps, "kept renderer") == TxHintResult::SAME &&
          !TxBeforeStartLocked();
      if (m_fps != fps)
      {
        CLog::Log(LOGDEBUG, "CRenderManager::Configure - framerate changed from {:4.2f} to {:4.2f}",
                  m_fps, fps);
        m_fps = fps;
        m_pictureDuration = 0.0;
        m_pRenderer->SetFps(fps);
        if (!hintSame)
          RaiseTriggerLocked("fps");
        // the measured vsync phase stays: it is reset only when its fold changes
        // (PrepareNextRender); CheckEnableClockSync() judges sync for the new rate
        m_lateframes = -1;
      }
      // 5.V3-7 (Q3): a same-parameter next file keeps the renderer; its view mode is recorded
      // here (C holds it until the file's first frame)
      if (V37On() && m_viewModeFileGen != m_fileGen)
      {
        m_viewModeFileGen = m_fileGen;
        const CVideoSettings settings = m_playerPort->GetVideoSettings();
        RecordViewMode(settings.m_ViewMode, settings, "same-parameter file");
      }
      PromoteReclockArm();
      TagModeFirstConfigure();
      return true;
    }
  }

#if defined(HAS_LIBAMCODEC)
  {
    const char* holdWhy = nullptr;
    if (TxAttachWaits(holdWhy))
    {
      if (!m_txAttachHold.sinceNs)
      {
        struct timespec ts = {};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        m_txAttachHold.sinceNs = static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
        m_txConfigureHeldGen = m_txAttachHold.gen;
        CLog::Log(LOGINFO, "TXGATE configure held set={}: no presentation coordinator ({})",
                  m_txAttachHold.gen, holdWhy);
      }
      m_txConfigureHeld = true;
      return false;
    }
    // "attach": the hold stays recorded until the attach below succeeds or the hold ends
    if (m_txAttachHold.sinceNs && std::strcmp(holdWhy, "attach") != 0)
      TxAttachReleased(holdWhy);
  }
#endif

  const std::string hdrStr = CStreamDetails::HdrTypeToString(picture.hdrType);
  CLog::Log(LOGDEBUG,
            "CRenderManager::Configure - change configuration. {}x{}. display: {}x{}. framerate: "
            "{:4.2f}. hdrType: {}.",
            picture.iWidth, picture.iHeight, picture.iDisplayWidth, picture.iDisplayHeight, fps,
            hdrStr.empty() ? "none" : hdrStr);
#if defined(HAS_LIBAMCODEC)
  // 5.E2-7 (L-9): the gates count reconfigures without debug logging (shadow sessions only)
  if (aml_transaction_shadow_on())
    CLog::Log(LOGINFO, "RM configure change {} ({})", ++m_configureChanges, changeReason);
  // 5.G2 GT-2 (M7): a class change W did not publish (a DV write off W) reaches the published
  // regime through W
  if (regimeRepublish)
    DISPLAYSTATE::RequestRegimeRepublish("configchanged");
#endif

  // make sure any queued frame was fully presented
  {
    STxLog txLog;
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock(m_presentlock);
#if defined(HAS_LIBAMCODEC)
    // 5.E2-6 (D9): a shut gate selects nothing, so a drain would wait out its 5 s: the queued
    // pictures are discarded and the next picture is re-accepted and re-reported
    if (m_txGate.engaged && m_txGate.shut)
    {
      while (!m_queued.empty())
      {
        m_discard.push_back(m_queued.front());
        m_queued.pop_front();
      }
      m_txGate.accepted = false;
      m_txGate.prerollShown = false;
      m_txGate.prerollMismatchLogged = false;
      m_txGate.reshowE = -1; // 5.E2-11: a re-show owed to the discarded queue
      m_txHoldsDecoder = false;
      if (m_presentstep == PRESENT_READY)
        m_presentstep = PRESENT_IDLE;
      txLog.lines.push_back(StringUtils::Format("TXGATE configure discard set={}", m_txGateGen.load()));
    }
#endif
    XbmcThreads::EndTime<> endtime(5000ms);
    m_forceNext = true;
    while (m_presentstep != PRESENT_IDLE)
    {
      if(endtime.IsTimePast())
      {
        CLog::Log(LOGWARNING, "CRenderManager::Configure - timeout waiting for state");
        m_forceNext = false;
        return false;
      }
      // 5.V2-4: a stop ends the wait (set only on V's path)
      if (m_closed)
      {
        m_forceNext = false;
        return false;
      }
      PresentWait(lock, endtime.GetTimeLeft());
    }
    m_forceNext = false;
  }

#if defined(HAS_LIBAMCODEC)
  // a file opened while the display gave no vblanks (a hotplug restore in progress) joins the
  // coordinator at a configure once the output is back
  bool retryAttach = false;
  if (V24On())
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    retryAttach = !m_coordinator && !m_coordinatorStopped;
  }
  if (retryAttach && StartCoordinator())
    CLog::Log(LOGINFO, "CRenderManager::Configure - presentation coordinator attached at a configure");
  else if (retryAttach)
  {
    // E214-1: the attach failed (no vblank in its wait): a held set tries again, paced
    const char* holdWhy = nullptr;
    if (TxAttachWaits(holdWhy))
    {
      if (!m_txAttachHold.sinceNs)
      {
        struct timespec ts = {};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        m_txAttachHold.sinceNs = static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
        m_txConfigureHeldGen = m_txAttachHold.gen;
        CLog::Log(LOGINFO, "TXGATE configure held set={}: the attach failed ({})",
                  m_txAttachHold.gen, holdWhy);
      }
      m_txConfigureHeld = true;
      return false;
    }
    if (m_txAttachHold.sinceNs)
      TxAttachReleased(holdWhy);
  }
  if (m_txAttachHold.sinceNs)
  {
    bool attached;
    {
      MAINCOUPLING_ACCESSOR("RM m_statelock");
      std::unique_lock lock(m_statelock);
      attached = m_coordinator != nullptr;
    }
    if (attached)
      TxAttachReleased("attached");
  }
  if (V24On())
  {
    const char* why = nullptr;
    {
      MAINCOUPLING_ACCESSOR("RM m_statelock");
      std::unique_lock lock(m_statelock);
      if (m_closed)
        why = "closed";
      else if (!dynamic_cast<CAMLVideoBuffer*>(picture.videoBuffer))
        why = "not an Amlogic picture";
      else if (!m_coordinator || !m_coordinatorDelivers)
        why = "no presentation coordinator";
      else
        m_vConfiguring = true;
    }
    if (!why)
      return ConfigureOnV(picture, fps, orientation, buffers);
    if (std::strcmp(why, "closed") == 0)
    {
      CLog::Log(LOGINFO, "VCONFIGURE refused player={} file={} (stopped)", m_playerGen,
                m_fileGen.load());
      return false;
    }
    if (m_mainPassLogged != m_fileGen)
    {
      m_mainPassLogged = m_fileGen;
      CLog::Log(LOGINFO, "VCONFIGURE main pass ({}) player={} file={}", why, m_playerGen,
                m_fileGen.load());
    }
  }
#endif

  // REL21-2: before the lock (it reads the display's DV caps and the settings mirror)
  const float multiplesLimit = aml_dv_refresh_multiples_limit(picture.hdrType);
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    m_picture.SetParams(picture);
    m_pictureHdrType = picture.hdrType;
    m_pictureMultiplesLimit = multiplesLimit;
    m_fps = fps;
    m_pictureDuration = 0.0;
    m_orientation = orientation;
    m_NumberBuffers  = buffers;
    m_renderState = STATE_CONFIGURING;
    m_stateEvent.Reset();
    m_clockSync.Reset();
    m_dvdClock.ResetVsyncAdjust();
    m_pConfigPicture = std::make_unique<VideoPicture>();
    m_pConfigPicture->CopyRef(picture);
    PromoteReclockArm();

    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock2(m_presentlock);
    m_presentstep = PRESENT_READY;
    m_presentevent.notifyAll();
  }

  if (!m_stateEvent.Wait(std::chrono::seconds(m_render_timeout)))
  {
    CLog::Log(LOGWARNING, "CRenderManager::Configure - timeout waiting for configure");
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    return false;
  }

  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (m_renderState != STATE_CONFIGURED)
  {
    CLog::Log(LOGWARNING, "CRenderManager::Configure - failed to configure");
    return false;
  }

  return true;
}

bool CRenderManager::HasVisibleOverlay() const
{
  // m_presentsource is written under m_presentlock by the render thread and
  // this is called from the GUI and process threads. Copy it under the lock,
  // then ask the overlay renderer without holding it (the overlay renderer
  // takes its own lock; never nest the two).
  int source;
  {
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock(m_presentlock);
    // with the coordinator: the source FrameMove pinned
    source = m_presenterMode && m_presentsource != -1 ? m_renderSource : m_presentsource;
  }
  return m_overlays.HasVisibleOverlay(source);
}

bool CRenderManager::Configure()
{
  // lock all interfaces
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock2(m_presentlock);
  std::unique_lock lock3(m_datalock);
  CMainHold hold("Configure", false);
  // 5.V2-4b: a renderer configured here keeps main's stored timing
  m_composing = false;
#if defined(HAS_LIBAMCODEC)
  const int64_t startNs = SteadyNs();
  const char* oldKind = RendererKind(m_pRenderer.get());
  // 5.V2-1 (N2): whether V's path would take it
  const auto logConfigure = [&](bool result)
  {
    const char* path = "V's path would take it";
    if (!aml_vconfigure_on())
      path = "vconfigure off";
    else if (!m_commitTiming)
      path = "B2-3 timing off";
    else if (!result)
      path = "failed";
    else if (!m_presenterMode)
      path = "not a presenter-mode renderer";
    const auto* aml = dynamic_cast<const CRendererAML*>(m_pRenderer.get());
    CLog::Log(LOGINFO,
              "VCONFIGURE main pass player={} file={} renderer {}->{} {} encoding {} in {:.1f} ms "
              "({})",
              m_playerGen, m_fileGen.load(), oldKind, RendererKind(m_pRenderer.get()),
              result ? "configured" : "failed", result && aml ? aml->GuiEncodingName() : "none",
              static_cast<double>(SteadyNs() - startNs) / 1e6, path);
    if (result && aml)
      LogGuiEncoding("configure", 0, aml->GuiEncodingName(), m_playerGen, m_fileGen.load(), 0,
                     "in CRendererAML::Configure, under the RM locks");
  };
#else
  const auto logConfigure = [](bool) {};
#endif

  if (m_pRenderer)
  {
    // A new segment gets a new renderer. When it is the same kind, the process-
    // wide display state the old one set up (the Amlogic GUI HDR regime) is
    // carried over and the new renderer's Configure adjusts it; only a change
    // of kind - e.g. a software-decoded segment falling back to the GLES
    // renderer - must release it first, or the new renderer would paint into
    // a regime it knows nothing about.
    std::shared_ptr<CBaseRenderer> old = std::move(m_pRenderer);
    CreateRenderer();
    if (!m_pRenderer || typeid(*m_pRenderer) != typeid(*old))
      old->EndRenderSession();
    CLog::Log(LOGDEBUG, "{} - deleting renderer", __FUNCTION__);
    old.reset();
  }

  if (!m_pRenderer)
  {
    CreateRenderer();
    if (!m_pRenderer)
    {
      logConfigure(false);
      return false;
    }
  }

  const CVideoSettings settings = m_playerPort->GetVideoSettings();
  m_pRenderer->SetVideoSettings(settings);
  RecordViewMode(settings.m_ViewMode, settings, "configure");
  m_viewModeFileGen = m_fileGen;
  bool result = m_pRenderer->Configure(*m_pConfigPicture, m_fps, m_orientation);
  if (result)
  {
    CRenderInfo info = m_pRenderer->GetRenderInfo();
    int renderbuffers = info.max_buffer_size;
    m_QueueSize = renderbuffers;
    if (m_NumberBuffers > 0)
      m_QueueSize = std::min(m_NumberBuffers, renderbuffers);

    if(m_QueueSize < 2)
    {
      m_QueueSize = 2;
      CLog::Log(LOGWARNING, "CRenderManager::Configure - queue size too small ({}, {}, {})",
                m_QueueSize, renderbuffers, m_NumberBuffers);
    }

    m_pRenderer->SetBufferSize(m_QueueSize);
    m_pRenderer->Update();

    const bool presenterMode =
        m_coordinator && m_coordinatorDelivers && m_pRenderer->SupportsOffThreadPresent();
    if (presenterMode != m_presenterMode)
      CLog::Log(LOGINFO, "CRenderManager::Configure - video frames released by the {}",
                presenterMode ? "presentation coordinator" : "render thread");
    m_presenterMode = presenterMode;
    m_pRenderer->SetOffThreadPresent(m_presenterMode);
    aml_set_video_presenter_active(m_presenterMode);

    m_playerPort->UpdateRenderInfo(info);
    m_playerPort->UpdateGuiRender(true);
    m_playerPort->UpdateVideoRender(m_pRenderer->VideoBypassesFramebuffer());

    m_queued.clear();
    m_discard.clear();
    m_free.clear();
    m_presentsource = -1;
    m_renderSource = -1;
    m_presentsourcePast = -1;
    for (int i = 0; i < m_QueueSize; i++)
      m_free.push_back(i);
    NotifyWorker();

    m_bRenderGUI = true;
    m_videostarted = std::chrono::steady_clock::now();
    // 5.E2-9c D3: V's side wrote the picture and left the arm pending; D4: a late picture with
    // its facts raises nothing
    if (TxHintConfigureLocked(m_fps, "configure") != TxHintResult::SAME || TxBeforeStartLocked())
      RaiseTriggerLocked("configure");
    TagModeFirstConfigure();
    m_presentstep = PRESENT_IDLE;
    m_presentpts = DVD_NOPTS_VALUE;
    m_lateframes = -1;
    m_presentevent.notifyAll();
    m_renderedDebugOverlay = false;
    m_renderDebug = false;
    m_clockSync.Reset();
    m_dvdClock.ResetVsyncAdjust();
    m_overlays.Reset();
    m_overlays.SetStereoMode(m_picture.stereoMode);

    m_renderState = STATE_CONFIGURED;

    CLog::Log(LOGDEBUG, "CRenderManager::Configure - {}", m_QueueSize);
  }
  else
    m_renderState = STATE_UNCONFIGURED;

  m_pConfigPicture.reset();

  m_stateEvent.Set();
  m_playerPort->VideoParamsChange();
  logConfigure(result);
  return result;
}

#if defined(HAS_LIBAMCODEC)
bool CRenderManager::ConfigureOnV(const VideoPicture& picture,
                                  float fps,
                                  unsigned int orientation,
                                  int buffers)
{
  const int64_t startNs = SteadyNs();
  // GL-free: the video half and the queue size, with no RM lock; geometry and the GUI encoding
  // are main's duties
  auto renderer = std::make_shared<CRendererAML>();
  renderer->SetVideoSettings(m_playerPort->GetVideoSettings());
  renderer->ConfigureVideo(picture, fps, orientation, DISPLAYSTATE::PublishedHdrDisplay());
  CRenderInfo info = renderer->GetRenderInfo();
  const int renderbuffers = info.max_buffer_size;
  int queueSize = buffers > 0 ? std::min(buffers, renderbuffers) : renderbuffers;
  if (queueSize < 2)
  {
    queueSize = 2;
    CLog::Log(LOGWARNING, "CRenderManager::Configure - queue size too small ({}, {}, {})",
              queueSize, renderbuffers, buffers);
  }
  renderer->SetBufferSize(queueSize);
  renderer->Update();
  const int64_t builtNs = SteadyNs();
  // REL21-2: before the locks (it reads the display's DV caps and the settings mirror)
  const float multiplesLimit = aml_dv_refresh_multiples_limit(picture.hdrType);

  std::shared_ptr<CBaseRenderer> old;
  std::vector<std::shared_ptr<CBaseRenderer>> cReleased; // reset after the locks, as old
  const char* oldKind;
  bool swapped = false;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock2(m_presentlock);
    std::unique_lock lock3(m_datalock);
    oldKind = RendererKind(m_pRenderer.get());
    m_vConfiguring = false;
    if (!m_closed)
    {
      swapped = true;
      cReleased.swap(m_cReleased);
      const CVideoSettings settings = m_playerPort->GetVideoSettings();
      renderer->SetVideoSettings(settings);
      // main's ApplyGeometry computes from these (D1, r1 B2)
      RecordViewMode(settings.m_ViewMode, settings, "configure on V");
      m_viewModeFileGen = m_fileGen;
      old = std::move(m_pRenderer);
      // the old renderer's decoder buffers go now (a main pass may hold it a while); one of
      // another kind (the GLES placeholder) is deleted on main
      if (auto* aml = dynamic_cast<CRendererAML*>(old.get()))
        aml->Flush(false);
      else if (old)
        m_retire.push_back(std::move(old));
      m_pRenderer = renderer;

      m_picture.SetParams(picture);
      m_pictureHdrType = picture.hdrType;
      m_pictureMultiplesLimit = multiplesLimit;
      m_fps = fps;
      m_pictureDuration = 0.0;
      m_orientation = orientation;
      m_NumberBuffers = buffers;
      // 5.E2-9c D3; D4: a late picture with its facts raises nothing
      const bool hintSame =
          TxHintConfigureLocked(fps, "configure on V") == TxHintResult::SAME &&
          !TxBeforeStartLocked();
      PromoteReclockArm();

      m_QueueSize = queueSize;
      const bool presenterMode =
          m_coordinator && m_coordinatorDelivers && renderer->SupportsOffThreadPresent();
      if (presenterMode != m_presenterMode)
        CLog::Log(LOGINFO, "CRenderManager::Configure - video frames released by the {}",
                  presenterMode ? "presentation coordinator" : "render thread");
      m_presenterMode = presenterMode;
      renderer->SetOffThreadPresent(presenterMode);
      aml_set_video_presenter_active(presenterMode);

      m_playerPort->UpdateRenderInfo(info);
      m_playerPort->UpdateGuiRender(true);
      m_playerPort->UpdateVideoRender(renderer->VideoBypassesFramebuffer());

      m_queued.clear();
      m_discard.clear();
      m_free.clear();
      m_presentsource = -1;
      m_renderSource = -1;
      m_presentsourcePast = -1;
      for (int i = 0; i < m_QueueSize; i++)
        m_free.push_back(i);
      NotifyWorker();

      m_bRenderGUI = true;
      m_videostarted = std::chrono::steady_clock::now();
      if (!hintSame)
        RaiseTriggerLocked("configure");
      TagModeFirstConfigure();
      m_presentstep = PRESENT_IDLE;
      m_presentpts = DVD_NOPTS_VALUE;
      m_lateframes = -1;
      m_presentevent.notifyAll();
      m_clockSync.Reset();
      m_dvdClock.ResetVsyncAdjust();
      m_presentVblanks = renderer->PresentVblanks();
      WriteTimingFacts(picture.hdrType, m_presentVblanks);
      m_composing = true;
      TimingInputsWritten();
      ++m_rgen;
      m_renderState = STATE_CONFIGURED;
      m_stateEvent.Set();
    }
  }
  const int64_t swappedNs = SteadyNs();
  if (!swapped)
  {
    CLog::Log(LOGINFO, "VCONFIGURE refused player={} file={} (stopped while building)",
              m_playerGen, m_fileGen.load());
    return false;
  }
  old.reset();
  m_playerPort->VideoParamsChange();
  CLog::Log(LOGINFO,
            "VCONFIGURE V's path player={} file={} renderer {}->{} encoding {} built in {:.1f} ms "
            "swap {:.3f} ms",
            m_playerGen, m_fileGen.load(), oldKind, RendererKind(renderer.get()),
            renderer->GuiEncodingName(), static_cast<double>(builtNs - startNs) / 1e6,
            static_cast<double>(swappedNs - builtNs) / 1e6);
  return true;
}

bool CRenderManager::ApplyConfigureDuties()
{
  std::vector<std::shared_ptr<CBaseRenderer>> retire;
  std::shared_ptr<CBaseRenderer> renderer;
  VideoPicture picture;
  unsigned int rgen = 0;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    CMainHold hold("FrameMove duties");
    retire.swap(m_retire);
    if (m_rgen != m_appliedRgen && m_renderState == STATE_CONFIGURED)
    {
      renderer = m_pRenderer;
      picture.SetParams(m_picture);
      rgen = m_rgen;
    }
  }
  for (auto& old : retire)
  {
    // as Configure() on a change of kind
    old->EndRenderSession();
    CLog::Log(LOGINFO, "VCONFIGURE retired renderer {} on main player={} file={}",
              RendererKind(old.get()), m_playerGen, m_fileGen.load());
    old.reset();
  }
  if (!renderer)
    return false;

  // what Configure() does on main for a new renderer, with no RM lock
  m_renderedDebugOverlay = false;
  m_renderDebug = false;
  m_overlays.Reset();
  m_overlays.SetStereoMode(picture.stereoMode);
  if (auto* aml = dynamic_cast<CRendererAML*>(renderer.get()))
  {
    const int64_t startNs = SteadyNs();
    aml->ApplyGeometry();
    const bool isHdrDisplay =
        DISPLAYSTATE::HdrDisplay(CServiceBroker::GetWinSystem()->IsHDRDisplay());
    const unsigned int dvOutputMode = aml_dv_get_output_mode();
    aml->StoreGuiEncoding(picture, dvOutputMode, isHdrDisplay);
    aml->ApplyGuiEncoding(picture, dvOutputMode, isHdrDisplay, "duties");
    LogGuiEncoding("configure", 0, aml->GuiEncodingName(), m_playerGen, m_fileGen.load(),
                   startNs, "V's swap, no RM lock");
  }
  m_appliedRgen = rgen;
  UpdateLatencyTweak("configure");
  // No FrameWait here (upstream's after its own Configure, kept on the legacy path): V presents
  // through the coordinator on this path, so main has no picture to wait for (I1).
  return true;
}
#endif

void CRenderManager::LogPinRefused(const char* where)
{
  unsigned int rgen;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    rgen = m_rgen;
  }
  if (rgen == m_pinRefusedLogged)
    return;
  m_pinRefusedLogged = rgen;
  CLog::Log(LOGINFO,
            "VCONFIGURE {} player={} file={} rgen {} applied {}: RenderWithoutPicture this pass",
            where, m_playerGen, m_fileGen.load(), rgen, m_appliedRgen);
}

bool CRenderManager::IsConfigured() const
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (m_renderState == STATE_CONFIGURED)
    return true;
  else
    return false;
}

void CRenderManager::ShowVideo(bool enable)
{
  m_showVideo = enable;
  if (!enable)
    DiscardBuffer();
}

void CRenderManager::FrameWait(std::chrono::milliseconds duration)
{
  XbmcThreads::EndTime<> timeout{duration};
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock(m_presentlock);
  while(m_presentstep == PRESENT_IDLE && !timeout.IsTimePast())
    PresentWait(lock, timeout.GetTimeLeft());
}

bool CRenderManager::IsPresenting()
{
  if (!IsConfigured())
    return false;

  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock(m_presentlock);
  if (!m_presentTimer.IsTimePast())
    return true;
  else
    return false;
}

void CRenderManager::FrameMove()
{
  m_mainFrames.fetch_add(1, std::memory_order_relaxed);
  // presentation #4: what a stop left to C's step, once C noted the detach, and what V's next
  // attach moved off C (review L5)
  DrainCLeftovers(false);
  ReleaseCLeftovers();
  TestMainStall("framemove");
  TestStall("start");
  TestStall("stop");
  TestStall("nextfile");
  TestStall("playing");
#if defined(HAS_LIBAMCODEC)
  // test (5H-G2 parkflip): a mode set's park met a UI flip in flight; main stalls in the form
  // while C's ack waits on it
  if (VStallAt("parkflip") && aml_presenter_test_parkflip_mainstall())
    TestStall("parkflip", true);
#if defined(RP_TEST_HOOKS)
  // the local path, uncached: special:// re-enters CFile::Exists with the directory cache, which
  // hides a file created after the cache was filled
  static const std::string trigger = CSpecialProtocol::TranslatePath("special://temp/geometrystall_now");
  if (VStallAt("geometry") && XFILE::CFile::Exists(trigger, false))
  {
    XFILE::CFile::Delete(trigger);
    ArmTestStall("geometry");
    TestStall("geometry");
  }
#endif
#endif
  bool firstFrame = false;
  std::shared_ptr<CBaseRenderer> renderer;
  bool applied = true;
#if defined(HAS_LIBAMCODEC)
  ReencodeOnOutputChange();
  if (V24On())
    firstFrame = ApplyConfigureDuties();
#endif

  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    CMainHold hold("FrameMove state");
    if (m_renderState == STATE_UNCONFIGURED)
    {
      hold.End();
      lock.unlock();
      // No video configured. A disc can still show a screen with no playlist
      // (BD-J); keep its presentation-time composition current for Render().
      // No display-mode decision without a picture: the first Configure()
      // triggers the resolution update again.
      m_overlays.PrepareOverlays(-1);
      return;
    }
  }

  UpdateResolution();
  PublishDisplayTiming();
  TestStall("afterpublish");

  // A GUI pass while graphics were withheld left the plane without them, and
  // an unchanged composition never dirties the GUI again (TNG's language page
  // drawn just before a held start, P5-11): repaint once they are released.
  const bool withheld = GraphicsWithheld();
  if (m_graphicsWithheld && !withheld)
  {
    // GT-7: on the route G holds and releases its own graphics; main's GUI has none to repaint
    if (!m_overlays.AllOnPlane())
      OVERLAY::MarkDirty();
    // E2-9b D6 row 7: the release instant on the schedule's clock base (CLOCK_MONOTONIC ns)
    CLog::Log(LOGINFO, "RM graphics released at {} ns",
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now().time_since_epoch())
                  .count());
  }
  m_graphicsWithheld = withheld;

  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    CMainHold hold("FrameMove configuring");

    if (m_renderState == STATE_UNCONFIGURED)
      return;
    else if (m_renderState == STATE_CONFIGURING)
    {
      hold.End();
      lock.unlock();
      if (!Configure())
        return;
      UpdateLatencyTweak("configure");
      firstFrame = true;
      FrameWait(50ms);
    }

    if (!m_presenterMode)
      CheckEnableClockSync();

    // the pass's reference, after Configure() deleted the old renderer
    if (lock.owns_lock())
    {
      renderer = m_pRenderer;
      applied = m_rgen == m_appliedRgen;
    }
    else
    {
      MAINCOUPLING_ACCESSOR("RM m_statelock");
      lock.lock();
      CMainHold refHold("FrameMove configuring");
      renderer = m_pRenderer;
      applied = m_rgen == m_appliedRgen;
    }
  }
  TestStall("firstpic");
  int source;
  if (m_presenterMode)
  {
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock2(m_presentlock);
    CMainHold hold("FrameMove pin");
    // 5.V3-6: on the path main does not re-arm RM's teardown marker
    if (!GeometryTickSession())
      m_bRenderGUI = true;
    // 5.V2-4: a renderer V swapped in after this pass's duties is drawn from the next pass
    source = applied ? m_presentsource : -1;
    m_renderSource = source;
    m_pin.onPath = GeometryTickSession();
    m_pin.index = source;
    if (source >= 0)
    {
      m_pin.pts = m_Queue[source].pts;
      m_pin.presentfield = m_Queue[source].presentfield;
      m_pin.presentmethod = m_Queue[source].presentmethod;
      if (m_pin.onPath)
      {
        m_pin.framedOverlays = m_Queue[source].framedOverlays;
        m_pin.overlaySerial = m_Queue[source].overlaySerial;
        m_pin.segmentGen = m_Queue[source].segmentGen;
        if (m_pin.framedOverlays && m_pin.overlaySerial > m_overlayFloor)
          m_pin.overlays = m_Queue[source].overlays;
        else
          m_pin.overlays = {};
      }
    }
  }
  if (!applied)
    LogPinRefused("pin skipped");
  else
  {
    // 5H-G1 Q-B: main's frame selection reads the vblank phase before m_presentlock. The read is
    // a DRM ioctl that waits out the kernel's modeset at a replug (hpd restore, 44-130 ms seen
    // under outputdrive_off), and C waited behind main's m_presentlock for all of it
    SMainLatency mainLatency;
    if (!(V24On() && m_presenterMode))
    {
      mainLatency.ms = CServiceBroker::GetWinSystem()->GetFrameLatencyAdjustment();
      struct timespec now = {};
      clock_gettime(CLOCK_MONOTONIC, &now);
      mainLatency.atNs = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
    }
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock2(m_presentlock);
    CMainHold hold("FrameMove present");

    if (m_queued.empty())
    {
      m_presentstep = PRESENT_IDLE;
    }
    else
    {
      m_presentTimer.Set(1000ms);
    }

    const bool forced = m_forceNext;
    // 5.V2-4: with the presenter the coordinator selects the frame at the vblank and takes the
    // worker's start picture; main's selection queried the vblank and waited out W's mode
    // commit holding m_presentlock
    const bool mainPresents = !(V24On() && m_presenterMode);
    if (m_presentstep == PRESENT_READY && mainPresents)
      PrepareNextRender(-1, nullptr, &mainLatency);
    // without the presenter the render thread takes the worker's start picture
    if (mainPresents && forced && m_forceGen >= 0 && m_presentstep != PRESENT_READY)
    {
      m_forceNext = false;
      m_forceDoneGen = m_forceGen;
      m_forceGen = -1;
      NotifyWorker();
    }

    if (m_presentstep == PRESENT_FLIP)
    {
      m_presentstep = PRESENT_FRAME;
      m_presentevent.notifyAll();
    }

    // release all previous (5.V3-5: on the path the coordinator releases them all)
    for (std::deque<int>::iterator it = m_discard.begin();
         !(m_presenterMode && m_pin.onPath) && it != m_discard.end();)
    {
      // renderer may want to keep the frame for postprocessing
      if (!m_pRenderer->NeedBuffer(*it) || !m_bRenderGUI)
      {
        m_pRenderer->ReleaseBuffer(*it);
        if (!m_Queue[*it].framedOverlays)
          m_overlays.Release(*it);
        m_free.push_back(*it);
        it = m_discard.erase(it);
        NotifyWorker();
      }
      else
        ++it;
    }

    m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());
    // 5.V3-6: on the path main does not re-arm RM's teardown marker
    if (!GeometryTickSession())
      m_bRenderGUI = true;
    source = m_presentsource;
  }

  m_playerPort->UpdateGuiRender(IsGuiLayer() || !renderer->VideoBypassesFramebuffer() ||
                                firstFrame);

  // Run libass for the current PTS and cache the output for ConvertLibass
  // to use during the render pass. PrepareOverlays MarkDirty's on libass
  // changes and on PGS/DVB/SPU arrival/disappearance.
  unsigned int segmentGen = 0;
  bool framed = false;
  uint64_t serial = 0;
  OVERLAY::FrameOverlays overlays;
  {
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock(m_presentlock);
    // 5.V3-5: on the path from the pin record (C may have freed the buffer since the pin)
    if (m_presenterMode && m_pin.onPath && m_pin.index >= 0 && m_pin.framedOverlays)
    {
      source = m_pin.index;
      framed = true;
      serial = m_pin.overlaySerial;
      if (serial > m_overlayFloor)
        overlays = std::move(m_pin.overlays);
      segmentGen = m_pin.segmentGen;
    }
    // 5.V2-7: the overlays of the frame Render draws, copied with it
    else if (m_presenterMode && m_renderSource >= 0 && m_Queue[m_renderSource].framedOverlays)
    {
      source = m_renderSource;
      framed = true;
      serial = m_Queue[source].overlaySerial;
      if (serial > m_overlayFloor)
        overlays = m_Queue[source].overlays;
    }
    if (!framed || !m_pin.onPath)
      if (source >= 0 && source < NUM_BUFFERS)
        segmentGen = m_Queue[source].segmentGen;
  }
  // test (vconfigure_mainstall overlay playing): what V queued while main held the overlay lock
  const bool stallArmed = m_overlays.TestStallArmed();
  const unsigned int added = m_picturesAdded;
  const auto stallStart = std::chrono::steady_clock::now();
#if defined(HAS_LIBAMCODEC)
  // GT-4: main keeps the untimed graphics; follows a route G or V ended mid-file
  if (GRAPHICSTICK::Requested())
  {
    bool on;
    uint64_t session;
    GRAPHICSTICK::RouteState(on, session);
    // a hand-back: main draws the timed overlays again once G has left, so a line is never on
    // both planes at a hand-back (both copy libass's output under its lock, in either order).
    // One way only (GT-D13): at a mid-file route-on G draws the line at once, while main's last
    // GUI frame keeps its copy until this pass repaints it (one main pass, or a main stall), the
    // I1 trade: G never waits for main
    const GRAPHICSTICK::SSide side = GRAPHICSTICK::GSide();
    m_overlays.SetTimedOnPlane(on || side.on);
    // graphics_plane #2 step A (log only): main's buffers of this pass name the hand-back
    GRAPHICSTICK::NoteMainHandBack(side.handBack);
    if (on)
    {
      // review rB m-3: the published subtitle position follows C's area, not main's last pass
      CRect src, dst, view;
      unsigned int rgen = 0;
      if (auto* aml = dynamic_cast<CRendererAML*>(renderer.get());
          aml && aml->VideoGeometryFromC(src, dst, view, rgen))
        m_overlays.SetVideoRect(src, dst, view);
    }
  }
#endif
  m_overlays.PrepareOverlays(source, segmentGen, framed ? &overlays : nullptr, serial);
  if (stallArmed)
    CLog::Log(LOGWARNING,
              "VCONFIGURE test stall overlay ended: {} pictures added in {} ms, framed {}",
              m_picturesAdded - added,
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - stallStart)
                  .count(),
              framed);
}

CRenderManager::SStereoAskToken CRenderManager::StereoAskOwedAdd()
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  ++m_stereoAskOwed;
  m_stereoAskSeqNow = ++m_stereoAskSeq;
  return {m_stereoAskEpoch, m_stereoAskSeq, m_modeFirstGen.load()};
}

void CRenderManager::StereoAskDone(const SStereoAskToken& token, StereoAnswer answer)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  const char* name = answer == StereoAnswer::CHOSEN ? "chosen"
                     : answer == StereoAnswer::KEPT ? "kept"
                                                    : "declined";
  if (token.epoch != m_stereoAskEpoch)
  {
    CLog::Log(LOGINFO, "3DASK {} answered ({}) for an earlier file: ignored", token.seq, name);
    return;
  }
  // one outbound thread: answers arrive in the asks' order, so this is the newest answered.
  // Answer, count and owed change together under the lock (main reads them together)
  m_stereoAskAnswer = static_cast<int>(answer);
  m_stereoAskAnswerGen = token.gen;
  m_stereoAskAnsweredSeq = token.seq;
  ++m_stereoAskAnswers;
  if (answer == StereoAnswer::CHOSEN)
    m_stereoAskAnswered = true;
  if (m_stereoAskOwed > 0)
    --m_stereoAskOwed;
  // the decided 2D pass of any decline posts no AV change (OnStreamChange would ask at once)
  if (answer == StereoAnswer::DECLINED)
    m_stereoAskDeclinePass = true;
  // a pass withheld for the ask is decided now: a kept or declined answer has no trigger of
  // its own. A choice always raises (review_rv4_3d_r2 R5-1): one that leaves the GUI's stereo
  // mode as it was raises nothing itself, and a seek's hold waits for its decision. Bounded:
  // CHOSEN latches, so no later AV change owes an ask that could answer it again
  const bool withheld = m_stereoAskWithheld.exchange(false);
  const bool raise = withheld || answer == StereoAnswer::CHOSEN;
  if (raise)
    RaiseTriggerLocked(answer == StereoAnswer::CHOSEN ? "3d choice"
                       : answer == StereoAnswer::KEPT ? "3d kept"
                                                      : "3d declined");
  CLog::Log(LOGINFO, "3DASK {} answered ({}), set {}, owed {}: {}", token.seq, name, token.gen,
            m_stereoAskOwed.load(),
            withheld ? "withheld pass raised"
            : raise  ? "choice raised (no pass withheld)"
                     : "no pass withheld");
}

void CRenderManager::StereoAskNotOwed()
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (m_stereoAskOwed.load() > 0 || !m_stereoAskWithheld.exchange(false))
    return;
  RaiseTriggerLocked("3d not asked");
  CLog::Log(LOGINFO, "3DASK an AV change owed no ask: withheld pass raised");
}

void CRenderManager::StereoAskWithholdLocked(unsigned int answersAtPass,
                                             unsigned int epochAtPass,
                                             const char* why)
{
  if (epochAtPass != m_stereoAskEpoch)
  {
    CLog::Log(LOGINFO, "3DASK pass of an earlier file not withheld");
    return;
  }
  if (m_stereoAskAnswers.load() != answersAtPass)
  {
    RaiseTriggerLocked("3d answered");
    CLog::Log(LOGINFO, "3DASK {} answered during the pass ({}): raised again",
              m_stereoAskAnsweredSeq.load(), why);
    return;
  }
  m_stereoAskWithheld = true;
  CLog::Log(LOGINFO, "3DASK {} pass withheld ({}), set {}", m_stereoAskSeq, why,
            m_modeFirstGen.load());
}

void CRenderManager::BeginFile()
{
  {
    // bluray #15 B3: an ask still owed belongs to the last file (its job is ignored)
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    ++m_stereoAskEpoch;
    m_stereoAskSeq = 0;
    m_stereoAskSeqNow = 0;
    m_stereoAskAnsweredSeq = 0;
    m_stereoAskAnswerGen = 0;
    m_stereoAskOwed = 0;
    m_stereoAskAnswer = static_cast<int>(StereoAnswer::NONE);
    m_stereoAskAnswered = false;
    m_stereoAskWithheld = false;
    m_stereoAskDeclinePass = false;
  }
#if defined(HAS_LIBAMCODEC)
  // 5.E2-7 (D9, r2 L6): an owed VS10 epoch never reaches the next file's first Configure
  DISPLAYSTATE::P533Clear(0, "file change");
#endif
#if defined(HAS_LIBAMCODEC)
  if (aml_transaction_on())
  {
    // 5.E2-6: a next file never inherits a gate
    STxLog txLog;
    std::unique_lock lock(m_presentlock);
    ClearTxGateLocked("next file", txLog);
  }
#endif
  m_filePicturesFrom = m_picturesAdded.load();
#if defined(HAS_LIBAMCODEC)
  GRAPHICSTICK::NewFile();
  if (GRAPHICSTICK::Requested())
    OVERLAY::ResetPublishedSubtitleLayout();
#endif
  // a new file: any phase still pending belongs to the last one, and so does
  // its output mode decision (a running player opening the next file skips
  // PreInit; left set, a start from the GUI skipped its hold for the mode)
  m_dvdClock.ClearVsyncAdjust(true);
  m_sessionModeDecided = false;
  m_startHeld = false;
  {
    // C's selection state (PrepareNextRender, under m_presentlock on C and on main)
    std::unique_lock lock(m_presentlock);
    m_startGate = false;
  }
  m_closed = false;
  LogLead(m_fileGen);
  ++m_fileGen;
  if (VStallAt("firstpic"))
    m_testStallArmed = 1;
  else if (VStallAt("afterpublish"))
    m_testStallArmed = 2;
  else if (VStallAt("stop"))
    m_testStallArmed = 0;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    CMainHold hold("BeginFile");
    m_modeFirstGate = false;
    if (m_reclockPending || m_reclockArmed)
      CLog::Log(LOGINFO, "CRenderManager - frac re-clock arm dropped (new file)");
    m_reclockPending = false;
    m_reclockArmed = false;
    // E2-8b D5b: the last file's start outcome
    if (m_txShutGen)
    {
      // E2-8b NOTE: every exit lets main back in before BeginFile; a shut left here is cleared
      CLog::Log(LOGWARNING, "TXSTART set={} still shut at the next file: main let back in",
                m_txShutGen.load());
      m_txShutGen = 0;
    }
    m_txMidShut = false;
    m_txMidHandBack = false;
    m_txMidHandBackAsk = false;
    m_txOutcome = {};
    m_txCommitInFlight = false;
    m_txArmTaken = {};
    m_txOwedDecision = false;
    // 5.E2-9c D3
    m_txConfiguredGen = 0;
    m_txHintPictureOwed = 0;
    m_txHintCompare = TxHintResult::NONE;
#if defined(HAS_LIBAMCODEC)
    // 5.B2-5b: a retry of the last file's set is not this file's
    if (m_rmRetry)
    {
      m_rmRetry = false;
      m_resolutionInFlight = false;
      CLog::Log(LOGINFO, "OUTPUTDRIVE rm retry abandoned (new file)");
    }
    // E211-9: an owed decision is the ended file's
    m_rmOwedAtReset = false;
    m_rmOwedResetPending = false;
    m_rmOwedCycles = 0;
    m_rmOwedToken = 0;
#endif
  }
  // the kernel's DV wait (amdv_wait_delay vsyncs before the mode set) is
  // armed by the file's first picture: left at its first value, a second DV
  // file in one player waited nothing, or never once an SDR file came first
  if (aml_codec_speed_fix())
    m_amdv_wait_delay = -1;
}

void CRenderManager::ArmTestStall(const char* event)
{
  if (!VStallAt(event))
    return;
  // a stop already stalled in UnInit is not armed again
  int idle = 0;
  if (std::strcmp(event, "stop") == 0)
    m_testStallArmed.compare_exchange_strong(idle, 2);
  else
    m_testStallArmed = 2;
}

void CRenderManager::TestStall(const char* event, bool immediate)
{
  if (!VStallAt(event))
    return;
  int armed = 2;
  if (!immediate &&
      !m_testStallArmed.compare_exchange_strong(armed, std::strcmp(event, "stop") == 0 ? 3 : 0))
    return;
#if defined(HAS_LIBAMCODEC)
  const SVStall& stall = VStall();
  CLog::Log(LOGWARNING, "VCONFIGURE test stall {} {} ms on main at \"{}\" player={} file={}",
            stall.form, stall.ms, event, m_playerGen, m_fileGen.load());
  if (stall.form == "overlay")
  {
    m_overlays.ArmTestStall(stall.ms);
    return;
  }
  if (std::strcmp(event, "afterpublish") == 0 && TestForceSwap())
  {
    m_testForceSwap = true;
    CLog::Log(LOGWARNING, "VCONFIGURE test: V's next picture reconfigures");
  }
  if (stall.form == "statelock")
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    CMainHold hold("test stall");
    t_holdInjected = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(stall.ms));
    return;
  }
  if (stall.form == "gfxlock")
  {
    std::unique_lock<CCriticalSection> lock(CServiceBroker::GetWinSystem()->GetGfxContext());
    std::this_thread::sleep_for(std::chrono::milliseconds(stall.ms));
    return;
  }
  if (stall.form == "resource")
  {
    auto* winSystem = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem());
    if (!winSystem)
    {
      CLog::Log(LOGWARNING, "VCONFIGURE test stall resource: not the Amlogic windowing, skipped");
      return;
    }
    winSystem->RunUnderPlayerGuard(
        [&stall] { std::this_thread::sleep_for(std::chrono::milliseconds(stall.ms)); }, false);
    return;
  }
  if (stall.form == "settinglock")
  {
    // try_lock, in SetValue's order (writer, then value): a setting busy in another thread's
    // SetValue is skipped, never waited on (that thread's callbacks may wait for main)
    std::vector<std::unique_lock<CCriticalSection>> heldWrite;
    std::vector<std::unique_lock<CSharedSection>> held;
    int busy = 0;
    const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    for (const auto& section : settings->GetSettingsManager()->GetSections())
      for (const auto& category : section->GetCategories())
        for (const auto& group : category->GetGroups())
          for (const auto& setting : group->GetSettings())
          {
            std::unique_lock<CCriticalSection> write(setting->TestWriteSection(),
                                                     std::try_to_lock);
            if (!write.owns_lock())
            {
              ++busy;
              continue;
            }
            std::unique_lock<CSharedSection> lock(setting->TestExclusiveSection(),
                                                  std::try_to_lock);
            if (!lock.owns_lock())
            {
              ++busy;
              continue;
            }
            heldWrite.push_back(std::move(write));
            held.push_back(std::move(lock));
          }
    CLog::Log(LOGWARNING, "VCONFIGURE test stall settinglock: {} setting locks held, {} busy",
              held.size(), busy);
    std::this_thread::sleep_for(std::chrono::milliseconds(stall.ms));
    return;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(stall.ms));
#endif
}

void CRenderManager::PreInit()
{
#if defined(HAS_LIBAMCODEC)
  // the test switch is read before the file's first mode set (parkflip arms AMLUtils at the read)
  VStallAt("parkflip");
#endif
  BeginFile();
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    if (m_renderState != STATE_UNCONFIGURED)
      return;
  }

  if (!CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    m_initEvent.Reset();
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RENDERER_PREINIT);
    if (!m_initEvent.Wait(2000ms))
    {
      CLog::Log(LOGERROR, "{} - timed out waiting for renderer to preinit", __FUNCTION__);
    }
  }

  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    m_coordinatorStopped = false;
  }
  // The attach waits up to 150 ms for a vblank, and PreInit runs on OpenFile's caller (main for
  // a GUI play: I1). With V configuring (5.V2-4) nothing reads the attach before V's first
  // Configure, which attaches there (on V) as its retry already does after a failed attach here.
  if (!V24On())
    StartCoordinator();

  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  CMainHold hold("PreInit");

  if (!m_pRenderer)
  {
    // 5.V2-4: V uses the renderer under m_presentlock and m_datalock
    std::unique_lock<CRMTrackedSection> lock2(m_presentlock, std::defer_lock);
    std::unique_lock<CCriticalSection> lock3(m_datalock, std::defer_lock);
    if (V24On())
    {
      MAINCOUPLING_ACCESSOR("RM m_presentlock");
      lock2.lock();
      lock3.lock();
    }
    CreateRenderer();
  }

  // The debug info renderer's set-up (subtitle/libass adapter) takes 18 ms per
  // open and 111 ms at the first (G12B, design §16.15), here under m_statelock,
  // which the presentation coordinator's tick needs. On validated hardware it is
  // built when the debug info is first shown (Render, outside the lock) instead;
  // most sessions never show it.
  if (!aml_presentation_validated())
    m_debugRenderer.Initialize();

  m_composing = V24On();
  UpdateLatencyTweak("preinit");

  m_QueueSize   = 2;
  m_QueueSkip   = 0;
  m_presentstep = PRESENT_IDLE;
  m_bRenderGUI = true;
  ArmTestStall("start");

  m_initEvent.Set();
}

void CRenderManager::UnInit()
{
  // test (vconfigure_mainstall): the stop stalls main once, here or at its first pass after
  // the player's exit, whichever comes first
  if (CServiceBroker::GetAppMessenger()->IsProcessThread() && VStallAt("stop") &&
      m_testStallArmed.exchange(3) != 3)
    TestStall("stop", true);

  // no renderer, no phase: audio must not wait for one
  m_dvdClock.ClearVsyncAdjust(true);
#if defined(HAS_LIBAMCODEC)
  // GT-6: C keeps the knobs until it has written the stop regime
  DISPLAYSTATE::KnobStopOwed();
  // GT-4: G clears what it shows (item 11), with C still running
  GRAPHICSTICK::SetRoute(false, "stop");
#endif
  if (!CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    m_initEvent.Reset();
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RENDERER_UNINIT);
    if (!m_initEvent.Wait(2000ms))
    {
      CLog::Log(LOGERROR, "{} - timed out waiting for renderer to uninit", __FUNCTION__);
    }
  }

  // before the renderer goes: the coordinator releases frames through it
  StopCoordinator();
  m_decoderSideOnV = false;
  // presentation #4: C still in the step the stop found keeps its references until it notes
  // the detach (its tail's renderer copy must not be the last); main's next pass takes them
  if (!m_detachOwed)
    TakeCReferences();
  else
    DrainCLeftovers(false);

  // the GL teardown (and the overlays' settings save)
  const auto teardown =
      [this](std::shared_ptr<CBaseRenderer>& renderer,
             std::unique_ptr<KODI::RENDERING::CAPTURE::CCaptureBlit>& captureBlit)
  {
    // GT-7: on the route the GUI plane carries no graphics (G's stop submit clears its plane)
    const bool allOnPlane = m_overlays.AllOnPlane();
    m_overlays.UnInit();
    // UnInit empties the overlay render buffers but, unlike Flush(), does not
    // repaint - so a subtitle/menu on screen at stop lingers on the cached Amlogic
    // OSD front buffer until an unrelated redraw. Force one repaint (process thread
    // only, like Flush()) so the emptied overlay plane is re-composited at stop.
    if (!allOnPlane && CServiceBroker::GetAppMessenger()->IsProcessThread())
      OVERLAY::MarkDirty();
    m_debugRenderer.Dispose();
    m_debugRendererTried = false;

    captureBlit.reset();
    if (renderer)
      renderer->EndRenderSession();
  };

  // 5.V2-2: the locks cover the state only; the teardown runs after their release
  const bool v22 = V22On();
  const bool v24 = V24On();
  std::shared_ptr<CBaseRenderer> renderer;
  std::unique_ptr<KODI::RENDERING::CAPTURE::CCaptureBlit> captureBlit;
  StreamHdrType hdrType = StreamHdrType::HDR_TYPE_NONE;
  std::vector<std::shared_ptr<CBaseRenderer>> retire;
  STxLog txLog; // 5.E2-6: after the locks
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    // V uses the renderer under m_presentlock
    std::unique_lock<CRMTrackedSection> lock2(m_presentlock, std::defer_lock);
    if (v22 || v24)
      lock2.lock();
    CMainHold hold("UnInit", v22);
    m_presenterMode = false;
    if (v24)
    {
      // V's configure: its wait ends, its swap is refused
      m_closed = true;
#if defined(HAS_LIBAMCODEC)
      ClearTxGateLocked("close", txLog);
#endif
      m_presentevent.notifyAll();
      retire.swap(m_retire);
    }
#if defined(HAS_LIBAMCODEC)
    if (m_rmRetry)
    {
      m_rmRetry = false;
      m_resolutionInFlight = false;
      CLog::Log(LOGINFO, "OUTPUTDRIVE rm retry abandoned (uninit)");
    }
    // E211-9: an owed decision is the ended file's
    m_rmOwedAtReset = false;
    m_rmOwedResetPending = false;
    m_rmOwedCycles = 0;
    m_rmOwedToken = 0;
#endif

    if (v22)
    {
      renderer = std::move(m_pRenderer);
      captureBlit = std::move(m_captureBlit);
      m_presentVblanks = -1;
      TimingInputsWritten();
    }
    else
    {
      teardown(m_pRenderer, m_captureBlit);
      DeleteRenderer();
    }

    m_renderState = STATE_UNCONFIGURED;
    m_picture.Reset();
    m_pictureHdrType = m_picture.hdrType;
    m_pictureMultiplesLimit = 0.0f;
    m_bRenderGUI = false;
    if (!v22)
    {
      CServiceBroker::GetWinSystem()->GetGfxContext().SetHDRType(m_picture.hdrType);
      m_initEvent.Set();
      return;
    }
    hdrType = m_picture.hdrType;
  }

  teardown(renderer, captureBlit);
  if (renderer)
  {
    CLog::Log(LOGDEBUG, "{} - deleting renderer", __FUNCTION__);
    renderer.reset();
  }
  for (auto& old : retire)
  {
    old->EndRenderSession();
    old.reset();
  }
  CServiceBroker::GetWinSystem()->GetGfxContext().SetHDRType(hdrType);

  m_initEvent.Set();
}

bool CRenderManager::Flush(bool wait, bool saveBuffers, bool overlaysOnly)
{
  STxLog txLog; // 5.E2-6: after the locks
  // 5.V2-4: V writes the renderer under the RM locks
  if (V24On())
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    if (!m_pRenderer)
      return true;
  }
  else if (!m_pRenderer)
    return true;

  if (CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    CLog::Log(LOGDEBUG, "{} - flushing renderer", __FUNCTION__);

// fix deadlock on Windows only when is enabled 'Sync playback to display'
#ifndef TARGET_WINDOWS
    CSingleExit exitlock(CServiceBroker::GetWinSystem()->GetGfxContext());
#endif
    TestStall("flush");

    // the GL part (texture caches)
    const auto flushOverlays = [this]
    {
      // GT-7: on the route the flush reaches G and C as a floor; the GUI plane has no graphics
      const bool allOnPlane = m_overlays.AllOnPlane();
      m_overlays.Flush();
      m_debugRenderer.Flush();
      // Flushing the overlay buffers removes the composited subtitle/menu
      // bitmaps, but the Amlogic GUI keeps scanning out the cached OSD front
      // buffer until something dirties it - so a subtitle or menu overlay that
      // was on screen at a stop/flush lingers over the (now black or changed)
      // video until an unrelated redraw. Force one repaint so the emptied
      // overlay plane is re-composited and swapped. Safe: this branch runs on
      // the render/process thread (IsProcessThread guard above), the only
      // thread allowed to touch the dirty-region tracker.
      if (!allOnPlane)
        OVERLAY::MarkDirty();
    };

    // 5.V2-8: the presenter's queue and start picture are V's (V cancels its own start force in
    // stream order); a late clear here would cancel the next file's, and a late floor hide its
    // first overlays: the floor is the one P took at the post
    if (overlaysOnly)
    {
      {
        MAINCOUPLING_ACCESSOR("RM m_presentlock");
        std::unique_lock lock(m_presentlock);
        m_overlayFloor = std::max(m_overlayFloor, m_flushFloor);
      }
#if defined(HAS_LIBAMCODEC)
      GRAPHICSTICK::PostFloor(m_flushFloor, "main overlays-only flush");
#endif
      flushOverlays();
      m_flushEvent.Set();
      return true;
    }

    // 5.V2-2: the GL (and the renderer's own flush) runs on the pass's reference, with no RM
    // lock; the locks cover the queue and the start picture only
    const bool v22 = V22On();
    const bool v24 = V24On();
    bool kept = false;
    std::shared_ptr<CBaseRenderer> renderer;
    if (v22)
    {
      {
        MAINCOUPLING_ACCESSOR("RM m_statelock");
        std::unique_lock lock(m_statelock);
        CMainHold hold("Flush");
        renderer = m_pRenderer;
      }
      if (!renderer)
        return true;
      {
        MAINCOUPLING_ACCESSOR("RM m_presentlock");
        std::unique_lock lock(m_presentlock);
        m_overlayFloor = m_overlaySerial;
      }
#if defined(HAS_LIBAMCODEC)
      GRAPHICSTICK::PostFloor(m_overlayFloor, "main flush");
#endif
      flushOverlays();
      // 5.V2-4 (P5-88): one that drops its buffers would race V's AddVideoPicture: locked
      if (saveBuffers || !v24)
        kept = renderer->Flush(saveBuffers);
    }

    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock2(m_presentlock);
    std::unique_lock lock3(m_datalock);
    CMainHold hold("Flush", v22);
    // 5.V2-7: the flushed overlays stay gone from the pictures already queued, as from the buffers
    // (again here: a picture V queued during the overlay flush is as stale)
    m_overlayFloor = m_overlaySerial;
#if defined(HAS_LIBAMCODEC)
    GRAPHICSTICK::PostFloor(m_overlayFloor, "flush");
#endif

    if (m_pRenderer)
    {
      if (!v22)
      {
        flushOverlays();
        kept = m_pRenderer->Flush(saveBuffers);
      }
      else if (v24 && !saveBuffers)
        kept = m_pRenderer->Flush(saveBuffers);
      // 5.V2-4 (P5-88): V swapped in another renderer meanwhile; its swap reset the queue
      else if (v24 && m_pRenderer != renderer)
      {
        kept = true;
        CLog::Log(LOGINFO, "VCONFIGURE flush: the renderer changed meanwhile, queue kept");
      }

      if (!kept)
      {
        m_queued.clear();
        m_discard.clear();
        m_free.clear();
        m_presentsource = -1;
        m_renderSource = -1;
        m_presentsourcePast = -1;
        m_presentstep = PRESENT_IDLE;
        for (int i = 0; i < m_QueueSize; i++)
          m_free.push_back(i);
      }
#if defined(HAS_LIBAMCODEC)
      // 5.E2-6 (r1 M1, review L3): a flush whose queue is gone re-accepts the start picture
      if (!kept)
        TxReacceptLocked("flush", txLog);
#endif
      // a worker's start picture is gone with the queue
      if (m_forceGen >= 0)
      {
        CLog::Log(LOGINFO, "OUTDIAG flush cleared the start picture gen {}", m_forceGen);
        m_forceNext = false;
        m_forceGen = -1;
      }
      NotifyWorker();

      m_flushEvent.Set();
    }
  }
  else
  {
    m_flushEvent.Reset();
    ArmTestStall("flush");
    if (V28On() && m_presenterMode)
    {
      {
        MAINCOUPLING_ACCESSOR("RM m_presentlock");
        std::unique_lock lock(m_presentlock);
        m_flushFloor = m_overlaySerial;
      }
#if defined(HAS_LIBAMCODEC)
      // M2: G and C drop at P's post, not when main gets to the flush
      GRAPHICSTICK::PostFloor(m_flushFloor, "P's overlays-only post");
#endif
      CLog::Log(LOGINFO, "VCONFIGURE flush: overlays only, the start picture kept");
      CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RENDERER_FLUSH, 1);
    }
    else
      CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RENDERER_FLUSH);
    if (wait)
    {
      if (!m_flushEvent.Wait(1000ms))
      {
        CLog::Log(LOGERROR, "{} - timed out waiting for renderer to flush", __FUNCTION__);
        return false;
      }
      else
        return true;
    }
  }
  return true;
}

void CRenderManager::CreateRenderer()
{
  if (!m_pRenderer)
  {
    CVideoBuffer *buffer = nullptr;
    if (m_pConfigPicture)
      buffer = m_pConfigPicture->videoBuffer;

    auto renderers = VIDEOPLAYER::CRendererFactory::GetRenderers();
    for (auto &id : renderers)
    {
      if (id == "default")
        continue;

      m_pRenderer.reset(VIDEOPLAYER::CRendererFactory::CreateRenderer(id, buffer));
      if (m_pRenderer)
        break;
    }
    if (!m_pRenderer)
      m_pRenderer.reset(VIDEOPLAYER::CRendererFactory::CreateRenderer("default", buffer));
    m_presentVblanks = m_pRenderer ? m_pRenderer->PresentVblanks() : -1;
    TimingInputsWritten();
  }
}

void CRenderManager::DeleteRenderer()
{
  if (m_pRenderer)
  {
    CLog::Log(LOGDEBUG, "{} - deleting renderer", __FUNCTION__);

    m_pRenderer.reset();
    m_presentVblanks = -1;
    TimingInputsWritten();
  }
}

void CRenderManager::ServiceVideoCaptures(CBaseRenderer& renderer)
{
  using namespace KODI::RENDERING::CAPTURE;

  const auto captureService = CServiceBroker::GetCaptureService();
  if (!captureService)
    return;

  const auto requests = captureService->TakeActive(CaptureContent::VIDEO);
  if (requests.empty())
    return;

  // the renderer does not draw video into the framebuffer, so the copy-back
  // below would capture the GUI (if any) instead of the video; fail the request
  if (renderer.VideoBypassesFramebuffer())
  {
    for (const auto& request : requests)
    {
      CaptureResult result;
      if (renderer.CaptureVideoFrame(request->spec, result))
        captureService->Complete(request, std::move(result));
      else
        captureService->Fail(request);
    }
    return;
  }

  CRect src;
  CRect dst;
  CRect view;
  RendererVideoRect(renderer, src, dst, view);

  // zoom modes push destRect past the output; the copy is clamped to the
  // visible region, so native-size targets must be sized from it too
  const CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  CRect visible{dst};
  visible.Intersect(
      CRect(0.0f, 0.0f, static_cast<float>(gfx.GetWidth()), static_cast<float>(gfx.GetHeight())));

  if (!m_captureBlit)
    m_captureBlit = std::make_unique<CCaptureBlit>();

  for (const auto& request : requests)
  {
    const unsigned int width =
        request->spec.width ? request->spec.width : static_cast<unsigned int>(visible.Width());
    const unsigned int height =
        request->spec.height ? request->spec.height : static_cast<unsigned int>(visible.Height());

    CaptureResult result;
    if (m_captureBlit->Blit(visible, width, height, request->spec.format) &&
        m_captureBlit->Read(result))
    {
      result.color = GetOutputColorMetadata(*CServiceBroker::GetWinSystem());
      // the presented PQ is the content's during passthrough, so carry its
      // mastering metadata verbatim: the source peak an SDR tonemap needs.
      // NOTE: m_picture, not m_pConfigPicture, which Configure() has already
      // reset by the time this frame reaches CONFIGURED.
      // 5.V2-4: V writes m_picture under m_statelock
      std::unique_lock<CRMTrackedSection> lock(m_statelock, std::defer_lock);
      if (V24On())
      {
        MAINCOUPLING_ACCESSOR("RM m_statelock");
        lock.lock();
      }
      result.hasDisplayMetadata = m_picture.hasDisplayMetadata;
      result.displayMetadata = m_picture.displayMetadata;
      result.hasLightMetadata = m_picture.hasLightMetadata;
      result.lightMetadata = m_picture.lightMetadata;
      if (lock.owns_lock())
        lock.unlock();
      result.content = CaptureContent::VIDEO; // this tap delivers video-only
      captureService->Complete(request, std::move(result));
    }
    else
      captureService->Fail(request);
  }
}

void CRenderManager::SetViewMode(int iViewMode)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  CMainHold hold("SetViewMode");
  if (m_pRenderer)
  {
    RecordViewMode(iViewMode, m_pRenderer->GetVideoSettings(), "SetViewMode");
    m_pRenderer->SetViewMode(iViewMode);
  }
  DecoderSettingsChanged();
  m_playerPort->VideoParamsChange();
}

// No picture presented: a disc screen with no playlist behind it, or the gap
// between a new video's Configure() and its first frame. A real player shows
// the disc's graphics over black here, so draw the presentation-time
// composition over the full screen (the fullscreen window has already cleared
// to black). Nothing else in the video path applies without a picture.
void CRenderManager::RenderWithoutPicture(bool gui, bool configured)
{
  CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
  auto& gfx = winSystem->GetGfxContext();

  // the fullscreen video window owns this; a GUI video control (a skin's
  // preview) must not get the disc's full-screen graphics
  if (!gfx.IsFullScreenVideo())
    return;

  CRect view(0, 0, static_cast<float>(gfx.GetWidth()), static_cast<float>(gfx.GetHeight()));

  if (!gui)
  {
#if defined(HAS_LIBAMCODEC)
    if (configured && CPresentationCoordinator::UntimedLog() && !winSystem->HdrGraphicsOnPlane())
      NoteUntimedOnGui(-1);
#endif
    if (configured && winSystem->HdrGraphicsOnPlane())
    {
      PresentHdrGraphics(-1, view, view, view);
      winSystem->EndHdrOverlayRender(false);
    }
    // the HDR composite only exists once a renderer is configured
    else if (configured && !GraphicsWithheld() && m_overlays.HasHDROverlays(-1))
    {
      m_overlays.SetVideoRect(view, view, view);
      const bool offscreen = winSystem->BeginHdrOverlayRender();
      m_overlays.RenderHDROverlays(-1);
      if (offscreen)
        winSystem->EndHdrOverlayRender(true);
    }
    else if (configured)
    {
      // nothing HDR this frame: the composite must not keep sampling the
      // last one (as the picture path does)
      winSystem->EndHdrOverlayRender(false);
    }
    return;
  }

  // GT-7: on the route the untimed composition is G's; main has nothing to draw
  if (GraphicsWithheld() || m_overlays.AllOnPlane())
    return;
  m_overlays.SetVideoRect(view, view, view);
  // no picture: the untimed composition only
  m_overlays.Render(-1);
}

// The session's first output mode is still being decided: a real player sends
// nothing before the mode is set, graphics included (a BD-J resume prompt drawn
// ahead of the first picture showed in the GUI's mode, then again after the
// switch). Bounded like the held start, in case the decision never runs.
bool CRenderManager::GraphicsWithheld()
{
  if (!CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenVideo())
    return false;
  return GraphicsWithheldFullScreen(false);
}

bool CRenderManager::GraphicsWithheldFullScreen(bool stateLocked, int64_t landingNs)
{
#if defined(HAS_LIBAMCODEC)
  // 5.E2-8a (D3): an engaged start's graphics, from OPEN
  if (aml_transaction_on() && m_txStartHeld)
  {
    const int64_t since = m_txStartHeldSince.load();
    // code review N1: the lost time is not counted, up to the frame the display is back
    if (since != 0 && m_displayLost)
      m_txStartHeldSince = std::chrono::steady_clock::now().time_since_epoch().count();
    if (since == 0 || m_displayLost ||
        std::chrono::steady_clock::now().time_since_epoch().count() - since <
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(13s).count())
      return true;
    if (!m_txStartHeldBoundLogged.exchange(true))
      CLog::Log(LOGERROR, "TXHOLD graphics bound: withheld for over 13 s, graphics shown");
  }
#endif
  // a held start shows its first picture still: the graphics come with the
  // moving picture, as the sound does (design 13.ab)
  if (m_startHeld)
    return true;
#if defined(HAS_LIBAMCODEC)
  // 5.E2-9b D3 (E28B-1): an engaged start's overlays from START to T0 - G-X1; stored before the
  // holds above clear, so a pass that sees them clear sees T0
  if (aml_transaction_on())
  {
    const int64_t fromNs = m_txGraphicsFromNs.load(std::memory_order_acquire);
    const int64_t atNs = landingNs ? landingNs
                                   : std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count();
    if (fromNs != 0 && atNs < fromNs)
      return true;
  }
#endif
  // 5.E3: false on a P-decided open: the shut (TxShutMain) keeps the trigger down to START, and
  // the adopt answer that opens CN sets m_sessionModeDecided. Kept for legacy, exits and 5.G.
  // 5.G-6: on P's path session the trigger is a hand-back's only (TxMidHandBack), so the clause
  // is reached there by a hand-back while m_sessionModeDecided is unset (its start counted
  // nothing). Kept for it, legacy and midplaytx_off
  if (!m_bTriggerUpdateResolution || m_sessionModeDecided)
    return false;
  // only a configured video start: a BD-J screen with no playlist behind it
  // has no mode to wait for (a fullscreen toggle also raises the trigger)
  if (stateLocked)
    return m_renderState == STATE_CONFIGURED &&
           std::chrono::steady_clock::now() - m_videostarted < std::chrono::seconds(12);
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  return m_renderState == STATE_CONFIGURED &&
         std::chrono::steady_clock::now() - m_videostarted < std::chrono::seconds(12);
}

void CRenderManager::PresentHdrGraphics(int idx,
                                        const CRect& source,
                                        const CRect& dest,
                                        const CRect& view)
{
  CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
  SHdrGraphics graphics;
  const bool timed = !GraphicsWithheld() && m_overlays.CollectHDROverlays(idx, graphics.images);
  graphics.source = source;
  graphics.dest = dest;
  graphics.view = view;
  graphics.width = static_cast<float>(winSystem->GetGfxContext().GetWidth());
  graphics.height = static_cast<float>(winSystem->GetGfxContext().GetHeight());
  graphics.pts = idx >= 0 && timed ? (m_pin.onPath ? m_pin.pts : m_Queue[idx].pts) : DVD_NOPTS_VALUE;
#if defined(HAS_LIBAMCODEC)
  if (CPresentationCoordinator::UntimedLog())
    NoteUntimedPost(graphics.images, !graphics.images.empty() && !timed, &graphics.untimed);
#endif
  winSystem->PresentHdrGraphics(graphics);
}

#if defined(HAS_LIBAMCODEC)
void CRenderManager::NoteUntimedPost(const std::vector<std::shared_ptr<CDVDOverlay>>& images,
                                     bool untimed,
                                     std::vector<SUntimedPost>* toPlane)
{
  std::vector<const CDVDOverlay*> ids;
  for (const auto& image : images)
    ids.push_back(image.get());
  // GT-1 r1 N2: the window system took the set off the plane on its own (a frame without the
  // video pass); the same set shown again is a new post, logged what=carried
  const uint64_t selfClears = CServiceBroker::GetWinSystem()->HdrGraphicsSelfClears();
  if (selfClears != m_untimedSelfClears)
  {
    m_untimedSelfClears = selfClears;
    if (!m_untimedLast.empty() && toPlane)
    {
      m_untimedLast.clear();
      m_untimedCarried = true;
    }
  }
  if (ids == m_untimedLast)
    return;
  const bool wasUntimed = m_untimedLastUntimed;
  m_untimedLast = std::move(ids);
  m_untimedLastUntimed = untimed;
  // a change of timed content alone is not this metric's
  if (!untimed && !wasUntimed)
    return;
  SUntimedPost post;
  post.u = ++m_untimedU;
  post.postNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
  post.route = toPlane ? 'C' : 'B';
  post.cleared = !untimed;
  post.carried = std::exchange(m_untimedCarried, false) && !post.cleared;
  if (toPlane)
    toPlane->push_back(post);
  else if (CPresentationCoordinator* coordinator = CPresentationCoordinator::Get())
    coordinator->NoteUntimed(CPresentationCoordinator::PLANE_UI, {post});
}

void CRenderManager::NoteUntimedOnGui(int idx)
{
  // route B only exists under the HDR composite
  if (!CServiceBroker::GetWinSystem()->IsHdrComposite())
    return;
  std::vector<std::shared_ptr<CDVDOverlay>> images;
  bool untimed = false;
  if (!GraphicsWithheld())
    untimed = !m_overlays.CollectHDROverlays(idx, images);
  NoteUntimedPost(images, untimed, nullptr);
}
#endif

void CRenderManager::Render(bool clear, DWORD flags, DWORD alpha, bool gui)
{
  CSingleExit exitLock(CServiceBroker::GetWinSystem()->GetGfxContext());

  int source;
  {
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock(m_presentlock);
    // with the coordinator: the source FrameMove pinned
    source = m_presenterMode && m_presentsource != -1 ? m_renderSource : m_presentsource;
  }

  std::shared_ptr<CBaseRenderer> renderer;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    CMainHold hold("Render state");
    if (source == -1 || (m_renderState != STATE_CONFIGURED) || m_rgen != m_appliedRgen)
    {
      const bool configured = m_renderState == STATE_CONFIGURED;
      const bool unapplied = source != -1 && configured && m_rgen != m_appliedRgen;
      hold.End();
      lock.unlock();
      if (unapplied)
        LogPinRefused("Render refused");
      RenderWithoutPicture(gui, configured);
      return;
    }
    renderer = m_pRenderer;
#if defined(HAS_LIBAMCODEC)
    // 5.V3-4 (D6, D7): C writes VD1; this pass draws with C's rects, of this rgen
    m_videoRectOnC = false;
    if (V34On())
    {
      if (auto* aml = dynamic_cast<CRendererAML*>(renderer.get()))
      {
        const bool onC = GeometryTickSession();
        aml->SetGeometryOnCMain(onC, m_viewModeRequest.gen);
        CRect src, dst, view;
        unsigned int rgen = 0;
        if (onC && (!aml->VideoGeometryFromC(src, dst, view, rgen) || rgen != m_rgen))
        {
          if (m_rgenMismatch++ % 100 == 0)
            CLog::Log(LOGINFO, "GEOMDIAG rgen mismatch: C's rects not of rgen {} ({} passes)",
                      m_rgen, m_rgenMismatch);
          hold.End();
          lock.unlock();
          RenderWithoutPicture(gui, true);
          return;
        }
        m_videoRectOnC = onC;
      }
    }
#endif
  }

  if (!gui && renderer->IsGuiLayer())
    return;

  bool presented = false;
  if (!gui || renderer->IsGuiLayer())
  {
    const EPRESENTMETHOD method =
        m_pin.onPath ? m_pin.presentmethod : m_Queue[source].presentmethod;

    if (method == PRESENT_METHOD_BOB)
      PresentFields(*renderer, clear, flags, alpha);
    else if (method == PRESENT_METHOD_BLEND)
      PresentBlend(*renderer, clear, flags, alpha);
    else
      PresentSingle(*renderer, clear, flags, alpha);

    presented = true;
#if defined(HAS_LIBAMCODEC)
    // 5.V3-3's check; with V3-4 on, C writes (shadow B only with geometrytick_skip V3-4)
    if (aml_geometrytick_hooks().shadow && aml_geometrytick_inputs_on() && !V34On())
    {
      if (auto* aml = dynamic_cast<CRendererAML*>(renderer.get()))
        aml->ShadowB(m_fullScreenRequest.load(std::memory_order_acquire));
    }
#endif
  }

  // the just-presented region is video-only: OSD, GUI and subtitles come later
  if (presented)
    ServiceVideoCaptures(*renderer);

  if (presented && !gui)
  {
    CRect src, dst, view;
    RendererVideoRect(*renderer, src, dst, view);
    m_overlays.SetVideoRect(src, dst, view);

    // Off-screen when the platform composites them (see BeginHdrOverlayRender),
    // straight onto the back buffer otherwise.
    CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
#if defined(HAS_LIBAMCODEC)
    if (CPresentationCoordinator::UntimedLog() && !winSystem->HdrGraphicsOnPlane())
      NoteUntimedOnGui(source);
#endif
    if (winSystem->HdrGraphicsOnPlane())
    {
      PresentHdrGraphics(source, src, dst, view);
      winSystem->EndHdrOverlayRender(false);
    }
    else if (!GraphicsWithheld() && m_overlays.HasHDROverlays(source))
    {
      const bool offscreen = winSystem->BeginHdrOverlayRender();
      m_overlays.RenderHDROverlays(source);
      if (offscreen)
        winSystem->EndHdrOverlayRender(true);
    }
    else
      winSystem->EndHdrOverlayRender(false);
  }

  // Under the HDR GUI composite the video pass draws onto the PQ back buffer that
  // the GUI is composited over, so only HDR overlays belong there; the GUI pass
  // still renders the debug overlay into the FBO.
  if (gui || (m_renderDebug && !CServiceBroker::GetWinSystem()->IsHdrComposite()))
  {
    if (!renderer->IsGuiLayer())
      renderer->Update();

    CRect src, dst, view;
    RendererVideoRect(*renderer, src, dst, view);
    m_overlays.SetVideoRect(src, dst, view);
    // GT-7: on the route main draws no graphics and its L5 half reads false (C sets the
    // plane's half at the commit)
    const bool allOnPlane = m_overlays.AllOnPlane();
    const bool withheld = GraphicsWithheld();
    if (!withheld && !allOnPlane)
      m_overlays.Render(source);

    // DV L5 "osdst": report whether a subtitle/overlay is actually painted this
    // frame - per-frame accurate (forced subs + in-window regular subs only, NOT
    // mere track enablement), so the DV L5 path un-masks the letterbox bars only
    // while text is really on screen. See CBitstreamConverter::processDoviRpu.
    const bool visible = !withheld && !allOnPlane && m_overlays.HasVisibleOverlay(source);
    aml_dv_set_subtitles_visible(visible);
    // each change, at the drawn picture's pts
    if (visible != m_overlayVisible)
    {
      m_overlayVisible = visible;
      CLog::Log(LOGINFO, "OUTDIAG overlay visible {} pts {:.3f}", visible,
                source >= 0 ? (m_pin.onPath ? m_pin.pts : m_Queue[source].pts) / DVD_TIME_BASE
                            : -1.0);
    }

    if (m_renderDebug)
    {
      if (!m_debugRendererTried) // built on first show (see PreInit)
      {
        m_debugRendererTried = true;
        m_debugRenderer.Initialize();
      }
      if (m_renderDebugVideo)
      {
        DEBUG_INFO_VIDEO video = renderer->GetDebugInfo(source);
        DEBUG_INFO_RENDER render = CServiceBroker::GetWinSystem()->GetDebugInfo();

        m_debugRenderer.SetInfo(video, render);
      }
      else
      {
        DEBUG_INFO_PLAYER info;

        m_playerPort->GetDebugInfo(info.audio, info.video, info.player);

        double refreshrate, clockspeed;
        int missedvblanks;
        info.vsync = StringUtils::Format("VSyncOff: {:.1f} latency: {:.3f}  ",
                                         m_clockSync.m_syncOffset / 1000,
                                         DVD_TIME_TO_MSEC(m_displayLatency) / 1000.0f);
        if (m_dvdClock.GetClockInfo(missedvblanks, clockspeed, refreshrate))
        {
          info.vsync += StringUtils::Format("VSync: refresh:{:.3f} missed:{} speed:{:.3f}%",
                                            refreshrate, missedvblanks, clockspeed * 100);
        }

        m_debugRenderer.SetInfo(info);
      }

      m_debugRenderer.Render(src, dst, view);

      m_debugTimer.Set(1000ms);
      m_renderedDebugOverlay = true;
    }
  }

  // the coordinator advances the step when it releases the frames
  if (m_presenterMode)
    return;

  const SPresent& m = m_Queue[source];

  {
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock(m_presentlock);
    CMainHold hold("Render step");

    if (m_presentstep == PRESENT_FRAME)
    {
      if (m.presentmethod == PRESENT_METHOD_BOB)
        m_presentstep = PRESENT_FRAME2;
      else
        m_presentstep = PRESENT_IDLE;
    }
    else if (m_presentstep == PRESENT_FRAME2)
      m_presentstep = PRESENT_IDLE;

    if (m_presentstep == PRESENT_IDLE)
    {
      if (!m_queued.empty())
        m_presentstep = PRESENT_READY;
    }

    m_presentevent.notifyAll();
  }
}

bool CRenderManager::IsGuiLayer()
{
#if defined(HAS_LIBAMCODEC)
  // 5.V1-7 (MC-25): the overlay renderer's lock is not taken inside m_statelock, which the
  // coordinator takes every tick
  if (aml_displaystate_on())
  {
    int index;
    {
      MAINCOUPLING_ACCESSOR("RM m_statelock");
      std::unique_lock lock(m_statelock);
      CMainHold hold("IsGuiLayer");

      if (!m_pRenderer)
        return false;

      index = (m_presentsource != -1) ? m_presentsource : 0;
      if ((m_pRenderer->IsGuiLayer() && IsPresenting()) || m_renderedDebugOverlay)
        return true;

      if (m_renderDebug && m_debugTimer.IsTimePast())
        return true;
    }
    // GT-4: the timed overlays are G's; the read would only take the overlay lock (m1)
    return !GRAPHICSTICK::RouteOn() && m_overlays.HasVisibleOverlay(index);
  }
#endif
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    CMainHold hold("IsGuiLayer");

    if (!m_pRenderer)
      return false;

    int index = (m_presentsource != -1) ? m_presentsource : 0;
    if ((m_pRenderer->IsGuiLayer() && IsPresenting()) || m_renderedDebugOverlay ||
        m_overlays.HasVisibleOverlay(index))
      return true;

    if (m_renderDebug && m_debugTimer.IsTimePast())
      return true;
  }
  return false;
}

/* simple present method */
EFIELDSYNC CRenderManager::PinnedField() const
{
  return m_pin.onPath ? m_pin.presentfield : m_Queue[m_presentsource].presentfield;
}

void CRenderManager::PresentSingle(CBaseRenderer& renderer, bool clear, DWORD flags, DWORD alpha)
{
  const EFIELDSYNC field = PinnedField();

  if (field == FS_BOT)
    renderer.RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT, alpha);
  else if (field == FS_TOP)
    renderer.RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP, alpha);
  else
    renderer.RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags, alpha);
}

/* new simpler method of handling interlaced material, *
 * we just render the two fields right after each other */
void CRenderManager::PresentFields(CBaseRenderer& renderer, bool clear, DWORD flags, DWORD alpha)
{
  const EFIELDSYNC field = PinnedField();

  if(m_presentstep == PRESENT_FRAME)
  {
    if (field == FS_BOT)
      renderer.RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT | RENDER_FLAG_FIELD0, alpha);
    else
      renderer.RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP | RENDER_FLAG_FIELD0, alpha);
  }
  else
  {
    if (field == FS_TOP)
      renderer.RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT | RENDER_FLAG_FIELD1, alpha);
    else
      renderer.RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP | RENDER_FLAG_FIELD1, alpha);
  }
}

void CRenderManager::PresentBlend(CBaseRenderer& renderer, bool clear, DWORD flags, DWORD alpha)
{
  const EFIELDSYNC field = PinnedField();

  if (field == FS_BOT)
  {
    renderer.RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT | RENDER_FLAG_NOOSD, alpha);
    renderer.RenderUpdate(m_presentsource, m_presentsourcePast, false, flags | RENDER_FLAG_TOP, alpha / 2);
  }
  else
  {
    renderer.RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP | RENDER_FLAG_NOOSD, alpha);
    renderer.RenderUpdate(m_presentsource, m_presentsourcePast, false, flags | RENDER_FLAG_BOT, alpha / 2);
  }
}

void CRenderManager::UpdateLatencyTweak(const char* site, RESOLUTION target)
{
  const auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  const RESOLUTION_INFO res = target != RES_INVALID ? gfx.GetResInfo(target) : gfx.GetResInfo();
  float fps = target != RES_INVALID ? res.fRefreshRate : gfx.GetFPS();
  bool isHDREnabled = CServiceBroker::GetWinSystem()->GetOSHDRStatus() == HDR_STATUS::HDR_ON;

  float refresh = fps;
  if ((target != RES_INVALID ? target : gfx.GetVideoResolution()) == RES_WINDOW)
    refresh = 0; // No idea about refresh rate when windowed, just get the default latency
  int height = res.iScreenHeight;
#if defined(HAS_LIBAMCODEC)
  if (target == RES_INVALID && aml_displaystate_on())
    DISPLAYSTATE::ShadowMainWindowed("windowed@latency-tweak", res,
                                     gfx.GetVideoResolution() == RES_WINDOW);
  // 5.B2-3: the committed mode's tweak; the pre-set latch keeps its target
  DISPLAYSTATE::ModeTiming committed;
  if (target == RES_INVALID && m_commitTiming &&
      DISPLAYSTATE::CommittedTiming(committed, "mode@latency-tweak") && !committed.todaysTweak)
  {
    refresh = committed.windowed ? 0.0f : committed.fps;
    height = committed.screenHeight;
    isHDREnabled = DISPLAYSTATE::HdrDisplay(isHDREnabled);
  }
#endif
  const bool isHDRUsed = isHDREnabled && (m_pictureHdrType != StreamHdrType::HDR_TYPE_NONE);
  m_latencyTweak = static_cast<double>(
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->GetLatencyTweak(
          refresh, isHDRUsed, height));

  // 5.V2-4b: composing, main's value is the shadow's only
  if (!m_composing)
  {
    m_latencyTweakMs = m_latencyTweak;
    TimingInputsWritten();
  }

  CLog::Log(LOGDEBUG, "CRenderManager::UpdateLatencyTweak - got latency tweak of {:.1f}ms with a refresh rate of {:.3f}Hz and resolution of {:d}, HDR used: {}",
    m_latencyTweak, refresh, height, isHDRUsed);
  SComposedTiming today;
  today.refresh = refresh;
  today.height = height;
  today.hdrUsed = isHDRUsed;
  today.tweakMs = m_latencyTweak;
  ShadowTiming(site, today, false, m_tweakToAudio);
  PublishDisplayTiming(site);
}

void CRenderManager::SetLatencyTweakToAudio(bool toAudio)
{
  m_tweakToAudio = toAudio;
  TimingInputsWritten();
}

double CRenderManager::GetLatencyTweak() const
{
#if defined(HAS_LIBAMCODEC)
  // 5.V2-4b: each reader composes it from the published inputs
  if (m_composing)
    return ComposeNow().tweakMs;
#endif
  return m_latencyTweakMs;
}

bool CRenderManager::ComposesTiming()
{
  return V24On();
}

void CRenderManager::WriteTimingFacts(StreamHdrType hdrType, int vblanks)
{
  const uint64_t gen = (m_timingFacts.load() >> 32) + 1;
  m_timingFacts = gen << 32 | static_cast<uint64_t>(static_cast<uint16_t>(hdrType)) << 16 |
                  static_cast<uint16_t>(vblanks + 1);
}

CRenderManager::STimingFacts CRenderManager::ReadTimingFacts() const
{
  const uint64_t word = m_timingFacts.load();
  STimingFacts facts;
  facts.hdrType = static_cast<StreamHdrType>((word >> 16) & 0xffff);
  facts.vblanks = static_cast<int>(word & 0xffff) - 1;
  facts.gen = static_cast<uint32_t>(word >> 32);
  return facts;
}

void CRenderManager::PublishDisplayTiming(const char* site)
{
#if defined(HAS_LIBAMCODEC)
  if (aml_displaystate_on())
  {
    // the counters before any input: a write after them bumps them again
    const uint64_t commitCount = DISPLAYSTATE::CommitCount();
    const uint64_t inputsGen = aml_timing_inputs_gen();
    const unsigned int epoch = aml_presenter_epoch();
    const auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
    const float gcFps = gfx.GetFPS();
    DISPLAYSTATE::ModeTiming committed;
    const float fps = m_commitTiming && DISPLAYSTATE::CommittedTiming(committed, "fps@publish")
                          ? committed.fps
                          : gcFps;
    const int vblanks = m_presentVblanks;
    const double display = vblanks >= 0 && fps > 0.0f
                               ? vblanks * 1000.0 / static_cast<double>(fps)
                               : static_cast<double>(gfx.GetDisplayLatency());
    const bool toAudio = m_tweakToAudio;
    const double latencyMs = (toAudio ? 0.0 : m_latencyTweak) + display;
    // 5.V2-4b: composing, the coordinator stores the timing; main's is the shadow's only
    if (!m_composing)
    {
      m_timingFps = fps;
      m_timingLatencyMs = latencyMs;
      WriteTimingSnapshot(fps, latencyMs, inputsGen, commitCount);
      m_timingEpoch = epoch;
    }
    DISPLAYSTATE::ShadowMainMode("fps@publish", "height@publish", gfx.GetResInfo(), gcFps);
    SComposedTiming today;
    today.height = -1;
    today.tweakMs = m_latencyTweak;
    today.fps = fps;
    today.latencyMs = latencyMs;
    ShadowTiming(site, today, true, toAudio);
    return;
  }
#endif
  // the epoch first: values read after a display transaction started carry
  // the old epoch, which the coordinator refuses
  const unsigned int epoch = aml_presenter_epoch();
  const auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  m_timingFps = gfx.GetFPS();
  // a renderer whose plane fixes the release-to-display vblanks knows its
  // latency; the window system's figure assumes GL buffering
  const int vblanks = m_presentVblanks;
  const double display = vblanks >= 0 && m_timingFps > 0.0f
                             ? vblanks * 1000.0 / static_cast<double>(m_timingFps)
                             : static_cast<double>(gfx.GetDisplayLatency());
  m_timingLatencyMs = (m_tweakToAudio ? 0.0 : m_latencyTweak) + display;
  m_timingEpoch = epoch;
}

void CRenderManager::WriteTimingSnapshot(float fps,
                                         double latencyMs,
                                         uint64_t inputsGen,
                                         uint64_t commitCount)
{
  std::unique_lock lock(m_timingSnapshot.writeLock);
  auto& s = m_timingSnapshot;
  s.seq.store(++s.writerSeq, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  s.fps.store(fps, std::memory_order_relaxed);
  s.latencyMs.store(latencyMs, std::memory_order_relaxed);
  s.inputsGen.store(inputsGen, std::memory_order_relaxed);
  s.commitCount.store(commitCount, std::memory_order_relaxed);
  s.seq.store(++s.writerSeq, std::memory_order_release);
}

bool CRenderManager::ReadTimingSnapshot(STickTiming& timing,
                                        uint64_t& inputsGen,
                                        uint64_t& commitCount) const
{
  const auto& s = m_timingSnapshot;
  const uint32_t seq0 = s.seq.load(std::memory_order_acquire);
  timing.fps = s.fps.load(std::memory_order_relaxed);
  timing.latencyMs = s.latencyMs.load(std::memory_order_relaxed);
  inputsGen = s.inputsGen.load(std::memory_order_relaxed);
  commitCount = s.commitCount.load(std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_acquire);
  return !(seq0 & 1) && seq0 == s.seq.load(std::memory_order_relaxed);
}

#if defined(HAS_LIBAMCODEC)
bool CRenderManager::ComposeCommitTiming(STickTiming& timing, uint64_t& inputsGen) const
{
  // as PublishDisplayTiming: the counter first, the latched tweak, the committed fps
  inputsGen = aml_timing_inputs_gen();
  DISPLAYSTATE::ModeTiming committed;
  const int vblanks = m_presentVblanks;
  // with the tweak on the video (realtime input) the latched one is the old mode's until main's
  // after-set latch: wait for main, as off does
  if (!m_tweakToAudio || vblanks < 0 || !DISPLAYSTATE::CommittedTiming(committed))
    return false;
  timing.fps = committed.fps;
  timing.latencyMs = vblanks * 1000.0 / static_cast<double>(committed.fps);
  return true;
}

CRenderManager::SComposedTiming CRenderManager::ComposeTiming(
    const DISPLAYSTATE::DisplayState* state, StreamHdrType hdrType, int vblanks, bool tweakToAudio)
{
  SComposedTiming t;
  bool hdrDisplay = false;
  if (state)
  {
    // a seed with no mode keeps 60 fps and height 0
    t.fps = state->fps;
    t.refresh = state->windowed ? 0.0f : (state->fracHeld ? state->requestedFps : state->fps);
    t.height = state->screenHeight;
    const CHDRCapabilities& c = state->hdrCaps;
    hdrDisplay = c.SupportsHDR10() || c.SupportsHDR10Plus() || c.SupportsHLG() ||
                 c.SupportsDolbyVision() != DolbyVisionFormat::DOLBYVISION_TYPE_NONE;
  }
  t.hdrUsed = hdrDisplay && hdrType != StreamHdrType::HDR_TYPE_NONE;
  t.tweakMs = static_cast<double>(
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->GetLatencyTweak(
          t.refresh, t.hdrUsed, t.height));
  // before a configured renderer: the AML renderer's
  const int presentVblanks = vblanks >= 0 ? vblanks : AML_VD1_PRESENT_VBLANKS;
  t.latencyMs =
      (tweakToAudio ? 0.0 : t.tweakMs) + presentVblanks * 1000.0 / static_cast<double>(t.fps);
  return t;
}

CRenderManager::SComposedTiming CRenderManager::ComposeNow() const
{
  const STimingFacts facts = ReadTimingFacts();
  const auto state = DISPLAYSTATE::Get();
  return ComposeTiming(state.get(), facts.hdrType, facts.vblanks, m_tweakToAudio);
}
#endif

void CRenderManager::ShadowTiming(const char* site,
                                  const SComposedTiming& today,
                                  bool latency,
                                  bool toAudio)
{
#if defined(HAS_LIBAMCODEC)
  if (!aml_displaystate_on())
    return;
  const auto state = DISPLAYSTATE::Get();
  SShadowKey key;
  key.site = site;
  key.today = today;
  key.stateEpoch = state ? state->epoch : 0;
  key.restored = DISPLAYSTATE::Restored();
  key.hdrType = m_pictureHdrType;
  key.vblanks = m_presentVblanks;
  key.toAudio = toAudio;
  key.video = ComposeTiming(state.get(), key.hdrType, key.vblanks, key.toAudio);
  const SComposedTiming& video = key.video;
  const auto same = [](double a, double b) { return std::abs(a - b) < 0.001; };
  bool equal = same(video.tweakMs, today.tweakMs);
  // main's latency without a renderer's vblanks is GC's display latency: not compared
  if (latency)
    equal = equal && video.fps == today.fps &&
            (key.vblanks < 0 || same(video.latencyMs, today.latencyMs));
  // pre-set: main composes the target mode, the published state is still the current one
  const bool target = std::strcmp(site, "pre-set") == 0;
  auto count = std::find_if(m_vtimingCounts.begin(), m_vtimingCounts.end(),
                            [&](const SShadowCount& c) { return std::strcmp(c.site, site) == 0; });
  if (count == m_vtimingCounts.end())
    count = m_vtimingCounts.insert(m_vtimingCounts.end(), SShadowCount{site});
  ++(target ? count->target : (equal ? count->match : count->diff));
  if (key == m_vtimingLast)
    return;
  m_vtimingLast = key;

  std::string values =
      StringUtils::Format("tweak {:.3f} main {:.3f}", video.tweakMs, today.tweakMs);
  if (latency)
  {
    values += StringUtils::Format(" fps {:.3f} main {:.3f} latency {:.3f} main ", video.fps,
                                  today.fps, video.latencyMs);
    values += key.vblanks < 0 ? "n/a" : StringUtils::Format("{:.3f}", today.latencyMs);
  }
  // an UpdateLatencyTweak site: main's table inputs
  if (today.height >= 0)
    values += StringUtils::Format(" refresh {:.3f} main {:.3f} height {} main {} hdr {} main {}",
                                  video.refresh, today.refresh, video.height, today.height,
                                  video.hdrUsed, today.hdrUsed);
  std::string inputs = "none published";
  if (state)
  {
    const CHDRCapabilities& c = state->hdrCaps;
    inputs = StringUtils::Format(
        "epoch {} mode {} fps {:.3f} requested {:.3f} height {} frac-held {} windowed {} "
        "connected {} hdr-caps {}",
        state->epoch, state->strId, state->fps, state->requestedFps, state->screenHeight,
        state->fracHeld, state->windowed, state->connected,
        c.SupportsHDR10() || c.SupportsHDR10Plus() || c.SupportsHLG() ||
            c.SupportsDolbyVision() != DolbyVisionFormat::DOLBYVISION_TYPE_NONE);
  }
  CLog::Log(LOGINFO,
            "VTIMING shadow {} {} {} | {} restored {} hdrType {} vblanks {} toAudio {} | {} match "
            "{} diff {} target {}",
            site, target ? "TARGET" : (equal ? "MATCH" : "DIFF"), values, inputs, key.restored,
            static_cast<int>(key.hdrType), key.vblanks, key.toAudio, site, count->match,
            count->diff, count->target);
#endif
}

bool CRenderManager::IsResolutionUpdatePending(std::optional<unsigned int>& decisions) const
{
  // 5.B2-2 (P5-18's twin): the consume clears the trigger before its set runs, so
  // the set is pending until its count lands; flag and count are read under the
  // lock that writes both, never in-flight with the new count.
  // 5.E3: not asked on a P-decided open's commit (VP's txSync); kept for legacy opens and
  // commits after START or an exit.
  // 5.G-6: not asked on P's path session either (VP's midSync: TxMidHoldPending, which holds for
  // a hand-back too); kept for legacy, midplaytx_off, a later set and a path-off session
  std::unique_lock<CRMTrackedSection> lock(m_statelock, std::defer_lock);
#if defined(HAS_LIBAMCODEC)
  if (HeldStartPendingWindow())
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    lock.lock();
    decisions = m_resolutionDecisions.load();
    if (m_resolutionInFlight)
      return true;
  }
#endif
  // A held start waits for this decision. A session's first start goes
  // fullscreen just after the hold begins, so it always waits. Later, with the
  // GUI over the video (a seek there raises the trigger again), none comes
  // until the user goes fullscreen: the start was held for its 12 s timeout,
  // the picture frozen (measured on G12B, design 15.40).
  if (!m_bTriggerUpdateResolution)
    return false;
  if (!m_sessionModeDecided)
    return true;
  const CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  return gfx.IsFullScreenVideo() && gfx.IsFullScreenRoot();
}

void CRenderManager::SetModeFirstGate(bool gated, unsigned int gen)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  m_modeFirstGen = gen;
  m_modeFirstGate = gated;
}

CRenderManager::ModeFirstState CRenderManager::GetModeFirstState(unsigned int gen) const
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  // E2-8b D5b: a committed start's outcome unresolved
  if (m_txCommitInFlight)
    return ModeFirstState::PENDING;
  if (m_modeFirstCfgGen != gen)
    return ModeFirstState::UNCONFIGURED;
  if (m_modeFirstDecidedGen == gen)
    return ModeFirstState::DECIDED;
  // E28B-12a: a windowed hand-back's trigger waits for the return to fullscreen
  if (m_txOutcome.leftHandBack && m_txOutcome.handedBack && m_txOutcome.gen == gen &&
      !m_modeFirstInFlight && !m_resolutionInFlight)
    return ModeFirstState::UNCHANGED;
  if (m_bTriggerUpdateResolution || m_modeFirstInFlight || m_resolutionInFlight)
    return ModeFirstState::PENDING;
  return ModeFirstState::UNCHANGED;
}

// m_statelock held: with the trigger it raised or left, so a reader sees both
void CRenderManager::TagModeFirstConfigure()
{
  if (!m_modeFirstGate || m_modeFirstCfgGen.load() == m_modeFirstGen.load())
    return;
  m_modeFirstCfgGen = m_modeFirstGen.load();
  // E2-8b D3: no main-side shadow record for a shut gen
  if (m_txShutGen && m_txShutGen.load() == m_modeFirstGen.load())
  {
    CLog::Log(LOGINFO, "CRenderManager - start gate: set {} configured, decision on P",
              m_modeFirstGen.load());
    return;
  }
  CLog::Log(LOGINFO, "CRenderManager - start gate: set {} configured, {}", m_modeFirstGen.load(),
            m_bTriggerUpdateResolution ? "mode decision due" : "no mode decision due");
#if defined(HAS_LIBAMCODEC)
  // 5.E2-5 (shadow): the decision inputs as this configure leaves them, for P's read (E2-5
  // review M4: P may run after main has consumed the arm)
  if (DISPLAYSTATE::DecideShadowOn())
    m_decideFacts = {m_modeFirstGen.load(),
                     m_fps,
                     static_cast<int>(m_picture.iWidth),
                     static_cast<int>(m_picture.iHeight),
                     m_picture.stereoMode,
                     m_picture.hdrType,
                     m_reclockArmed,
                     m_reclockArmedAt,
                     m_pictureMultiplesLimit};
  // 5.E2-5 (shadow): main makes no decision for this set
  if (!m_bTriggerUpdateResolution && DISPLAYSTATE::DecideShadowOn())
  {
    DecideSide mainSide;
    mainSide.why = "no mode decision due";
    mainSide.hdr = static_cast<int>(m_picture.hdrType);
    DecideShadowRecord(m_modeFirstGen.load(), false, mainSide);
  }
#endif
}

// m_statelock held; gen is the gated set whose configure the decision consumed, or 0
void CRenderManager::CountModeFirstDecision(unsigned int gen)
{
  m_modeFirstInFlight = false;
  if (!gen)
    return;
  m_modeFirstDecidedGen = gen;
  CLog::Log(LOGINFO, "CRenderManager - start gate: set {} mode decision counted ({})", gen,
            m_resolutionDecisions.load());
}

// 5.E2-8b: the engaged start's decision on P (docs/phase5_e2_8b_impl.md)
namespace
{
const char* TxNeedName(CRenderManager::TxNeed need)
{
  using N = CRenderManager::TxNeed;
  switch (need)
  {
    case N::NONE:
      return "open";
    case N::NONE_NEEDED:
      return "none-needed";
    case N::JOB_OK:
      return "job-ok";
    case N::FRESH:
      return "fresh";
    case N::GUI_OWN:
      return "gui-own";
    case N::LATER:
      return "later";
    case N::LEFT:
      return "left";
  }
  return "?";
}

const char* TxAnswerName(CRenderManager::TxAnswer answer)
{
  using A = CRenderManager::TxAnswer;
  switch (answer)
  {
    case A::NONE:
      return "none";
    case A::ADOPTED:
      return "adopted";
    case A::BEHIND:
      return "behind";
    case A::BEHIND_GUI:
      return "behind-gui";
    case A::FAILED:
    case A::FAILED_SET:
    case A::DROPPED:
      return "failed";
    case A::RECOVERING:
      return "recovering";
    case A::RECOVERED:
      return "recovered";
  }
  return "?";
}
} // namespace

// m_statelock held. E2-8b D3: shut, the raise is P's notice (the facts after the write)
bool CRenderManager::RaiseTriggerLocked(const char* kind)
{
  if (m_txShutGen)
  {
    // P takes them every pass; a burst keeps the newest
    if (m_txNotices.size() >= 16)
      m_txNotices.erase(m_txNotices.begin());
    m_txNotices.push_back({kind, m_fps, static_cast<int>(m_picture.iWidth),
                           static_cast<int>(m_picture.iHeight), m_picture.stereoMode,
                           m_picture.hdrType});
    m_txNoticed = true;
    return false;
  }
  m_bTriggerUpdateResolution = true;
  // E2-8b D8: the owed decision is the new gen's first configure
  if (m_txOwedDecision && std::strcmp(kind, "configure") == 0)
  {
    m_txOwedDecision = false;
    CLog::Log(LOGINFO, "TXSTART owed decision raised (configure)");
  }
  return true;
}

void CRenderManager::TxShutMain(unsigned int gen, uint64_t T)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  m_txShutGen = gen;
  m_txMidShut = false;
  m_txMidHandBack = false;
  m_txNotices.clear();
  if (m_bTriggerUpdateResolution)
  {
    m_bTriggerUpdateResolution = false;
    CLog::Log(LOGINFO, "NOTICE folded (open, trigger was set)");
  }
  m_txOwedDecision = false;
  m_txOutputGen = 0;
  m_txOutcome = {};
  m_txOutcome.gen = gen;
  m_txOutcome.T = T;
  m_txCommitInFlight = false;
  m_txArmTaken = {};
  m_txHintPictureOwed = 0;
  m_txHintCompare = TxHintResult::NONE;
  CLog::Log(LOGINFO, "TXSTART set={} T={} main shut out", gen, T);
}

// m_statelock held
void CRenderManager::RestoreTxArmLocked(const char* why)
{
  if (!m_txArmTaken.taken)
    return;
  m_txArmTaken.taken = false;
  // its original time: the 12 s expiry runs on, as legacy's rm retry keeps it
  m_reclockArmed = true;
  m_reclockArmedAt = m_txArmTaken.at;
  CLog::Log(LOGINFO, "CRenderManager - frac re-clock arm restored ({})", why);
}

// m_statelock held (main). E211-9: W opens the lost span unless this file's owed state was
// dropped since (a stop, a next file)
bool CRenderManager::PostOwedUnboundLocked()
{
  auto* ws = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem());
  if (!ws)
    return false;
  static std::atomic<uint64_t> s_tokens{0};
  const uint64_t token = ++s_tokens;
  m_rmOwedToken = token;
  return ws->PostFailedSetUnbound([this, token] { return m_rmOwedToken.load() == token; },
                                  [this] { RaiseOwedAtReset(); });
}

bool CRenderManager::RaiseOwedAtReset()
{
  // inside the display-resource walk: no RM lock here, main raises it at its next pass
  if (!m_rmOwedAtReset.exchange(false))
    return false;
  m_rmOwedToken = 0;
  m_rmOwedResetPending = true;
  return true;
}

// m_statelock held: D5b's "count"
void CRenderManager::CountTxStartLocked(STxResolution& r, const char* action)
{
  if (m_txOutcome.counted)
  {
    r.action = "nothing";
    r.note = " (counted already)";
    return;
  }
  m_txOutcome.counted = true;
  ++m_resolutionDecisions;
  m_sessionModeDecided = true;
#if defined(HAS_LIBAMCODEC)
  if (m_txOutcome.anchor)
    aml_set_disc_mode_anchored(true);
#endif
  CountModeFirstDecision(m_txOutcome.gen);
  r.action = action;
  r.post = true;
}

// m_statelock held: D5b's "hand back" (main decides; its pass posts its own VideoParamsChange)
void CRenderManager::HandBackTxLocked(STxResolution& r, bool rmRetry)
{
  m_bTriggerUpdateResolution = true;
  m_txOutcome.handedBack = true;
  if (!r.action)
    r.action = "hand back";
  // a failed Start job: nothing reached the wire, so the arm goes back, and legacy's failed set
  // posted VideoParamsChange before its retry (Plan vs code 6)
  if (m_txOutcome.answer == TxAnswer::FAILED_SET)
  {
    RestoreTxArmLocked("start job failed");
    r.post = true;
    if (rmRetry)
    {
      m_rmRetry = true;
      r.note = " (rm retry, frac arm restored)";
      // code review B-H1 (c): main's own failed set logs its retry so (RM's rm-retry raise)
      CLog::Log(LOGINFO, "OUTPUTDRIVE rm retry (start job failed)");
    }
    else
      r.note = " (frac arm restored)";
  }
  // as the early drop's reraise: the job never reached the wire
  else if (m_txOutcome.answer == TxAnswer::DROPPED)
  {
    RestoreTxArmLocked("start job dropped");
    r.note = " (frac arm restored)";
  }
}

void CRenderManager::LogTxOutcomeLocked(const STxResolution& r) const
{
  if (!r.action)
    return;
  CLog::Log(LOGINFO, "TXSTART outcome T={} need={} answer={} -> {}{}", m_txOutcome.T,
            TxNeedName(m_txOutcome.need), TxAnswerName(m_txOutcome.answer), r.action, r.note);
}

// m_statelock held. E2-8b D5b's table, cell by cell as testbench/e28b_outcome_model.py's
// RM.resolve() (code-review item 8)
void CRenderManager::ResolveTxOutcomeLocked(STxResolution& r)
{
  SStartOutcome& o = m_txOutcome;
  const TxAnswer a = o.answer;
  if (a == TxAnswer::NONE || o.closed)
    return;
  if (!o.exited)
  {
    // provisional (the start open): behind / failed wait for P's job-ok exit; recovering waits
    if (a == TxAnswer::ADOPTED && !o.counted)
    {
      CountTxStartLocked(r, "count");
      m_txCommitInFlight = false;
    }
    else if (a == TxAnswer::BEHIND_GUI && !o.counted)
    {
      CountTxStartLocked(r, "count-only");
      m_txCommitInFlight = false;
    }
    else if (a == TxAnswer::BEHIND || a == TxAnswer::FAILED || a == TxAnswer::FAILED_SET ||
             a == TxAnswer::DROPPED || a == TxAnswer::RECOVERING)
      r.action = "wait"; // code review B-H1 (b): the wait cells are logged
    return;
  }
  const bool adopted = a == TxAnswer::ADOPTED || a == TxAnswer::RECOVERED;
  const TxNeed n = o.need;
  if (n == TxNeed::NONE_NEEDED)
  {
    m_txCommitInFlight = false;
    r.action = "nothing";
    return;
  }
  if (a == TxAnswer::BEHIND_GUI &&
      (n == TxNeed::JOB_OK || n == TxNeed::GUI_OWN || n == TxNeed::LEFT))
  {
    CountTxStartLocked(r, "count-only");
    m_txCommitInFlight = false;
    return;
  }
  switch (n)
  {
    case TxNeed::LEFT:
      if (a == TxAnswer::RECOVERING)
      {
        r.action = "wait";
        return;
      }
      if (adopted || a == TxAnswer::BEHIND)
        CountTxStartLocked(r, adopted ? "count" : "count-only");
      else
      {
        // failed: main decides when fullscreen again (legacy's rm retry). E28B-12a: nothing
        // to decide while windowed, so CN opens on the GUI's mode, the trigger kept
        HandBackTxLocked(r, true);
        o.leftHandBack = true;
      }
      m_txCommitInFlight = false;
      return;
    case TxNeed::JOB_OK:
      if (a == TxAnswer::RECOVERING)
      {
        r.action = "wait";
        return;
      }
      if (adopted)
        CountTxStartLocked(r, "count");
      else
        HandBackTxLocked(r, true);
      m_txCommitInFlight = false;
      return;
    case TxNeed::FRESH:
      // the count stands withdrawn (its VideoParamsChange was posted); also before recovered
      if (o.counted)
      {
        o.counted = false;
        if (m_modeFirstDecidedGen == o.gen)
          m_modeFirstDecidedGen = 0;
        r.action = "withdraw+hand back";
      }
      HandBackTxLocked(r, false);
      m_txCommitInFlight = false;
      return;
    case TxNeed::GUI_OWN:
      if (a == TxAnswer::RECOVERING)
      {
        r.action = "wait";
        return;
      }
      CountTxStartLocked(r, adopted ? "count" : "count-only");
      m_txCommitInFlight = false;
      return;
    case TxNeed::LATER:
      m_txCommitInFlight = false;
      r.action = "nothing";
      return;
    case TxNeed::NONE:
    case TxNeed::NONE_NEEDED:
      return;
  }
}

// m_statelock held. The model's RM.recovered()
void CRenderManager::RecoveredTxOutcomeLocked(STxResolution& r)
{
  SStartOutcome& o = m_txOutcome;
  if (o.answer != TxAnswer::RECOVERING)
  {
    CLog::Log(LOGINFO, "TXSTART set={} T={} recovered after {}: logged", o.gen, o.T,
              TxAnswerName(o.answer));
    return;
  }
  o.answer = TxAnswer::RECOVERED;
  m_txCommitInFlight = false;
  // stop / next / later: nothing for the gen; fresh: its own hand-back is the decision
  if (o.exited &&
      (o.need == TxNeed::NONE_NEEDED || o.need == TxNeed::LATER || o.need == TxNeed::FRESH))
  {
    r.action = "nothing";
    return;
  }
  CountTxStartLocked(r, "count");
}

// m_statelock held. Code review A-M1: the recovery set of a Start adopt's throw failed, so no
// RECOVERED comes: the answer becomes `failed` (job-ok x failed = hand back)
void CRenderManager::RecoveryFailedTxOutcomeLocked(STxResolution& r)
{
  SStartOutcome& o = m_txOutcome;
  o.answer = TxAnswer::FAILED;
  CLog::Log(LOGINFO, "TXSTART set={} T={} recovery set failed: answer failed", o.gen, o.T);
  // stop / next / later: nothing for the gen; fresh: its own hand-back is the decision
  if (o.exited &&
      (o.need == TxNeed::NONE_NEEDED || o.need == TxNeed::LATER || o.need == TxNeed::FRESH))
  {
    m_txCommitInFlight = false;
    r.action = "nothing";
    return;
  }
  ResolveTxOutcomeLocked(r);
}

void CRenderManager::TxOpenMain(unsigned int gen, TxHow how, TxNeed need, bool keepShut)
{
  STxResolution r;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    keepShut = keepShut && how == TxHow::START;
    const unsigned int shut = keepShut ? m_txShutGen.load() : m_txShutGen.exchange(0);
    if (keepShut && shut)
    {
      // 5.G-3 (§4.3 a): the notices after the start's last take are folded, as off leaves them
      m_txMidShut = true;
      if (!m_txNotices.empty())
        CLog::Log(LOGINFO, "MIDPLAY {} notice(s) at START folded", m_txNotices.size());
      m_txNotices.clear();
    }
    else
      m_txMidShut = false;
    // 5.E2-9c D3: an exit ends the hint job's owed picture; only START reads the record (r6 M1),
    // in this lock with the shut's exchange (r5 M1): a picture that configured after P's last
    // compare raised only notices
    const TxHintResult hintCompare = std::exchange(m_txHintCompare, TxHintResult::NONE);
    if (how != TxHow::START)
      m_txHintPictureOwed = 0;
    else if (hintCompare == TxHintResult::DIFFERENT)
    {
      // 5.G-3: a notice to P's path session
      if (m_txMidShut)
        RaiseTriggerLocked("configure");
      else
        m_bTriggerUpdateResolution = true;
      ++m_txLateContradicted;
      LogTxLatePictureLocked("configured before START");
    }
    SStartOutcome& o = m_txOutcome;
    const bool mine = gen != 0 && o.gen == gen;
    if (shut && shut != gen)
      CLog::Log(LOGWARNING, "TXSTART set={} main let back in for set {}", shut, gen);
    if (need == TxNeed::NONE)
    {
      if (mine)
        o.closed = true;
      const char* what = m_txMidShut ? "none (kept shut: the mid-play path)" : "none";
      if (how == TxHow::RERAISE)
      {
        RestoreTxArmLocked("reraise");
        m_bTriggerUpdateResolution = true;
        if (mine)
          o.handedBack = true;
        what = "reraise";
      }
      else if (how == TxHow::OWED)
      {
        // r7 L2: a trigger already raised since is the decision
        if (m_bTriggerUpdateResolution)
          what = "owed (dropped: trigger set)";
        else
        {
          m_txOwedDecision = true;
          what = "owed";
        }
      }
      CLog::Log(LOGINFO, "TXSTART set={} T={} main let back in: {}", gen, mine ? o.T : 0, what);
    }
    else if (!mine || o.exited || o.closed)
      CLog::Log(LOGINFO, "TXSTART set={} need={}: no open record (logged)", gen,
                TxNeedName(need));
    else
    {
      o.exited = true;
      o.need = need;
      // r11 H1: set by the exit for any job past its drop CAS whose outcome is unresolved
      if (o.answer == TxAnswer::NONE || o.answer == TxAnswer::RECOVERING)
        m_txCommitInFlight = true;
      ResolveTxOutcomeLocked(r);
      LogTxOutcomeLocked(r);
    }
  }
  if (r.post)
    m_playerPort->VideoParamsChange();
}

bool CRenderManager::TxAdoptAnswer(unsigned int gen, TxAnswer form)
{
  STxResolution r;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    SStartOutcome& o = m_txOutcome;
    if (!gen || o.gen != gen)
    {
      CLog::Log(LOGINFO, "TXSTART set={} answer {}: no record (ended, logged)", gen,
                TxAnswerName(form));
      return false;
    }
    if (form == TxAnswer::RECOVERED)
      RecoveredTxOutcomeLocked(r);
    else if (form == TxAnswer::FAILED && o.answer == TxAnswer::RECOVERING && !o.closed)
      RecoveryFailedTxOutcomeLocked(r);
    else if (o.answer != TxAnswer::NONE || o.closed)
    {
      CLog::Log(LOGINFO, "TXSTART set={} T={} answer {} after {}{}: logged", gen, o.T,
                TxAnswerName(form), TxAnswerName(o.answer), o.closed ? " (closed)" : "");
      return false;
    }
    else
    {
      o.answer = form;
      ResolveTxOutcomeLocked(r);
    }
    LogTxOutcomeLocked(r);
  }
  if (r.post)
    m_playerPort->VideoParamsChange();
  return r.post;
}

void CRenderManager::TxLaterSet(unsigned int gen)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  SStartOutcome& o = m_txOutcome;
  // code review A-M1: commit-in-flight would hold this set's CN (GetModeFirstState) to its cap,
  // and a late count of the old gen would clear this set's m_modeFirstInFlight
  if (!gen || o.gen != gen || !o.exited || !m_txCommitInFlight)
    return;
  CLog::Log(LOGINFO, "TXSTART set={} T={} need={} answer={} unresolved at a later set: later",
            gen, o.T, TxNeedName(o.need), TxAnswerName(o.answer));
  o.need = TxNeed::LATER;
  m_txCommitInFlight = false;
}

bool CRenderManager::TxOutcomeResolved(unsigned int gen)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  const SStartOutcome& o = m_txOutcome;
  return !gen || o.gen != gen || !o.exited ||
         (o.answer != TxAnswer::NONE && o.answer != TxAnswer::RECOVERING) ||
         o.need == TxNeed::NONE_NEEDED;
}

void CRenderManager::TxFileEnded(unsigned int gen)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  SStartOutcome& o = m_txOutcome;
  if (!gen || o.gen != gen)
  {
    CLog::Log(LOGINFO, "TXSTART set={} file ended: no record", gen);
    return;
  }
  if (o.exited && o.need == TxNeed::NONE_NEEDED)
    return;
  const bool trigger = o.handedBack && m_bTriggerUpdateResolution;
  if (trigger)
    m_bTriggerUpdateResolution = false;
  const TxNeed was = o.need;
  o.exited = true;
  o.need = TxNeed::NONE_NEEDED;
  m_txCommitInFlight = false;
  m_rmRetry = false;
  m_rmOwedAtReset = false; // E211-9
  m_rmOwedResetPending = false;
  m_rmOwedToken = 0;
  m_resolutionInFlight = false;
  CLog::Log(LOGINFO, "TXSTART file ended T={} set={} need={} answer={}{}", o.T, gen,
            TxNeedName(was), TxAnswerName(o.answer),
            trigger ? ": hand-back trigger dropped" : "");
}

void CRenderManager::SetTxOutputDone(unsigned int gen)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  m_txOutputGen = gen;
}

bool CRenderManager::TxRaiseOwed(const char* why)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (!m_txOwedDecision)
    return false;
  m_txOwedDecision = false;
  const bool raised = RaiseTriggerLocked("owed");
  CLog::Log(LOGINFO, "TXSTART owed decision {} ({})", raised ? "raised" : "a notice", why);
  return true;
}

void CRenderManager::TxTestStraddleRaise()
{
  if (!TestMainStallAt("straddle"))
    return;
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  const bool raised = RaiseTriggerLocked("trigger");
  CLog::Log(LOGWARNING, "TXTEST straddle: main's trigger raised at OpenFile{}",
            raised ? "" : " (a notice: main is shut out)");
}

void CRenderManager::TxTestNotice(bool changed)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (!m_txShutGen)
  {
    CLog::Log(LOGWARNING, "TXTEST notice not raised: main is not shut out");
    return;
  }
  if (!changed)
  {
    RaiseTriggerLocked("trigger");
    return;
  }
  // facts that differ from RM's (and so from the job's): RM's own stay as they are
  RaiseTriggerLocked("fps");
  m_txNotices.back().fps += 1.0f;
}

std::vector<CRenderManager::STxNotice> CRenderManager::TakeTxNotices()
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  m_txNoticed = false;
  return std::exchange(m_txNotices, {});
}

#if defined(HAS_LIBAMCODEC)
void CRenderManager::AbandonRmRetry(const char* why)
{
  if (!m_rmRetry)
    return;
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (!m_rmRetry)
    return;
  // a stuck in-flight flag would hold every later start until a decision or the 12 s cap
  m_rmRetry = false;
  m_resolutionInFlight = false;
  CLog::Log(LOGINFO, "OUTPUTDRIVE rm retry abandoned ({})", why);
}
#endif

void CRenderManager::UpdateResolution()
{
  // E211-9: the owed decision raised at the display's reset; the retry's result counts (r2 N5),
  // unless it fails unbound again
  if (m_rmOwedResetPending.exchange(false))
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    m_rmRetry = true;
    if (RaiseTriggerLocked("rm-owed reset"))
    {
      m_rmOwedRearm = true;
      CLog::Log(LOGINFO, "OUTPUTDRIVE the owed decision raised at the display's reset");
    }
  }
  // 5.E3: during a transaction the shut keeps the trigger down (a straddling pass returns at
  // the shut check below); the start parts are kept for main's decisions, exits and 5.G.
  // 5.G-6: on P's mid-play path session the shut outlives START (m_txMidShut): a raise is P's
  // notice, so the trigger is set only by TxMidHandBack and this consume runs for a hand-back
  // alone. Kept for it, midplaytx_off, legacy and path-off sessions, and every later set
  // (TxMidPlayEnd lifts the shut at its arm, B2)
  if (m_bTriggerUpdateResolution)
  {
#if defined(HAS_LIBAMCODEC)
    if (m_rmRetry && !(CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenVideo() &&
                       CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenRoot()))
      AbandonRmRetry("left fullscreen");
#endif
    // rp-review 12-12 bluray #15 B3: after the session's first decision a trigger outside
    // fullscreen video is not decided (it waits for the user): a held start hears that at once.
    // Not before the first: that start goes fullscreen just after its hold begins
    if (aml_presentation_validated() && m_startHeld && m_sessionModeDecided &&
        !(CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenVideo() &&
          CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenRoot()) &&
        !m_heldDeclined.exchange(true))
    {
      ++m_resolutionDeclines;
      CLog::Log(LOGINFO, "CRenderManager - held start: no decision outside fullscreen video");
    }
    if (CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenVideo() && CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenRoot())
    {
      std::chrono::time_point<std::chrono::steady_clock> started;
      {
        // 5.V2-4: V's swap writes it under m_statelock
        std::unique_lock<CRMTrackedSection> lock(m_statelock, std::defer_lock);
        if (V24On())
        {
          MAINCOUPLING_ACCESSOR("RM m_statelock");
          lock.lock();
        }
        started = m_videostarted;
      }
      auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started);

      int wait = m_amdv_wait_delay.load();
      if (wait == -1)
      {
#if defined(HAS_LIBAMCODEC)
        AbandonRmRetry("a new file's DV wait");
#endif
        return;
      }

      if (wait > 0)
      {
        // a new file's reset (BeginFile, another thread) wins over this count
        m_amdv_wait_delay.compare_exchange_strong(wait, wait - 1);
        return;
      }
      // a held start (E1) has decoded its first picture and paused the clock,
      // so the decoder may never report video started before the mode is set
      // (Superman UHD: the decision waited out the 5 s render timeout)
      // a gated start decides on its first picture once the fullscreen window is up (as
      // ungated, where the window comes with the commit): a window it replaces may set its
      // own mode on the way out
      else if ((ModeFirstTagged()
                    ? CServiceBroker::GetGUI() &&
                          CServiceBroker::GetGUI()->GetWindowManager().GetActiveWindow() ==
                              WINDOW_FULLSCREEN_VIDEO
                    : aml_video_started() || m_startHeld) ||
               elapsed > std::chrono::seconds(m_render_timeout))
      {
        // Consume the trigger with the parameters it was raised for; a trigger
        // raised while the mode switch below runs is kept for the next pass.
        float fps;
        int width, height;
        std::string stereoMode;
        bool askDeclinePass = false; // bluray #15 B3: the pass a 3D decline raised
        // bluray #15 B3: the ask's state, read together under the consume lock
        unsigned int askAnswers = 0;
        StereoAnswer askAnswer = StereoAnswer::NONE;
        int askOwed = 0;
        unsigned int askEpoch = 0;
        StreamHdrType hdrType;
        float multiplesLimit; // REL21-2: the prediction V took with the picture
        bool fracArmed;
        unsigned int modeFirstGen;
#if defined(HAS_LIBAMCODEC)
        const bool outputDrive = HeldStartPendingWindow(); // read before the lock
        // 5.B2-5b: W's reply was failed or failed(park)
        bool setFailed = false;
        bool setFailedUnbound = false; // E211-9
        const char* setFailedReply = "";
        // 5.G-2: the mid-play shadow's inputs, read before m_statelock. 5.G-6: with the path on,
        // only a hand-back's consume gets here (the shut above); kept: P's shadow compares it
        std::optional<SMidShadow> midShadow;
        std::shared_ptr<DISPLAYSTATE::DecideInputs> midLive;
        std::shared_ptr<const DISPLAYSTATE::DecideInputs> midPublished;
        if (DISPLAYSTATE::MidPlayPath().on)
        {
          midLive = std::make_shared<DISPLAYSTATE::DecideInputs>(DISPLAYSTATE::TakeDecideInputs());
          midPublished =
              std::make_shared<const DISPLAYSTATE::DecideInputs>(DISPLAYSTATE::GetDecideInputs());
          midLive->seq = midPublished->seq;
        }
#endif
        // 5.E2-8b test (displaystate_mainstall "straddle <ms>"): a pass that began unshut
        if (!m_txShutGen.load() && TestMainStall("straddle"))
          CLog::Log(LOGWARNING, "TXTEST straddle: main's pass held before its consume lock "
                                "(transaction set {} now)",
                    m_txShutGen.load());
        {
          MAINCOUPLING_ACCESSOR("RM m_statelock");
          std::unique_lock lock(m_statelock);
          CMainHold hold("UpdateResolution");
          // E2-8b D3: P decides an engaged start
          // 5.G-3: P handed one decision back: this consume runs, main stays shut out after it
          if (const unsigned int shut = m_txShutGen.load();
              shut && !std::exchange(m_txMidHandBack, false))
          {
            if (m_txShutLoggedGen != shut)
            {
              m_txShutLoggedGen = shut;
              CLog::Log(LOGINFO, "UpdateResolution shut out (transaction set {})", shut);
            }
            return;
          }
          else if (shut)
            m_txMidHandBackRunning = true;
          fps = m_fps;
          width = m_picture.iWidth;
          height = m_picture.iHeight;
          stereoMode = m_picture.stereoMode;
          hdrType = m_picture.hdrType;
          multiplesLimit = m_pictureMultiplesLimit;
          m_bTriggerUpdateResolution = false;
          askDeclinePass = std::exchange(m_stereoAskDeclinePass, false);
          askAnswers = m_stereoAskAnswers.load();
          askAnswer = static_cast<StereoAnswer>(m_stereoAskAnswer.load());
          askOwed = m_stereoAskOwed.load();
          askEpoch = m_stereoAskEpoch;
          // a KEPT or DECLINED answer answers only the set it was asked in: a later set's
          // ask (Kodi asks again) is waited for even when this pass comes before P owes it
          if (askAnswer != StereoAnswer::CHOSEN && ModeFirstTagged() &&
              m_stereoAskAnswerGen != m_modeFirstGen.load())
            askAnswer = StereoAnswer::NONE;
          // E2-8b (code review A-L3): a hand-back's trigger is consumed here; TxFileEnded drops
          // only one still owed
          m_txOutcome.handedBack = false;
          modeFirstGen = ModeFirstTagged() ? m_modeFirstGen.load() : 0;
          m_modeFirstInFlight = true;
#if defined(HAS_LIBAMCODEC)
          // pending until the count below (5.B2-2)
          m_resolutionInFlight = outputDrive;
#endif
          fracArmed = std::exchange(m_reclockArmed, false);
          if (fracArmed && std::chrono::steady_clock::now() - m_reclockArmedAt > 12s)
          {
            CLog::Log(LOGINFO, "CRenderManager - frac re-clock arm expired");
            fracArmed = false;
          }
#if defined(HAS_LIBAMCODEC)
          if (midLive && !modeFirstGen)
          {
            SMidShadow& m = midShadow.emplace();
            m.seq = ++m_midShadowSeq;
            m.facts.fps = fps;
            m.facts.width = width;
            m.facts.height = height;
            m.facts.stereoMode = stereoMode;
            m.facts.hdrType = hdrType;
            m.facts.multiplesLimit = multiplesLimit;
            m.facts.frac = fracArmed;
            m.live = std::move(midLive);
            m.published = std::move(midPublished);
            m.committed = DISPLAYSTATE::Get();
          }
#endif
        }

        const RenderStereoMode user_stereo_mode =
          CServiceBroker::GetGUI()->GetStereoscopicsManager().GetStereoModeByUser();
        STEREOSCOPIC_PLAYBACK_MODE playbackMode =
          static_cast<STEREOSCOPIC_PLAYBACK_MODE>(CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE));
#if defined(HAS_LIBAMCODEC)
        // bluray #15 B3 (validated SoCs): the setting as P reads it for the ask (the mirror)
        if (aml_presentation_validated())
          playbackMode = static_cast<STEREOSCOPIC_PLAYBACK_MODE>(
              OUTPUT::CSettingsMirror::Get().GetInt(
                  CSettings::SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE));
#endif
        // ruling 12-12/12-13 (bluray #15 B3, validated SoCs): the "ask" case (stereo stream,
        // Ask, no user mode) is no longer the ask branch's silent no-op. With no ask owed and
        // this set's answer KEPT (the GUI renders 3D) or DECLINED (dismissed, or no 3D
        // display), main decides the 3D or the 2D picture's mode. Otherwise the pass is withheld
        // below: an ask is owed, or none answered for this set (P may not have owed it yet)
        const bool askCase = aml_presentation_validated() && !stereoMode.empty() &&
                             stereoMode != "mono" &&
                             playbackMode == STEREOSCOPIC_PLAYBACK_MODE_ASK &&
                             user_stereo_mode == RenderStereoMode::UNDEFINED;
        const bool askDecided =
            askCase && askOwed == 0 &&
            (askAnswer == StereoAnswer::KEPT || askAnswer == StereoAnswer::DECLINED);
        const bool askHeld =
            askCase && !askDecided && (askOwed > 0 || askAnswer == StereoAnswer::NONE);
        const char* askWhy = askOwed > 0 ? "ask owed" : "no answer for this set yet";
        if (stereoMode.empty() || stereoMode == "mono" ||
            playbackMode != STEREOSCOPIC_PLAYBACK_MODE_ASK ||
            user_stereo_mode != RenderStereoMode::UNDEFINED || askDecided)
        {
          const bool is3D =
              !stereoMode.empty() && !(askDecided && askAnswer == StereoAnswer::DECLINED);
          if (askDecided)
            CLog::Log(LOGINFO, "CRenderManager - 3D choice {}: mode decided for {} (3DASK {})",
                      is3D ? "kept (GUI in stereo)" : "declined", is3D ? "3D" : "2D",
                      m_stereoAskAnsweredSeq.load());
          // Whether we may CHOOSE a different display mode. Separate from whether
          // the window update runs at all: on Amlogic the HDMI colour attributes
          // for a Dolby Vision engage or release are decided inside
          // CreateNewWindow (aml_output_wire_stale -> apply_dv_wire_format /
          // the RESERVED6 hand-back), and skipping the update entirely because
          // the user does not want refresh-rate switching left the link on the
          // GUI's own format with the DV core already engaged. Measured on an
          // AM9 Pro 2026-09-19 with videoplayer.adjustrefreshrate = Off: a live
          // VS10 switch to DV put the core in IPT_TUNNEL while the wire stayed
          // 12-bit YUV422 and the sink's EOTF never left SDR - no DV signal at
          // all - and the leaving path was equally inert. Reported from the
          // field as "DV-Std with 10-bit RGB instead of the 8-bit RGB tunnel",
          // which is the same fault on a sink that negotiates further.
          const bool mayChooseMode =
              CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
                  CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF &&
              fps > 0.0f;

          // Keeping the incumbent resolution makes this a no-op for everyone
          // else: CreateNewWindow still returns "no need to create a new window"
          // unless something genuinely changed - the HDR type, the stereo mode,
          // or a stale DV wire - so refresh-rate switching stays off for the
          // people who asked for it off.
          // Disc-session mode hold: a menu-domain segment holds the INCUMBENT
          // RESOLUTION instead of re-clocking HDMI for the menu's resolution
          // (strict sinks drop signal and re-train on every re-clock; menus
          // tolerate a one-time refresh switch, a resolution re-lock per
          // segment they don't). The held mode still adopts the content's
          // REFRESH so 23.976 bumpers play at native cadence. See
          // ChooseHeldResolution for the session anchor.
          const bool held = mayChooseMode && aml_disc_mode_hold();
          // REL21-2: multiplesLimit: a stream that leaves as Dolby Vision takes no refresh
          // multiple above 60 Hz
          RESOLUTION res =
              !mayChooseMode
                  ? CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution()
                  : (aml_disc_mode_hold()
                         ? ChooseHeldResolution(
                               fps,
                               CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution(),
                               is3D, width, height, multiplesLimit)
                         : CResolutionUtils::ChooseBestResolution(
                               fps, width, height, is3D, multiplesLimit));
          // A segment that chose its own resolution - the feature, when the
          // disc started there (a resume, or a title started directly) - is
          // the session's anchor too: otherwise the first menu opened later
          // anchors on the menu's own resolution (1080p on a UHD disc) and the
          // session pays a re-clock down and another back up. Cleared at player
          // teardown, so plain file playback is unaffected.
          if (mayChooseMode && !held && width > 0 && height > 0)
            aml_set_disc_mode_anchored(true);
          const bool fracReclock = fracArmed && mayChooseMode && !held;
          if (fracArmed)
            CLog::Log(LOGINFO, "CRenderManager - frac re-clock arm consumed at {:.3f} fps: {}", fps,
                      fracReclock ? "may re-clock"
                                  : (held ? "menu hold, no re-clock" : "refresh switching off"));
#if defined(HAS_LIBAMCODEC)
          // 5.E2-5 (shadow): main's decision for a CN set, against P's ResolveOutput; recorded
          // after the mode set (E2-5 review L2)
          std::optional<DecideSide> mainDecision;
          if (modeFirstGen && DISPLAYSTATE::DecideShadowOn())
          {
            DecideSide& mainSide = mainDecision.emplace();
            mainSide.decides = true;
            mainSide.res = res;
            mainSide.mode = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo(res).strMode;
            mainSide.frac = fracReclock;
            mainSide.filmStart = m_startHeld || m_modeFirstGate;
            mainSide.hdr = static_cast<int>(hdrType);
            mainSide.note = !mayChooseMode ? "refresh switching off" : held ? "disc hold" : "chosen";
          }
#endif
          CServiceBroker::GetWinSystem()->GetGfxContext().SetHDRType(hdrType);
          // the tweak before the mode set: with no refresh-change delay the
          // display reset lands the audio inside it, and lands the new tweak
          if (m_tweakToAudio)
            UpdateLatencyTweak("pre-set", res);
#if defined(HAS_LIBAMCODEC)
          const uint64_t commits = DISPLAYSTATE::CommitCount();
          uint64_t replySeq = 0;
          OUTPUT::LastDriveReply(replySeq);
#endif
          {
            // UpdateResolution runs on main, where SetVideoResolution runs inline
            struct FracReclockRequest
            {
              explicit FracReclockRequest(bool request) { aml_set_frac_reclock_request(request); }
              ~FracReclockRequest() { aml_set_frac_reclock_request(false); }
            } fracRequest(fracReclock);
#if defined(HAS_LIBAMCODEC)
            // 5.B2-5b: the request is origin=rm (r1 M4); 5.B2-6: a film start's when the player
            // holds a start for it (Q6's lock wait)
            OUTPUT::CDriveOriginRm origin(m_startHeld || m_modeFirstGate);
#endif
            CServiceBroker::GetWinSystem()->GetGfxContext().SetVideoResolution(res, false);
          }
#if defined(HAS_LIBAMCODEC)
          {
            uint64_t seq = 0;
            const OUTPUT::DriveReply reply = OUTPUT::LastDriveReply(seq);
            setFailed = seq != replySeq && (reply == OUTPUT::DriveReply::FAILED ||
                                            reply == OUTPUT::DriveReply::FAILED_PARK);
            if (setFailed)
              setFailedReply = OUTPUT::DriveReplyName(reply);
            setFailedUnbound = setFailed && OUTPUT::LastDriveReplyUnbound();
          }
#endif
#if defined(HAS_LIBAMCODEC)
          if (mainDecision)
            DecideShadowRecord(modeFirstGen, false, *mainDecision);
          if (midShadow)
          {
            uint64_t seq = 0;
            const OUTPUT::DriveReply reply = OUTPUT::LastDriveReply(seq);
            midShadow->res = res;
            midShadow->frac = fracReclock;
            if (seq != replySeq)
            {
              midShadow->reply = OUTPUT::DriveReplyName(reply);
              midShadow->noChange = reply == OUTPUT::DriveReply::DONE_NO_CHANGE;
            }
          }
#endif
          TestMainStall("after-set");
          TestStall("after-set", true);
          UpdateLatencyTweak("after-set");
#if defined(HAS_LIBAMCODEC)
          if (aml_displaystate_on())
          {
            const auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
            DISPLAYSTATE::ShadowMainMode("fps@after-set", "height@after-set", gfx.GetResInfo(),
                                         gfx.GetFPS(), DISPLAYSTATE::CommitCount() != commits);
            DISPLAYSTATE::LogCounters();
          }
#endif
          std::shared_ptr<CBaseRenderer> renderer;
          {
            MAINCOUPLING_ACCESSOR("RM m_statelock");
            std::unique_lock lock(m_statelock);
            CMainHold hold("UpdateResolution");
            renderer = m_pRenderer;
#if defined(HAS_LIBAMCODEC)
            if (midShadow && DISPLAYSTATE::MidPlayPath().on)
            {
              m_midShadow.push_back(std::move(*midShadow));
              m_midShadowReady = true;
            }
#endif
          }
          if (renderer)
            renderer->Update();
        }
        else if (fracArmed)
        {
          // the set waits for the user's stereo choice, which triggers again
          MAINCOUPLING_ACCESSOR("RM m_statelock");
          std::unique_lock lock(m_statelock);
          CMainHold hold("UpdateResolution");
          m_reclockArmed = true;
          m_reclockArmedAt = std::chrono::steady_clock::now();
          CLog::Log(LOGINFO, "CRenderManager - frac re-clock arm kept for the stereo choice");
        }
#if defined(HAS_LIBAMCODEC)
        // 5.E2-5 (shadow): no decision: the set waits for the user's 3D choice
        if (modeFirstGen && DISPLAYSTATE::DecideShadowOn() && !stereoMode.empty() &&
            stereoMode != "mono" && playbackMode == STEREOSCOPIC_PLAYBACK_MODE_ASK &&
            user_stereo_mode == RenderStereoMode::UNDEFINED && !askDecided)
        {
          DecideSide mainSide;
          mainSide.why = "3D ask";
          mainSide.ask = true;
          mainSide.hdr = static_cast<int>(hdrType);
          DecideShadowRecord(modeFirstGen, false, mainSide);
        }
#endif
        // ruling 12-12/12-13 (bluray #15 B3): a start waits for the user's 3D choice: the pass
        // withheld for the ask set nothing and is no decision (no count, no session decision,
        // no AV change); the answer raises the trigger again (StereoAskDone)
        if (askHeld)
          CLog::Log(LOGINFO, "CRenderManager - held start waits for the 3D choice: not counted");
        // after the mode set: a real change has already run OnLostDisplay
        // 5.G-6: P's path decisions count in VP's m_midTx.counted, never here; on a path session
        // this count is a hand-back's only. Kept for it and for CheckHeldStart's snapshot
        // (legacy, midplaytx_off, a later set, a path-off session)
#if defined(HAS_LIBAMCODEC)
        if (outputDrive)
        {
          // one step for IsResolutionUpdatePending's locked read (5.B2-2)
          MAINCOUPLING_ACCESSOR("RM m_statelock");
          std::unique_lock lock(m_statelock);
          CMainHold hold("UpdateResolution");
          // 5.B2-5b (r2 N5): a failed set is not a decision. The trigger is raised again once,
          // with the in-flight flag kept, so the held start waits for the retry's reply (or
          // the 12 s cap); the retry's result counts, whatever it is
          // E2-8b NOTE: shut out after this pass consumed (a pass straddling OPEN), the retry
          // raise is a notice and the failed set counts, as a second failure would
          if (setFailed && OUTPUT::ModeSetsOnW() && !m_rmRetry && RaiseTriggerLocked("rm-retry"))
          {
            m_rmRetry = true;
            // the same request: the re-clock it consumed goes with it
            if (fracArmed)
              m_reclockArmed = true;
            CLog::Log(LOGINFO, "OUTPUTDRIVE rm retry ({})", setFailedReply);
          }
          // E211-9: a failed set on an unbound connector (connected, not confirmed dark) is not the
          // start's decision: W takes the display as lost with the Restore owed, and the span's
          // reset raises the decision again (twice a file at most, then it counts as below)
          else if (setFailedUnbound && m_rmOwedCycles < 2 && PostOwedUnboundLocked())
          {
            m_rmRetry = false;
            m_rmOwedAtReset = true;
            ++m_rmOwedCycles;
            CLog::Log(LOGINFO,
                      "OUTPUTDRIVE rm retry failed on an unbound connector ({}): not a decision, "
                      "owed to the display's reset ({} of 2)",
                      setFailedReply, m_rmOwedCycles);
          }
          else
          {
            if (m_rmRetry)
              CLog::Log(LOGINFO, "OUTPUTDRIVE rm retry done ({})",
                        setFailed ? setFailedReply : "set");
            m_rmRetry = false;
            if (!askHeld)
            {
              ++m_resolutionDecisions;
              m_sessionModeDecided = true;
            }
            else
              StereoAskWithholdLocked(askAnswers, askEpoch, askWhy);
            m_resolutionInFlight = false;
            // bluray #15 B3: a gated set met by an owed ask stays PENDING (m_modeFirstInFlight)
            if (!askHeld)
              CountModeFirstDecision(modeFirstGen);
          }
        }
        else
#endif
        {
          if (!askHeld)
          {
            ++m_resolutionDecisions;
            m_sessionModeDecided = true;
          }
          MAINCOUPLING_ACCESSOR("RM m_statelock");
          std::unique_lock lock(m_statelock);
          CMainHold hold("UpdateResolution");
          if (!askHeld)
            CountModeFirstDecision(modeFirstGen);
          else
            StereoAskWithholdLocked(askAnswers, askEpoch, askWhy);
        }
        // the decline's own pass posts no AV change: OnStreamChange would ask again (today a
        // decline runs no pass at all)
        if (!askHeld && !(askDecided && askAnswer == StereoAnswer::DECLINED && askDeclinePass))
          m_playerPort->VideoParamsChange();
        // a hand-back that met an owed ask is not done (P does not count it), before its end
        if (askHeld && m_txMidHandBackRunning)
          m_txMidHandBackAsk = true;
        m_txMidHandBackRunning = false;
      }
    }
  }
}

#if defined(HAS_LIBAMCODEC)
// 5.E2-5 (shadow): DECIDE's ResolveOutput on P, against main's decision
namespace
{
// ChooseHeldResolution from inputs taken earlier, with no side effect (the anchor is read, not
// set)
RESOLUTION HeldShadow(const ResolutionInputs& in,
                      float fps,
                      RESOLUTION incumbent,
                      bool is3D,
                      int width,
                      int height,
                      bool log = false)
{
  if (fps <= 0.0f)
    return incumbent;
  if (!aml_disc_mode_anchored())
  {
    if (width <= 0 || height <= 0)
      return incumbent;
    return CResolutionUtils::ChooseBestResolution(in, fps, width, height, is3D, log);
  }
  const RESOLUTION_INFO& cur = in.Info(incumbent);
  const RESOLUTION best = CResolutionUtils::ChooseBestResolution(in, fps, cur.iScreenWidth,
                                                                 cur.iScreenHeight, is3D, log);
  const RESOLUTION_INFO& bestInfo = in.Info(best);
  if (bestInfo.iScreenWidth == cur.iScreenWidth && bestInfo.iScreenHeight == cur.iScreenHeight)
    return best;
  return incumbent;
}

std::string DecideSideText(const CRenderManager::DecideSide& side)
{
  if (!side.decides)
    return StringUtils::Format("none: {} (ask {}, hdr {}){}{}", side.why, side.ask, side.hdr,
                               side.note.empty() ? "" : " ", side.note);
  return StringUtils::Format("mode {} {} change {} frac {} film {} hdr {} ({})",
                             static_cast<int>(side.res), side.mode, side.change, side.frac,
                             side.filmStart, side.hdr, side.note);
}

// 5.G-2 (r2 N1): W's last committed mode by value in the inputs' table, as ApplyStartReply's
// throw path finds it; GC's when not connected or not in the table
RESOLUTION MidIncumbent(const ResolutionInputs& in,
                        const std::shared_ptr<const DISPLAYSTATE::DisplayState>& state)
{
  if (state && state->connected)
    for (const auto& [index, info] : in.infos)
      if (index >= RES_DESKTOP && StringUtils::EqualsNoCase(info.strId, state->strId) &&
          std::abs(info.fRefreshRate - state->refresh) < 0.01f && info.dwFlags == state->dwFlags)
        return static_cast<RESOLUTION>(index);
  CLog::Log(LOGINFO, "MIDPLAY incumbent {} not in the table: GC's",
            !state              ? "(no state)"
            : !state->connected ? "(not connected)"
                                : DISPLAYSTATE::FactsString({state->strId, state->screenWidth,
                                                             state->screenHeight, state->refresh,
                                                             state->dwFlags}));
  return in.videoResolution;
}
} // namespace

void CRenderManager::DecideShadowPlayer(unsigned int gen,
                                        const DISPLAYSTATE::DecideInputs& latest,
                                        bool rootAtOpen,
                                        bool cnArmed)
{
  // RM's own decision inputs, as main's pass reads them (under m_statelock)
  // as the set's configure left them (its snapshot); main's pass reads the same under m_statelock
  DecideFacts facts;
  bool mainTook;
  {
    std::unique_lock lock(m_statelock);
    facts = m_decideFacts;
    if (facts.gen != gen)
      facts = {gen,
               m_fps,
               static_cast<int>(m_picture.iWidth),
               static_cast<int>(m_picture.iHeight),
               m_picture.stereoMode,
               m_picture.hdrType,
               m_reclockArmed,
               m_reclockArmedAt,
               m_pictureMultiplesLimit};
    // main consumed the trigger or counted the set: its inputs and output are in what P reads
    mainTook = m_modeFirstInFlight || m_modeFirstDecidedGen == gen;
  }
  const float fps = facts.fps;
  const int width = facts.width;
  const int height = facts.height;
  const std::string& stereoMode = facts.stereoMode;
  const StreamHdrType hdrType = facts.hdrType;
  const bool armed = facts.armed;
  const double armAgeS =
      armed ? std::chrono::duration<double>(std::chrono::steady_clock::now() - facts.armedAt).count()
            : 0.0;
  DecideSide p;
  p.inconclusive = mainTook;
  p.hdr = static_cast<int>(hdrType);
  // a CN set's start is held for its decision: the request's film-start origin
  p.filmStart = cnArmed;
  if (!latest.seq)
  {
    p.why = "no inputs published";
    DecideShadowRecord(gen, true, p);
    return;
  }
  const auto& mirror = OUTPUT::CSettingsMirror::Get();
  const int playbackMode = mirror.GetInt(CSettings::SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE);
  p.ask = !stereoMode.empty() && stereoMode != "mono" &&
          playbackMode == STEREOSCOPIC_PLAYBACK_MODE_ASK &&
          latest.userStereo == RenderStereoMode::UNDEFINED;
  const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - latest.at)
                       .count();
  p.note = StringUtils::Format("inputs seq {} published {} ms before, root {}, arm {}{}{}",
                               latest.seq, age, rootAtOpen, armed,
                               armed ? StringUtils::Format(" {:.1f} s", armAgeS) : "",
                               mainTook ? ", read after main took its inputs" : "");
  if (!cnArmed || !rootAtOpen)
  {
    p.why = "not fullscreen";
    DecideShadowRecord(gen, true, p);
    return;
  }
  if (p.ask)
  {
    p.why = "3D ask";
    DecideShadowRecord(gen, true, p);
    return;
  }
  // today's UpdateResolution rules: adjustrefreshrate OFF keeps the GUI's mode; the disc mode
  // hold; the re-clock arm's 12 s expiry
  const bool mayChooseMode =
      mirror.GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF &&
      fps > 0.0f;
  const bool held = mayChooseMode && aml_disc_mode_hold();
  const bool is3D = !stereoMode.empty();
  // REL21-2: as main's pass, the prediction V took with the picture
  ResolutionInputs in = latest.res;
  in.multiplesLimit = facts.multiplesLimit;
  RESOLUTION res;
  if (!mayChooseMode)
    res = in.videoResolution;
  else if (aml_disc_mode_hold())
    res = HeldShadow(in, fps, in.videoResolution, is3D, width, height);
  else
    res = CResolutionUtils::ChooseBestResolution(in, fps, width, height, is3D, false);
  p.decides = true;
  p.res = res;
  p.mode = in.Info(res).strMode;
  p.change = res != in.videoResolution;
  p.frac = armed && armAgeS <= 12.0 && mayChooseMode && !held;
  DecideShadowRecord(gen, true, p);
}

CRenderManager::SStartResolve CRenderManager::ResolveStart(unsigned int gen,
                                                           const DISPLAYSTATE::DecideInputs& latest,
                                                           bool rootAtOpen,
                                                           bool fullScreen,
                                                           const SStartFacts* facts,
                                                           const SStartStereo* stereo,
                                                           bool log)
{
  // main is shut out: RM's current facts (a notice before the post is folded into them)
  float fps;
  int width, height;
  std::string stereoMode;
  float multiplesLimit; // REL21-2
  bool armed;
  std::chrono::steady_clock::time_point armedAt;
  SStartResolve r;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    fps = m_fps;
    width = static_cast<int>(m_picture.iWidth);
    height = static_cast<int>(m_picture.iHeight);
    stereoMode = m_picture.stereoMode;
    r.hdrType = m_picture.hdrType;
    multiplesLimit = m_pictureMultiplesLimit;
    armed = m_reclockArmed;
    armedAt = m_reclockArmedAt;
  }
  // 5.E2-9c D3: a no-picture DECIDE reads the hint's facts, not RM's
  if (facts)
  {
    fps = facts->fps;
    width = facts->width;
    height = facts->height;
    stereoMode = facts->stereoMode;
    r.hdrType = facts->hdrType;
    multiplesLimit = facts->multiplesLimit;
  }
  // 5.E2-10 9d: the stream P's target was computed for (a later picture is a notice)
  if (stereo)
    stereoMode = stereo->stream;
  r.fps = fps;
  r.width = width;
  r.height = height;
  r.stereoMode = stereoMode;
  r.stereo = stereo ? stereo->target : latest.res.stereoMode;
  // E2-8b NOTE: "no inputs" and "not fullscreen" are DecideShadowPlayer's other no-decision
  // outcomes, returned as exclusions for P's exit (neither is reachable on an engaged open)
  if (!latest.seq)
  {
    r.exclusion = "no inputs";
    return r;
  }
  if (!fullScreen || !rootAtOpen)
  {
    r.exclusion = "not fullscreen";
    return r;
  }
  const auto& mirror = OUTPUT::CSettingsMirror::Get();
  // D1: a stereoscopic stream without P's 3D target
  if (!stereo && !stereoMode.empty())
  {
    r.exclusion = "3D start";
    return r;
  }
  // 5.E2-10 9d (E28B-4): with refresh switching off the start keeps the incumbent mode; W's
  // compare still sets one for an HDR type, stereo or wire change, as main's CreateNewWindow
  r.refreshOff =
      mirror.GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) == ADJUST_REFRESHRATE_OFF;
  if (r.refreshOff && aml_transaction_skip("refreshoff"))
  {
    r.exclusion = "refresh off";
    return r;
  }
  r.mayChooseMode = fps > 0.0f && !r.refreshOff;
  r.held = r.mayChooseMode && aml_disc_mode_hold();
  // 5.E2-10 9d: chosen for the target stereo mode, as main passes GC's (RES:166-185)
  ResolutionInputs in = latest.res;
  if (stereo)
    in.stereoMode = stereo->target;
  // REL21-2: a stream that leaves as Dolby Vision takes no refresh multiple above 60 Hz (the
  // prediction taken with the hint's or the picture's HDR type, not read here on P)
  in.multiplesLimit = multiplesLimit;
  const bool is3D = stereo && !stereoMode.empty();
  RESOLUTION res;
  if (!r.mayChooseMode)
    res = in.videoResolution;
  else if (aml_disc_mode_hold())
    res = HeldShadow(in, fps, in.videoResolution, is3D, width, height, log);
  else
    res = CResolutionUtils::ChooseBestResolution(in, fps, width, height, is3D, log);
  r.res = res;
  r.info = in.Info(res);
  r.change = res != in.videoResolution;
  r.frac = armed && std::chrono::steady_clock::now() - armedAt <= 12s && r.mayChooseMode && !r.held;
  // 5.E2-9c D3 (r3 L4): the hint's own frac
  if (facts)
    r.frac = r.frac || (facts->frac && r.mayChooseMode && !r.held);
  r.anchor = r.mayChooseMode && !r.held && width > 0 && height > 0;
  // UpdateLatencyTweak's table for the target mode; HDR in use from the published sink caps, as
  // ComposeTiming reads them off main
  bool hdrDisplay = false;
  if (const auto state = DISPLAYSTATE::Get())
  {
    const CHDRCapabilities& c = state->hdrCaps;
    hdrDisplay = c.SupportsHDR10() || c.SupportsHDR10Plus() || c.SupportsHLG() ||
                 c.SupportsDolbyVision() != DolbyVisionFormat::DOLBYVISION_TYPE_NONE;
  }
  const float refresh = res == RES_WINDOW ? 0.0f : r.info.fRefreshRate;
  r.tweakMs = static_cast<double>(
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->GetLatencyTweak(
          refresh, hdrDisplay && r.hdrType != StreamHdrType::HDR_TYPE_NONE,
          r.info.iScreenHeight));
  if (log)
    CLog::Log(LOGDEBUG, "CRenderManager::ResolveStart - set {} mode {} frac {} tweak {:.1f}ms",
              gen, r.info.strMode, r.frac, r.tweakMs);
  return r;
}

std::string CRenderManager::TxPictureStereoMode()
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  return m_picture.stereoMode;
}

CRenderManager::SStartFacts CRenderManager::TxPictureFacts()
{
  SStartFacts f;
  f.fpsInvalid = CServiceBroker::GetDataCacheCore().GetVideoFps() <= 0.0f;
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  f.fps = m_fps;
  f.width = static_cast<int>(m_picture.iWidth);
  f.height = static_cast<int>(m_picture.iHeight);
  f.stereoMode = m_picture.stereoMode;
  return f;
}

bool CRenderManager::TxRenderTimedOut(std::chrono::steady_clock::time_point from,
                                      std::chrono::steady_clock::time_point notBefore)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (from == std::chrono::steady_clock::time_point{})
    from = m_videostarted;
  from = std::max(from, notBefore);
  return std::chrono::steady_clock::now() - from > std::chrono::seconds(m_render_timeout);
}

void CRenderManager::TxTakeArm(unsigned int gen, SStartResolve& r, bool hintDecide)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  // UpdateResolution's consume of the arm, on P
  bool fracArmed = std::exchange(m_reclockArmed, false);
  if (fracArmed && std::chrono::steady_clock::now() - m_reclockArmedAt > 12s)
  {
    CLog::Log(LOGINFO, "CRenderManager - frac re-clock arm expired");
    fracArmed = false;
  }
  m_txArmTaken.taken = fracArmed;
  m_txArmTaken.at = m_reclockArmedAt;
  if (hintDecide)
  {
    // 5.E2-9c D3 (r4 H1, r5 M3): no arm is promoted before the picture; the hint's frac is kept
    // and recorded, so a failed set's retry restores it
    r.frac = r.frac || (fracArmed && r.mayChooseMode && !r.held);
    m_txArmTaken.taken = r.frac;
    if (!fracArmed)
      m_txArmTaken.at = std::chrono::steady_clock::now();
  }
  else
    r.frac = fracArmed && r.mayChooseMode && !r.held;
  if (fracArmed)
    CLog::Log(LOGINFO, "CRenderManager - frac re-clock arm consumed at {:.3f} fps: {}", r.fps,
              r.frac ? "may re-clock"
                     : (r.held ? "menu hold, no re-clock" : "refresh switching off"));
  if (m_txOutcome.gen == gen)
    m_txOutcome.anchor = r.anchor;
}

void CRenderManager::TxMidShadowReset()
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  m_midShadow.clear();
  m_midShadowReady = false;
}

void CRenderManager::TxMidShadowPass(uint32_t T)
{
  if (!m_midShadowReady.exchange(false))
    return;
  std::deque<SMidShadow> records;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    records.swap(m_midShadow);
  }
  for (SMidShadow& m : records)
  {
    // the inputs as published at main's consume, with W's committed mode as the incumbent
    DISPLAYSTATE::DecideInputs in = *m.published;
    const RESOLUTION incumbent = MidIncumbent(in.res, m.committed);
    in.res.videoResolution = incumbent;
    const SStartResolve r = ResolveStart(0, in, in.fullScreenRoot,
                                         in.fullScreenVideo && in.fullScreenRoot, &m.facts,
                                         nullptr, false);
    // main's arm, not the one RM holds now
    const bool frac = m.facts.frac && r.mayChooseMode && !r.held;
    std::string what;
    if (r.exclusion)
      what = r.exclusion;
    else if (r.res != m.res)
      what = "res";
    else if (frac != m.frac)
      what = "frac";
    else if (const char* field = DISPLAYSTATE::DecideInputsDiff(in, *m.live); *field)
      what = StringUtils::Format("inputs:{}, seq {}", field, m.live->seq);
    else if (m.noChange && r.res != incumbent)
      what = "no change off the incumbent";
    CLog::Log(LOGINFO, "MIDPLAY shadow seq={} T={} main={}/{}/{} p={}/{} {}", m.seq, T,
              static_cast<int>(m.res), m.frac ? 1 : 0, m.reply,
              r.exclusion ? std::string("-") : std::to_string(static_cast<int>(r.res)),
              frac ? 1 : 0, what.empty() ? "agree" : StringUtils::Format("DISAGREE({})", what));
  }
}

int CRenderManager::TxMidPlayEnd(bool raise, bool owed)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  // r2 N3: an open start's shut, a file before START or midplaytx_off is not the path's
  if (!m_txMidShut)
    return -1;
  m_txShutGen = 0;
  m_txMidShut = false;
  m_txMidHandBack = false;
  m_txMidHandBackAsk = false;
  const int n = static_cast<int>(m_txNotices.size());
  m_txNotices.clear();
  // r2 note b: as HandBackTxLocked raises it; a stop or next file drops them (TxFileEnded's)
  if (raise && (n || owed))
    m_bTriggerUpdateResolution = true;
  return n;
}

CRenderManager::SStartResolve CRenderManager::TxMidResolve(
    const DISPLAYSTATE::DecideInputs& latest, bool forceFullScreen)
{
  // r2 N1: W's last committed mode, not GC's (main's publish lags W's commit)
  DISPLAYSTATE::DecideInputs in = latest;
  in.res.videoResolution = MidIncumbent(in.res, DISPLAYSTATE::Get());
  return ResolveStart(0, in, in.fullScreenRoot || forceFullScreen,
                      (in.fullScreenVideo && in.fullScreenRoot) || forceFullScreen);
}

RESOLUTION CRenderManager::TxMidIncumbent(const DISPLAYSTATE::DecideInputs& latest)
{
  return MidIncumbent(latest.res, DISPLAYSTATE::Get());
}

void CRenderManager::TxMidHandBack(const char* why)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (!m_txMidShut)
    return;
  m_txMidHandBack = true;
  m_bTriggerUpdateResolution = true;
  CLog::Log(LOGINFO, "MIDPLAY handback {}", why);
}

bool CRenderManager::TxMidHandBackBusy()
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  return m_txMidHandBack || m_txMidHandBackRunning;
}

void CRenderManager::TxMidRestoreArm()
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  RestoreTxArmLocked("midplay retry");
}

bool CRenderManager::TxMidAdoptAnswer(unsigned int seq, bool post, const char* answer)
{
  UpdateLatencyTweak("after-set");
  if (post)
    m_playerPort->VideoParamsChange();
  CLog::Log(LOGINFO, "MIDPLAY reply seq={} {}{}", seq, answer,
            post ? " avchange posted (main)" : "");
  return post;
}

void CRenderManager::DecideShadowRecord(unsigned int gen, bool player, const DecideSide& side)
{
  std::optional<DecideSide> other;
  std::string unpaired;
  bool later = false;
  {
    std::unique_lock lock(m_decideMutex);
    // an older set's late record: logged, never wiping the newer set's (E2-5 review L4)
    if (gen < m_decideGen)
      later = true;
    else
    {
      if (m_decideGen != gen)
      {
        if (m_decideGen && (m_decideP.has_value() != m_decideM.has_value()))
          unpaired = StringUtils::Format("set={} UNPAIRED ({} only)", m_decideGen,
                                         m_decideP ? "P" : "main");
        m_decideGen = gen;
        m_decideP.reset();
        m_decideM.reset();
      }
      // a side's first record counts (a retry repeats main's); a later main decision after its
      // "none" is logged as such (E2-5 review L5)
      std::optional<DecideSide>& slot = player ? m_decideP : m_decideM;
      if (slot)
        later = true;
      else
      {
        slot = side;
        other = player ? m_decideM : m_decideP;
      }
    }
  }
  if (!unpaired.empty())
    CLog::Log(LOGINFO, "DECIDE shadow {}", unpaired);
  if (later)
  {
    CLog::Log(LOGINFO, "DECIDE shadow set={} {} later: {}", gen, player ? "P" : "main",
              DecideSideText(side));
    return;
  }
  CLog::Log(LOGINFO, "DECIDE shadow set={} {}: {}", gen, player ? "P" : "main",
            DecideSideText(side));
  if (!other)
    return;
  const DecideSide& p = player ? side : *other;
  const DecideSide& m = player ? *other : side;
  std::vector<std::string> diffs;
  const std::string_view why(m.why);
  if (m.decides)
  {
    if (!p.decides)
      diffs.push_back(StringUtils::Format("decides (P none: {}; main {})", p.why, m.mode));
    else
    {
      if (p.res != m.res)
        diffs.push_back(StringUtils::Format("mode (P {} {}, main {} {})", static_cast<int>(p.res),
                                            p.mode, static_cast<int>(m.res), m.mode));
      if (p.frac != m.frac)
        diffs.push_back(StringUtils::Format("frac (P {}, main {})", p.frac, m.frac));
      if (p.filmStart != m.filmStart)
        diffs.push_back(StringUtils::Format("filmStart (P {}, main {})", p.filmStart, m.filmStart));
    }
  }
  else if (why == "no mode decision due")
  {
    if (p.decides && p.change)
      diffs.push_back(StringUtils::Format("change (P {}, main: no mode decision due)", p.mode));
  }
  else if (why == "3D ask")
  {
    if (!p.ask)
      diffs.push_back("ask (P no, main yes)");
  }
  if (p.hdr != m.hdr)
    diffs.push_back(StringUtils::Format("hdr (P {}, main {})", p.hdr, m.hdr));
  if (p.inconclusive)
    CLog::Log(LOGINFO, "DECIDE shadow set={} INCONCLUSIVE (P read after main took its inputs){}{}",
              gen, diffs.empty() ? "" : ": ", StringUtils::Join(diffs, "; "));
  else if (diffs.empty())
    CLog::Log(LOGINFO, "DECIDE shadow set={} MATCH", gen);
  else
    CLog::Log(LOGWARNING, "DECIDE shadow set={} DIFF {}", gen, StringUtils::Join(diffs, "; "));
}
#endif

#if defined(HAS_LIBAMCODEC)
// 5.E2-6: C's picture side of CN's start gate (docs/phase5_e2_6_impl.md)
CRenderManager::STxLog::~STxLog()
{
  for (const std::string& line : lines)
    CLog::Log(line.find("refused") != std::string::npos ? LOGERROR
              : line.find("lost") != std::string::npos || line.find("skipped") != std::string::npos
                  ? LOGWARNING
                  : LOGINFO,
              "{}", line);
}

void CRenderManager::TxLogLocked(std::string line)
{
  if (m_txLogSink)
    m_txLogSink->push_back(std::move(line));
  else
    CLog::Log(LOGINFO, "{}", line);
}

void CRenderManager::TxReacceptLocked(const char* why, STxLog& log)
{
  if (!(m_txGate.engaged && m_txGate.shut && m_txGate.accepted))
    return;
  m_txGate.accepted = false;
  m_txGate.prerollShown = false;
  m_txGate.prerollMismatchLogged = false;
  m_txGate.reshowE = -1; // 5.E2-11: the re-accepted picture is an ordinary pre-roll
  m_txHoldsDecoder = false;
  log.lines.push_back(StringUtils::Format("TXGATE {} set={}: the start picture is re-accepted", why,
                                          m_txGateGen.load()));
}

#if defined(HAS_LIBAMCODEC)
// E214-1: an engaged start's first picture inside a display span waits for the coordinator
// instead of taking main's pass (a legacy verdict). The coordinator queues no vblank events
// while no video is attached, so past the span the attach itself is retried, paced; a
// deferred Restore keeps the CRTC dark until the start's own mode set. True while it waits;
// `why` names the wait, or on false what ended it ("attach": try the attach now)
bool CRenderManager::TxAttachWaits(const char*& why)
{
  why = "candidate gone";
  if (!V24On() || !V34On() || !aml_transaction_loss_in_start() || aml_transaction_skip("gate") ||
      aml_transaction_skip("spanattach"))
    return false;
  // leaf reads, before the RM locks
  const bool spanOpen =
      OUTPUT::COutputWorker::UnpackWord(OUTPUT::COutputWorker::Get().LoadWord()).spanOpen;
  auto* winSystem = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem());
  const bool restoreOwed = winSystem && winSystem->RestoreOwed();
  unsigned int gen = 0;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    if (m_coordinator || m_coordinatorStopped || m_closed)
      return false;
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock2(m_presentlock);
    if (m_txGate.candidate && m_txGateGen != 0 && m_txGateGen == m_txEngagedGen)
      gen = m_txGateGen;
  }
  if (!gen)
    return false;
  struct timespec ts = {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const int64_t now = static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
  auto& hold = m_txAttachHold;
  if (hold.gen != gen)
  {
    hold = {};
    hold.gen = gen;
  }
  const bool lost = m_displayLost;
  if (spanOpen || lost || restoreOwed)
    hold.spanSeen = true;
  // a start that saw no span keeps today's path: one attach at the configure
  if (!hold.spanSeen)
  {
    why = "no span";
    return false;
  }
  if (hold.bounded)
  {
    why = "bound 10 s";
    return false;
  }
  if (spanOpen)
    hold.boundFromNs = 0;
  else
  {
    if (!hold.boundFromNs)
      hold.boundFromNs = now;
    if (now - hold.boundFromNs > 10'000'000'000LL)
    {
      hold.bounded = true;
      why = "bound 10 s";
      return false;
    }
  }
  if (spanOpen || lost || restoreOwed)
  {
    why = spanOpen ? "span open" : lost ? "display lost" : "restore owed";
    return true;
  }
  // each try waits up to 150 ms on V for a vblank (AttachVideo)
  if (hold.lastTryNs && now - hold.lastTryNs < 250'000'000LL)
  {
    why = "attach retry";
    return true;
  }
  hold.lastTryNs = now;
  why = "attach";
  return false;
}

void CRenderManager::TxAttachReleased(const char* why)
{
  struct timespec ts = {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const int64_t now = static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
  CLog::Log(LOGINFO, "TXGATE configure released set={} after {} ms ({})", m_txAttachHold.gen,
            (now - m_txAttachHold.sinceNs) / 1000000, why);
  m_txAttachHold.sinceNs = 0;
  m_txConfigureHeldGen = 0;
}
#endif

void CRenderManager::ClearTxGateLocked(const char* why, STxLog& log)
{
  if (m_txGate.engaged || m_txGate.candidate)
    log.lines.push_back(StringUtils::Format("TXGATE cleared set={} ({}{})", m_txGateGen.load(), why,
                                            m_txGate.engaged && m_txGate.shut ? ", shut" : ""));
  m_txGate = {};
  m_txGateGen = 0;
  m_txHoldsDecoder = false;
  m_txPrerollDue = false;
  m_txPrerollThisTick = false;
  m_txFirstRelease = false;
}

void CRenderManager::SetTxStartHeld(bool held)
{
  m_txStartHeldSince = 0;
  m_txStartHeldBoundLogged = false;
  m_txStartHeld = held;
#if defined(HAS_LIBAMCODEC)
  // 5.G2 GT-5 (errata E1): G's untimed graphics with no video ticking are held with the start;
  // a no-video start's hold clears at row 3b's step (TxNoVideoStepPass), never at the set's arm
  GRAPHICSTICK::SetUntimedHeld(held);
#endif
  // code review L4: a verdict from an earlier open never reaches this one
  m_txLegacyVerdict = 0;
  if (!held)
    m_txEngagedGen = 0;
}

void CRenderManager::ArmTxStartHeldBound()
{
  m_txStartHeldSince = std::chrono::steady_clock::now().time_since_epoch().count();
}

bool CRenderManager::ArmTxPictureGate(unsigned int gen, bool candidate, const char* why)
{
  if (!aml_transaction_on())
    return false;
  STxLog txLog;
  std::unique_lock lock(m_presentlock);
  // r1 H4: every arm clears an older gate first, so a later (legacy) set is never blocked
  const bool held = m_txGate.engaged && m_txGate.shut && m_txGate.accepted;
  if (m_txGate.engaged || m_txGate.candidate)
    ClearTxGateLocked(why, txLog);
  if (candidate)
  {
    m_txGateGen = gen;
    m_txGate.candidate = true;
    txLog.lines.push_back(StringUtils::Format("TXGATE candidate set={}", gen));
  }
  return held;
}

bool CRenderManager::TxReShowPreRoll(unsigned int gen, uint32_t e)
{
  STxLog txLog;
  std::unique_lock lock(m_presentlock);
  if (!gen || gen != m_txGateGen.load() || !m_txGate.engaged || !m_txGate.shut ||
      !m_txGate.prerollShown)
    return false;
  // the head in V's queue order (S6: the FIFO's next index); the shown start picture is never
  // queued again (its buffer goes back to the decoder at the show)
  m_txGate.prerollShown = false;
  m_txGate.prerollMismatchLogged = false;
  m_txGate.reshowE = e;
  m_txGate.reshowStartPts = m_txGate.acceptedPts;
  m_txGate.acceptedPts =
      m_queued.empty() ? DVD_NOPTS_VALUE : m_Queue[m_queued.front()].pts;
  txLog.lines.push_back(StringUtils::Format(
      "TXGATE pre-roll re-armed set={} e={}: a Restore committed in the start", gen, e));
  return true;
}

bool CRenderManager::OpenTxPictureGate(const char* why)
{
  if (!aml_transaction_on())
    return false;
  STxLog txLog;
  std::unique_lock lock(m_presentlock);
  if (m_txGate.candidate)
  {
    // opened before its first picture: never engaged
    txLog.lines.push_back(StringUtils::Format(
        "TXGATE legacy set={} (opened before the first picture: {})", m_txGateGen.load(), why));
    m_txGate.candidate = false;
    m_txGateGen = 0;
    return false;
  }
  if (!m_txGate.engaged || !m_txGate.shut)
    return false;
  const bool held = m_txGate.accepted;
  m_txGate.shut = false;
  m_txHoldsDecoder = false;
  m_txGate.logFirstAfterOpen = true;
  // D8: with no pre-roll, the first selection after the open is the first release
  if (!m_txGate.prerollShown)
    m_txFirstRelease = true;
  txLog.lines.push_back(StringUtils::Format("TXGATE opened set={} ({}){}", m_txGateGen.load(), why,
                                            m_txGate.prerollShown ? "" : ", no pre-roll shown"));
  // the queued pictures are selectable again
  if (!m_queued.empty() && m_presentstep == PRESENT_IDLE)
    m_presentstep = PRESENT_READY;
  m_presentevent.notifyAll();
  return held;
}
#endif

void CRenderManager::ArmContentReclock(bool now)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  m_reclockPending = true;
  CLog::Log(LOGINFO, "CRenderManager - frac re-clock arm created ({})",
            now ? "running stream" : "stream open");
  if (now)
    PromoteReclockArm();
}

bool CRenderManager::TxHintFactsSame(const SStartFacts& hint,
                                     float fps,
                                     int width,
                                     int height,
                                     const std::string& stereoMode,
                                     StreamHdrType hdrType,
                                     bool firstConfigure,
                                     bool* fps2x)
{
  if (fps2x)
    *fps2x = false;
  // as TxNoticeSame: the same rate within 0.05 %
  const auto sameRate = [](float a, float b) { return std::abs(a - b) <= 0.0005f * std::max(a, b); };
  // r4 M3: an fps-invalid picture reports the committed or the GUI's rate
  bool sameFps = (firstConfigure && hint.fpsInvalid) || sameRate(fps, hint.fps);
  // E29A-6: a reused V thread's interlace flag doubles the first Configure's rate
  if (!sameFps && firstConfigure &&
      (std::abs(hint.fps - 25.0f) < 0.02f || std::abs(hint.fps - 29.97f) < 0.02f) &&
      sameRate(fps, 2.0f * hint.fps))
  {
    sameFps = true;
    if (fps2x)
      *fps2x = true;
  }
  const bool sameSize =
      (!hint.width && !hint.height) || (width == hint.width && height == hint.height);
  return sameFps && sameSize && hdrType == hint.hdrType && stereoMode == hint.stereoMode;
}

// m_statelock held: every configuring Configure, with the picture's facts written (fps: the rate
// it configures at). A hint job's first picture decides the stream's re-clock arm (r4 M1)
CRenderManager::TxHintResult CRenderManager::TxHintConfigureLocked(float fps, const char* path)
{
  const unsigned int gen = m_modeFirstGen.load();
  m_txConfiguredGen = gen;
  const unsigned int owed = std::exchange(m_txHintPictureOwed, 0u);
  if (!owed)
    return TxHintResult::NONE;
  if (owed != gen)
  {
    CLog::Log(LOGINFO, "TXSTART set={} hint picture owed dropped (configure of set {})", owed,
              gen);
    return TxHintResult::NONE;
  }
  const int width = static_cast<int>(m_picture.iWidth);
  const int height = static_cast<int>(m_picture.iHeight);
  bool fps2x = false;
  const bool same = TxHintFactsSame(m_txHintFacts, fps, width, height, m_picture.stereoMode,
                                    m_picture.hdrType, true, &fps2x);
  m_txHintCompare = same ? TxHintResult::SAME : TxHintResult::DIFFERENT;
  m_txHintPicture = {path, fps, width, height, m_picture.stereoMode, m_picture.hdrType};
  if (fps2x)
    CLog::Log(LOGINFO, "TXSTART set={} fps 2x accepted (interlace flag carried over, E29A-6)", gen);
  CLog::Log(LOGINFO,
            "TXSTART set={} hint decision's first picture ({}): {} (fps {:.3f} size {}x{} hdr {})",
            gen, path, same ? "same" : "different", fps, width, height,
            static_cast<int>(m_picture.hdrType));
  if (same)
  {
    // the main pass's V half may have promoted it before the post owed this compare (code
    // review L1); DECIDE's take left no arm, so any armed one is this picture's
    const bool pending = std::exchange(m_reclockPending, false);
    const bool armed = std::exchange(m_reclockArmed, false);
    if (pending || armed)
      CLog::Log(LOGINFO,
                "CRenderManager - reclock arm for a hint-decided start dropped (frac taken at "
                "DECIDE)");
  }
  else
  {
    // r6 L3: a reraise or a failed set restores nothing over the picture's own arm
    m_txArmTaken.taken = false;
    PromoteReclockArm();
  }
  // D4 after START (main back in): its triggers are suppressed on the same facts (the caller),
  // main's MidPlay set with the promoted arm on different ones (5.G-3: P's DECIDE)
  if (!TxBeforeStartLocked())
  {
    if (same)
      CLog::Log(LOGINFO, "TXSTART set={} late picture same as the hint decision", gen);
    else
    {
      ++m_txLateContradicted;
      LogTxLatePictureLocked("after START");
    }
  }
  return m_txHintCompare;
}

// m_statelock held
void CRenderManager::LogTxLatePictureLocked(const char* when) const
{
  const SStartFacts& h = m_txHintFacts;
  const STxNotice& p = m_txHintPicture;
  CLog::Log(LOGERROR,
            "TXSTART set={} no-picture decision contradicted (late picture) hint {{fps {:.3f} {}x{} "
            "hdr {} stereo '{}'}} picture {{fps {:.3f} {}x{} hdr {} stereo '{}'}} ({})",
            m_modeFirstGen.load(), h.fps, h.width, h.height, static_cast<int>(h.hdrType),
            h.stereoMode, p.fps, p.width, p.height, static_cast<int>(p.hdrType), p.stereoMode,
            when);
}

bool CRenderManager::TxHintConfigured(unsigned int gen, STxNotice& picture) const
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (!gen || m_txConfiguredGen != gen)
    return false;
  picture = {"configured", m_fps, static_cast<int>(m_picture.iWidth),
             static_cast<int>(m_picture.iHeight), m_picture.stereoMode, m_picture.hdrType};
  return true;
}

CRenderManager::TxHintResult CRenderManager::TxHintPosted(unsigned int gen,
                                                          const SStartFacts& facts,
                                                          STxNotice& picture)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (m_txConfiguredGen != gen)
  {
    m_txHintPictureOwed = gen;
    m_txHintFacts = facts;
    m_txHintCompare = TxHintResult::NONE;
    return TxHintResult::NONE;
  }
  // r5 L3: a picture configured between P's last read and the post: compared at once
  picture = {"configured", m_fps, static_cast<int>(m_picture.iWidth),
             static_cast<int>(m_picture.iHeight), m_picture.stereoMode, m_picture.hdrType};
  bool fps2x = false;
  const bool same = TxHintFactsSame(facts, picture.fps, picture.width, picture.height,
                                    picture.stereoMode, picture.hdrType, true, &fps2x);
  if (fps2x)
    CLog::Log(LOGINFO, "TXSTART set={} fps 2x accepted (interlace flag carried over, E29A-6)", gen);
  m_txHintCompare = same ? TxHintResult::SAME : TxHintResult::DIFFERENT;
  m_txHintPicture = picture;
  if (!same)
    m_txArmTaken.taken = false; // r6 L3
  // r6 L4: the arm that picture's Configure promoted, as the clearing compare drops it
  else if (std::exchange(m_reclockArmed, false))
    CLog::Log(LOGINFO,
              "CRenderManager - reclock arm for a hint-decided start dropped (frac taken at "
              "DECIDE)");
  return m_txHintCompare;
}

// m_statelock held; the decision runs on the rate just configured
void CRenderManager::PromoteReclockArm()
{
  // 5.E2-9c D3: a hint job's first picture decides the arm (TxHintConfigureLocked)
  if (!m_reclockPending || m_txHintPictureOwed)
    return;
  m_reclockPending = false;
  m_reclockArmed = true;
  m_reclockArmedAt = std::chrono::steady_clock::now();
  m_videostarted = m_reclockArmedAt;
  RaiseTriggerLocked("reclock");
  CLog::Log(LOGINFO, "CRenderManager - frac re-clock arm promoted at {:.3f} fps", m_fps);
}

void CRenderManager::TriggerUpdateResolution(
    float fps, int width, int height, std::string& stereomode, const char* kind)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (width)
  {
    m_fps = fps;
    m_pictureDuration = 0.0;
    m_picture.iWidth = width;
    m_picture.iHeight = height;
    m_picture.stereoMode = stereomode;
  }
  m_videostarted = std::chrono::steady_clock::now();
  RaiseTriggerLocked(kind ? kind : width ? "trigger-params" : "trigger");
}

void CRenderManager::ToggleDebug()
{
  m_renderDebug = !m_renderDebug;
  m_debugTimer.SetExpired();
  m_renderDebugVideo = false;
}

void CRenderManager::ToggleDebugVideo()
{
  m_renderDebug = !m_renderDebug;
  m_debugTimer.SetExpired();
  m_renderDebugVideo = true;
}

void CRenderManager::SetSubtitleVerticalPosition(int value, bool save)
{
  m_overlays.SetSubtitleVerticalPosition(value, save);
}

bool CRenderManager::AddVideoPicture(const VideoPicture& picture,
                                     volatile std::atomic_bool& bStop,
                                     EINTERLACEMETHOD deintMethod,
                                     bool wait,
                                     int forceGen,
                                     OVERLAY::FrameOverlays* overlays,
                                     bool* txAccepted)
{
  // 5.E2-6: written after the lock (review L5)
  STxLog txLog;
  // the slot's previous overlays are freed after the lock
  OVERLAY::FrameOverlays dropped;
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock(m_presentlock);

  if (m_free.empty())
    return false;

  int index = m_free.front();

  {
    std::unique_lock lock(m_datalock);
    if (!m_pRenderer)
      return false;

    if (VStallAt("firstpic"))
    {
      int waiting = 1;
      m_testStallArmed.compare_exchange_strong(waiting, 2);
    }
    m_pRenderer->AddVideoPicture(picture, index);
    // the shortest since the rate was set: a repeated (telecined) picture
    // lasts longer than the spacing
    const double held = m_pictureDuration.load();
    if (picture.iDuration > 0.0 && (held <= 0.0 || picture.iDuration < held))
      m_pictureDuration = picture.iDuration;
  }


  // set fieldsync if picture is interlaced
  EFIELDSYNC displayField = FS_NONE;
  if (picture.iFlags & DVP_FLAG_INTERLACED)
  {
    if (deintMethod != EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE)
    {
      if (picture.iFlags & DVP_FLAG_TOP_FIELD_FIRST)
        displayField = FS_TOP;
      else
        displayField = FS_BOT;
    }
  }

  EPRESENTMETHOD presentmethod = PRESENT_METHOD_SINGLE;
  if (deintMethod == VS_INTERLACEMETHOD_NONE)
  {
    presentmethod = PRESENT_METHOD_SINGLE;
    displayField = FS_NONE;
  }
  else
  {
    if (displayField == FS_NONE)
      presentmethod = PRESENT_METHOD_SINGLE;
    else
    {
      if (deintMethod == VS_INTERLACEMETHOD_RENDER_BLEND)
        presentmethod = PRESENT_METHOD_BLEND;
      else if (deintMethod == VS_INTERLACEMETHOD_RENDER_BOB)
        presentmethod = PRESENT_METHOD_BOB;
      else
      {
        if (!m_pRenderer->WantsDoublePass())
          presentmethod = PRESENT_METHOD_SINGLE;
        else
          presentmethod = PRESENT_METHOD_BOB;
      }
    }
  }


  SPresent& m = m_Queue[index];
  m.segmentGen = m_incomingSegmentGen;
  m.presentfield = displayField;
  m.presentmethod = presentmethod;
  m.pts = picture.pts;
  // test: 240 pictures (about 10 s) into a file, the "playing" stall
  if (++m_picturesAdded - m_filePicturesFrom == 240)
    ArmTestStall("playing");
  m.framedOverlays = overlays != nullptr;
  m.overlaySerial = overlays ? ++m_overlaySerial : 0;
  dropped.swap(m.overlays);
  if (overlays)
    m.overlays = std::move(*overlays);
#if defined(HAS_LIBAMCODEC)
  // GT-4: G draws them ahead (item 2); a DVD's SPU stays on main's route (Q5, D6)
  if (overlays && GRAPHICSTICK::RouteOn())
  {
    const bool spu = std::any_of(m.overlays.begin(), m.overlays.end(),
                                 [](const OVERLAY::SFrameOverlay& o)
                                 { return o.overlay && o.overlay->IsOverlayType(DVDOVERLAY_TYPE_SPU); });
    if (spu)
      GRAPHICSTICK::EndRoute("DVD (D6)");
    else
    {
      GRAPHICSTICK::SQueued queued;
      queued.serial = m.overlaySerial;
      queued.pts = m.pts;
      queued.segmentGen = m.segmentGen;
      queued.overlays = m.overlays;
      if (auto* aml = dynamic_cast<CRendererAML*>(m_pRenderer.get()))
        queued.rects.valid = aml->VideoGeometryFromC(queued.rects.source, queued.rects.dest,
                                                     queued.rects.view, queued.rects.rgen);
      GRAPHICSTICK::PostQueued(std::move(queued));
    }
  }
#endif
  m_queued.push_back(m_free.front());
  m_free.pop_front();
  m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());

  // signal to any waiters to check state
  if (m_presentstep == PRESENT_IDLE)
  {
    m_presentstep = PRESENT_READY;
    m_presentevent.notifyAll();
  }

#if defined(HAS_LIBAMCODEC)
  // 5.E2-6 (D1): an armed candidate engages here, at its set's first picture
  if (m_txGate.candidate)
  {
    m_txGate.candidate = false;
    const char* legacy = nullptr;
    if (!aml_transaction_on())
      legacy = "transaction off";
    else if (aml_transaction_skip("gate"))
      legacy = "skip gate";
    else if (forceGen < 0)
      legacy = "no worker start picture";
    else if (!GeometryTickSession())
      legacy = "no geometrytick session";
    else if (!aml_transaction_hooks().forceLegacy.empty() && m_txGateGen == m_txEngagedGen)
      legacy = "forced (transaction_forcelegacy)";
    if (legacy)
    {
      txLog.lines.push_back(
          StringUtils::Format("TXGATE legacy set={} ({})", m_txGateGen.load(), legacy));
      // 5.E2-8a (D1): P's engaged set ends to legacy on this verdict
      if (m_txGateGen != 0 && m_txGateGen == m_txEngagedGen)
        m_txLegacyVerdict = m_txGateGen.load();
      // review L4: a legacy set leaves no gate behind
      m_txGateGen = 0;
    }
    else
    {
      m_txGate.engaged = true;
      m_txGate.shut = true;
      txLog.lines.push_back(StringUtils::Format("TXGATE engaged set={}", m_txGateGen.load()));
    }
  }
  // D2/D4, r2 M1: while engaged and shut no force passes; the first picture queued is the
  // accepted start picture (re-accepted after a flush or a second Configure)
  const bool txShut = m_txGate.engaged && m_txGate.shut;
  if (txShut && !m_txGate.accepted)
  {
    m_txGate.accepted = true;
    m_txGate.acceptedPts = picture.pts;
    m_txHoldsDecoder = true;
    if (txAccepted)
      *txAccepted = true;
    txLog.lines.push_back(StringUtils::Format(
        "TXGATE accepted set={} pts {:.3f} (C {}, epoch {})", m_txGateGen.load(),
        picture.pts / DVD_TIME_BASE, CPresentationCoordinator::PublishedStateName(),
        aml_presenter_epoch()));
  }
  if (txShut)
  {
    forceGen = -1;
    wait = false;
  }
#endif
  // a stream worker does not wait: the tick that takes the picture clears the
  // force and wakes it
  if (forceGen >= 0)
  {
    m_forceNext = true;
    m_forceGen = forceGen;
  }
  else if (wait)
  {
    m_forceNext = true;
    XbmcThreads::EndTime<> endtime(200ms);
    while (m_presentstep == PRESENT_READY)
    {
      PresentWait(lock, 20ms);
      if(endtime.IsTimePast() || bStop)
      {
        if (!bStop)
        {
          CLog::Log(LOGWARNING, "CRenderManager::AddVideoPicture - timeout waiting for render");
        }
        break;
      }
    }
    m_forceNext = false;
  }

  return true;
}

void CRenderManager::AddOverlay(std::shared_ptr<CDVDOverlay> o, double pts, int depth)
{
  int idx;
  {
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock(m_presentlock);
    if (m_free.empty())
      return;
    idx = m_free.front();
  }
  std::unique_lock lock(m_datalock);
  m_overlays.AddOverlay(std::move(o), pts, idx, depth);
}

bool CRenderManager::OverlaysTravel() const
{
  return V27On() && m_presenterMode;
}

bool CRenderManager::Supports(ERENDERFEATURE feature) const
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->Supports(feature);
  else
    return false;
}

bool CRenderManager::Supports(ESCALINGMETHOD method) const
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->Supports(method);
  else
    return false;
}

void CRenderManager::SetWorkerWakeFd(int fd)
{
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock(m_presentlock);
  m_workerWakeFd = fd;
}

// under m_presentlock
void CRenderManager::NotifyWorker()
{
  if (m_workerWakeFd >= 0)
  {
    const uint64_t one = 1;
    [[maybe_unused]] ssize_t n = write(m_workerWakeFd, &one, sizeof(one));
  }
}

bool CRenderManager::ForcedPictureTaken(int gen) const
{
  return m_forceDoneGen == gen;
}

void CRenderManager::CancelForce(int gen)
{
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock(m_presentlock);
  if (m_forceGen == gen)
  {
    m_forceNext = false;
    m_forceGen = -1;
  }
}

int CRenderManager::TryGetBuffer(std::chrono::milliseconds& retryIn, bool releaseOverlays)
{
  retryIn = 0ms;
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock(m_presentlock);

  // as WaitForBuffer: with the GUI not rendering, pictures are discarded at
  // the clock (its wait becomes the caller's retry)
  // 5.V3-6: with the latch on only RM's teardown marker; main's power state is not read.
  // It is always true on Amlogic (no DPMS manager in CWinSystemAmlogic); a winsystem
  // with DPMS would need its power state published to V before taking this
  const bool tickPath = V36On();
  if (!tickPath)
    MAINCOUPLING("GetRenderGUI");
  if (!m_bRenderGUI || (!tickPath && !g_application.GetRenderGUI()))
  {
    m_bRenderGUI = false;
    double presenttime = 0;
    double clock = m_dvdClock.GetClock();
    if (!m_queued.empty())
    {
      int idx = m_queued.front();
      presenttime = m_Queue[idx].pts;
    }
    else
      presenttime = clock + 0.02;

    auto sleeptime = std::chrono::milliseconds(static_cast<int>((presenttime - clock) * 1000));
    if (sleeptime < 0ms)
      sleeptime = 0ms;
    sleeptime = std::min(sleeptime, 20ms);
    if (sleeptime > 0ms)
    {
      retryIn = sleeptime;
      return -1;
    }
    DiscardBuffer();
    return 0;
  }

  if (m_free.empty())
    return -1;

  const int level = m_queued.size() + m_discard.size();
  const int index = m_free.front();
  lock.unlock();

  if (releaseOverlays)
    m_overlays.Release(index);
  return level;
}

int CRenderManager::WaitForBuffer(volatile std::atomic_bool& bStop,
                                  std::chrono::milliseconds timeout,
                                  bool releaseOverlays)
{
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock(m_presentlock);

  // check if gui is active and discard buffer if not
  // this keeps videoplayer going
  // 5.V3-6: with the latch on only RM's teardown marker; main's power state is not read
  const bool tickPath = V36On();
  if (!tickPath)
    MAINCOUPLING("GetRenderGUI");
  if (!m_bRenderGUI || (!tickPath && !g_application.GetRenderGUI()))
  {
    m_bRenderGUI = false;
    double presenttime = 0;
    double clock = m_dvdClock.GetClock();
    if (!m_queued.empty())
    {
      int idx = m_queued.front();
      presenttime = m_Queue[idx].pts;
    }
    else
      presenttime = clock + 0.02;

    auto sleeptime = std::chrono::milliseconds(static_cast<int>((presenttime - clock) * 1000));
    if (sleeptime < 0ms)
      sleeptime = 0ms;
    sleeptime = std::min(sleeptime, 20ms);
    PresentWait(lock, sleeptime);
    DiscardBuffer();
    return 0;
  }

  XbmcThreads::EndTime<> endtime{timeout};
  while(m_free.empty())
  {
    PresentWait(lock, std::min(50ms, timeout));
    if (endtime.IsTimePast() || bStop)
    {
      return -1;
    }
  }

  // only this thread takes m_free's front, so the slot stays free unlocked
  const int level = m_queued.size() + m_discard.size();
  const int index = m_free.front();
  // the overlay lock is held across overlay drawing; don't make the
  // presentation tick wait behind it
  lock.unlock();

  // make sure overlay buffer is released, this won't happen on AddOverlay
  if (releaseOverlays)
    m_overlays.Release(index);

  // return buffer level
  return level;
}

void CRenderManager::CSampleOffsetStats::Add(double us, bool guiRendered)
{
  m_last = guiRendered ? 1 : 0;
  Bucket& b = m_bucket[m_last];
  if (!b.n || us < b.min)
    b.min = us;
  if (!b.n || us > b.max)
    b.max = us;
  b.n++;
  b.sum += us;
  b.sumSq += us * us;
  if (++m_total < 1200)
    return;
  auto fmt = [](const Bucket& k) {
    if (!k.n)
      return std::string("n=0");
    const double mean = k.sum / k.n;
    const double sd = std::sqrt(std::max(0.0, k.sumSq / k.n - mean * mean));
    return StringUtils::Format("n={} mean={:.0f}us sd={:.0f}us min={:.0f}us max={:.0f}us phase={:.2f}ms",
                               k.n, mean, sd, k.min, k.max,
                               k.phaseN ? k.phaseSum / k.phaseN / 1000.0 : 0.0);
  };
  CLog::Log(LOGINFO, "real_player X (poll return -> clock sample): gui idle [{}] | gui rendered [{}]",
            fmt(m_bucket[0]), fmt(m_bucket[1]));
  *this = CSampleOffsetStats();
}

void CRenderManager::CSampleOffsetStats::AddPhase(double err)
{
  m_bucket[m_last].phaseN++;
  m_bucket[m_last].phaseSum += err;
}

void CRenderManager::PrepareNextRender(int64_t vblankNs,
                                       const STickTiming* timing,
                                       const SMainLatency* mainLatency)
{
  if (m_queued.empty())
  {
    CLog::Log(LOGERROR, "CRenderManager::PrepareNextRender - asked to prepare with nothing available");
    m_presentstep = PRESENT_IDLE;
    m_presentevent.notifyAll();
    return;
  }

#if defined(HAS_LIBAMCODEC)
  // 5.E2-6 (D2, r1 M3): an engaged, shut gate selects nothing and feeds no clock-sync phase;
  // the pre-roll show (D6) is its own branch: the accepted start picture, once, when C read CN's
  // state committed and the display not lost
  if (m_txGate.engaged && m_txGate.shut)
  {
    if (m_forceNext && !m_txGate.forceRefusedLogged)
    {
      m_txGate.forceRefusedLogged = true;
      TxLogLocked(StringUtils::Format("TXGATE forced picture refused set={} (force gen {})",
                                      m_txGateGen.load(), m_forceGen));
    }
    if (m_txPrerollDue && m_txGate.accepted && !m_txGate.prerollShown)
    {
      const int idx = m_queued.front();
      // 5.E2-11 D3.3: re-armed on an empty queue: the head now
      if (m_txGate.reshowE >= 0 && m_txGate.acceptedPts == DVD_NOPTS_VALUE)
        m_txGate.acceptedPts = m_Queue[idx].pts;
      if (m_Queue[idx].pts != m_txGate.acceptedPts)
      {
        if (!m_txGate.prerollMismatchLogged)
        {
          m_txGate.prerollMismatchLogged = true;
          TxLogLocked(StringUtils::Format(
              "TXGATE pre-roll skipped set={}: queue head pts {:.3f} is not the accepted {:.3f}",
              m_txGateGen.load(), m_Queue[idx].pts / DVD_TIME_BASE,
              m_txGate.acceptedPts / DVD_TIME_BASE));
        }
        return;
      }
      m_txGate.prerollShown = true;
      if (m_txGate.reshowE >= 0)
      {
        TxLogLocked(StringUtils::Format(
            "TXGATE pre-roll re-shown set={} e={}: the head {:.3f} idx {} after idx {} (start "
            "picture {:.3f} not re-queued)",
            m_txGateGen.load(), m_txGate.reshowE, m_Queue[idx].pts / DVD_TIME_BASE, idx,
            m_presentsource, m_txGate.reshowStartPts / DVD_TIME_BASE));
        m_txGate.reshowE = -1;
      }
      // review L6: the epoch of the tick that selects it, whatever releases it
      m_txGate.prerollEpoch = m_txTickEpoch;
      m_txPrerollThisTick = true;
      m_txFirstRelease = true;
      m_presentstep = PRESENT_FLIP;
      if (m_presentsource != -1)
        m_discard.push_back(m_presentsource);
      m_presentsource = idx;
      m_queued.pop_front();
      m_presentpts = m_Queue[m_presentsource].pts - m_displayLatency;
      m_presentevent.notifyAll();
      m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());
    }
    return;
  }
#endif

  if (!m_showVideo && !m_forceNext)
    return;

  const double frameOnScreen = m_dvdClock.GetClock();
  double frameLatencyAdjustment = 0.0;
  if (vblankNs < 0)
  {
    if (const int64_t pollUs = aml_poll_return_us())
    {
      const double x = static_cast<double>(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count() -
          pollUs);
      if (x >= 0.0 && x < 60000.0)
        m_sampleOffset.Add(x, aml_last_present_rendered());
    }
    if (mainLatency && mainLatency->atNs > 0)
    {
      // the reading taken before m_presentlock, aged to now: the same value the query would give
      // here, and stale past 100 ms as the query's own rule
      if (mainLatency->ms > 0.0f)
      {
        struct timespec now = {};
        clock_gettime(CLOCK_MONOTONIC, &now);
        const int64_t nowNs = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
        const double aged =
            static_cast<double>(mainLatency->ms) +
            static_cast<double>(std::max<int64_t>(0, nowNs - mainLatency->atNs)) / 1000000.0;
        frameLatencyAdjustment = aged <= 100.0 ? aged : 0.0;
      }
    }
    else
      frameLatencyAdjustment =
          static_cast<double>(CServiceBroker::GetWinSystem()->GetFrameLatencyAdjustment());
  }
  else
  {
    struct timespec now = {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const int64_t nowNs = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
    const int64_t sinceNs = nowNs - vblankNs;
    // the vblank time frame selection assumed: the shadow reference anchors on it
    m_prepareAnchorNs = nowNs;
    if (vblankNs > 0 && sinceNs >= 0 && sinceNs <= 100000000)
    {
      m_prepareAnchorNs = vblankNs;
      frameLatencyAdjustment = static_cast<double>(sinceNs) / 1000000.0;
      m_sampleOffset.Add(static_cast<double>(sinceNs) / 1000.0, aml_last_present_rendered());
    }
  }
  const double frametime = 1.0 / static_cast<double>(TimingFps(timing)) * DVD_TIME_BASE;
  // A frame shorter than a vblank (48p at 24 Hz, 50p at 25 Hz): selection
  // centres on half a frame and the phase repeats with the frame. On half a
  // vblank the next frame sat on the threshold and the frame shown flipped
  // between neighbours (Turbo 3D at 47.95 on 23.976 Hz).
  // The pictures' own duration, not the stream rate: interlaced content is
  // configured at its field rate, its frames twice as long.
  double phaseFold = frametime;
  const double pictureDuration = m_pictureDuration.load();
  if (pictureDuration > 0.0 && aml_presentation_validated())
    phaseFold = std::min(frametime, pictureDuration);
  // a phase measured on another fold is not this one's (judged on the pictures' own duration,
  // which a framerate change clears until the next picture)
  if (pictureDuration > 0.0)
  {
    if (m_clockSync.m_fold > 0.0 && std::abs(phaseFold - m_clockSync.m_fold) > 1.0)
    {
      CLog::Log(LOGINFO, "RenderManager: phase fold {:.3f} -> {:.3f} ms, the phase is measured again",
                m_clockSync.m_fold / 1000.0, phaseFold / 1000.0);
      m_clockSync.Reset();
      m_dvdClock.ResetVsyncAdjust();
    }
    m_clockSync.m_fold = phaseFold;
  }

  m_displayLatency =
      DVD_MSEC_TO_TIME(TimingLatencyMs(timing) - m_videoDelay - frameLatencyAdjustment);

  const bool isPaused = m_dvdClock.IsPaused();
  // A hardware-plane renderer cannot take back a released frame, so a pause keeps
  // the display latency (xbmc/xbmc #29406) - except during a display reset, where
  // nothing may reach the plane while the TV relocks.
  const bool keepLatency =
      !m_displayLost && m_pRenderer && m_pRenderer->VideoBypassesFramebuffer();
  double renderPts = frameOnScreen;
  // ISS27-D2: a starvation's pause keeps none: the frames after the held clock arrive after the
  // freeze and were never out, so the screen holds the clock's frame until the resume
  const bool starveHold = isPaused && m_dvdClock.StarveHold();
  if ((!isPaused || keepLatency) && !starveHold)
    renderPts += m_displayLatency;

  const double nextFramePts =
      m_dvdClock.GetClockSpeed() < 0 ? renderPts : m_Queue[m_queued.front()].pts;
  if (!starveHold)
    m_starveHoldLogged = false;
  else if (!m_starveHoldLogged && nextFramePts > renderPts &&
           nextFramePts <= renderPts + m_displayLatency)
  {
    m_starveHoldLogged = true;
#if defined(HAS_LIBAMCODEC)
    GRAPHICSTICK::GTLogF(
        LOGINFO,
        "STARVE hold: frame {:.3f} held back at the held clock {:.3f} (the display "
        "latency would release it)",
        nextFramePts / DVD_TIME_BASE, frameOnScreen / DVD_TIME_BASE);
#endif
  }

  bool syncOffCentred = false;
  double syncOffMargin = 0.0;
  if (m_clockSync.m_enabled)
  {
    double err = fmod(renderPts - nextFramePts, phaseFold);
    // ★ err is a CIRCULAR quantity sampled on (-frametime, +frametime). When the
    // phase sits near a fmod discontinuity the samples split between two branches
    // one frametime apart, and their LINEAR mean is then a mixing fraction that
    // sweeps the range as the split ratio shifts - measured on am9pro sweeping
    // ~64x faster than the true phase moves. CAudioSinkAE::GetClock() adds the
    // negated mean to the clock audio syncs against, so audio chases the sweep
    // and CDVDClock::ErrorAdjust "corrects" by moving video a whole frame: the
    // S6 drift/jolt cycle. Unwrap each sample onto the branch nearest a
    // persistent reference so the mean is the cluster centre, not a mixture.
    // The reference is seeded from the first sample of the session (so the
    // no-straddle case is bit-identical to the plain mean) and then follows the
    // window means; it must persist across windows - re-seeding per window would
    // make the branch choice a per-window coin flip in the straddle case and
    // flap frame selection by a whole frame every window.
    // See docs/s6_truehd_av_drift.md (samurihl tree, not Kodi's docs/).
    // The clock drops its phase when sync goes off (display lost), on a seek,
    // pause or clock reset, and its phase generation changes: seed it again,
    // and start a fresh window, reference and seed, since the samples taken
    // before belong to the old phase. A value measured across a drop is
    // refused by the clock (the generation it carries is stale).
    m_clockSync.m_idleMoves = 0;
    // The clock publishes the phase to audio reduced to within about half a
    // frame, so audio may hold it a whole frame from the renderer's unwrapped
    // value: every value frame selection uses goes on audio's branch, or the
    // picture runs a frame early or late against the audio (measured am9pro:
    // -33.4 ms against audio's +8.3 ms after a resume, the picture 42 ms ahead
    // until the next pause).
    const auto onAudioBranch = [&](double value)
    {
      bool published = false;
      m_dvdClock.GetVsyncPhaseGeneration(published);
      if (!published)
        return value;
      return value -
             phaseFold * std::round((value + m_dvdClock.GetVsyncAdjust()) / phaseFold);
    };
    bool clockHasPhase = false;
    const unsigned int phaseGeneration = m_dvdClock.GetVsyncPhaseGeneration(clockHasPhase);
    if (phaseGeneration != m_clockSync.m_phaseGeneration)
    {
      m_clockSync.m_phaseGeneration = phaseGeneration;
      m_clockSync.m_error = 0;
      m_clockSync.m_errCount = 0;
      m_clockSync.m_refValid = false;
      // a phase carried across a pause needs no seed (and a seed a moment
      // after the resume would step it under the audio's landing): the first
      // window replaces it
      m_clockSync.m_adjustSeeded = clockHasPhase;
      m_clockSync.m_seedSum = 0;
      m_clockSync.m_seedCount = 0;
      m_clockSync.m_seedPrevValid = false;
    }
    const bool seed = !m_clockSync.m_adjustSeeded && !isPaused && !m_displayLost;
    if (!seed)
    {
      m_clockSync.m_seedSum = 0;
      m_clockSync.m_seedCount = 0;
      m_clockSync.m_seedPrevValid = false;
    }
    // a phase the clock carried (across a pause) seeds the reference
    if (m_clockSync.m_errCount == 0 && !m_clockSync.m_refValid && clockHasPhase)
    {
      m_clockSync.m_ref = -m_dvdClock.GetVsyncAdjust();
      m_clockSync.m_refValid = true;
      m_clockSync.m_syncOffset = m_clockSync.m_ref;
    }
    if (m_clockSync.m_errCount == 0 && !m_clockSync.m_refValid)
    {
      m_clockSync.m_ref = err;
      m_clockSync.m_refValid = true;
    }
    else
      err -= phaseFold * std::round((err - m_clockSync.m_ref) / phaseFold);
    m_sampleOffset.AddPhase(err);
    // Give the audio clock the phase before the first window completes (~31
    // frames): a passthrough start sync that lands without it keeps the
    // missing phase (up to half a frame) for the rest of playback. A paused
    // clock or a lost display gives no phase. Frame selection (m_syncOffset)
    // takes the seed too, so it selects on the phase audio lands against.
    // The phase moves over the first frames after a start (measured am9pro:
    // ramps of 3-6 ms over 5-10 frames, then +/-0.5 ms per frame), so seed
    // once it has settled, by the rule the audio start sync uses: means over
    // blocks as long as its 100 ms measurement window, two consecutive blocks
    // agreeing within its 1 ms landing band. A phase that never settles gets
    // the first window's mean below.
    bool seeded = false;
    if (seed)
    {
      const int blockFrames =
          std::max(2, static_cast<int>(std::ceil(DVD_MSEC_TO_TIME(100) / frametime)));
      m_clockSync.m_seedSum += err;
      if (++m_clockSync.m_seedCount >= blockFrames)
      {
        const double mean = m_clockSync.m_seedSum / m_clockSync.m_seedCount;
        m_clockSync.m_seedSum = 0;
        m_clockSync.m_seedCount = 0;
        if (m_clockSync.m_seedPrevValid &&
            std::abs(mean - m_clockSync.m_seedPrev) <= DVD_MSEC_TO_TIME(1))
        {
          m_clockSync.m_adjustSeeded = true;
          m_clockSync.m_seedPrevValid = false;
          m_dvdClock.SetVsyncAdjust(-mean, phaseGeneration);
          seeded = true;
          m_clockSync.m_ref = onAudioBranch(m_clockSync.m_ref);
          m_clockSync.m_syncOffset = onAudioBranch(mean);
        }
        else
        {
          m_clockSync.m_seedPrev = mean;
          m_clockSync.m_seedPrevValid = true;
        }
      }
    }
    // A paused clock stands still against a running display: its samples
    // measure how long the pause has lasted, not the display phase. Publishing
    // them moved the phase while paused (measured am9pro: 2.6 -> -6.8 ms) and
    // left the resume's side hint on that value.
    if (!isPaused)
    {
      m_clockSync.m_error += err;
      m_clockSync.m_errCount ++;
      if (seeded)
      {
        // the first window then averages settled samples only, and does not
        // step the phase the seed gave
        m_clockSync.m_error = 0;
        m_clockSync.m_errCount = 0;
      }
      if (m_clockSync.m_errCount > 30)
      {
        double average = m_clockSync.m_error / m_clockSync.m_errCount;
        // after a grid landing (phase published, not measured): the windows
        // verify it, and a departure is logged once before it is published
        double landed = 0.0;
        if (m_dvdClock.GetGridLanding(phaseGeneration, landed))
        {
          const double departure = std::abs(-onAudioBranch(average) - landed);
          if (m_clockSync.m_landingGeneration != phaseGeneration)
          {
            m_clockSync.m_landingGeneration = phaseGeneration;
            m_clockSync.m_landingDeparted = false;
            CLog::Log(LOGINFO, "RenderManager: phase after a grid landing {:+.3f} ms (published {:+.3f})",
                      -onAudioBranch(average) / 1000.0, landed / 1000.0);
          }
          if (departure > DVD_MSEC_TO_TIME(1) && !m_clockSync.m_landingDeparted)
          {
            m_clockSync.m_landingDeparted = true;
            CLog::Log(LOGWARNING,
                      "RenderManager: phase moved {:+.3f} ms from its grid landing's {:+.3f}",
                      -onAudioBranch(average) / 1000.0, landed / 1000.0);
          }
        }
        m_dvdClock.SetVsyncAdjust(-average, phaseGeneration);
        average = onAudioBranch(average);
        m_clockSync.m_syncOffset = average;
        m_clockSync.m_error = 0;
        m_clockSync.m_errCount = 0;

        // Track the cluster with the reference, wrapped back onto the raw sample
        // range (-frametime, +frametime) so a slowly rotating phase cannot walk
        // it (and the unwrapped means with it) arbitrarily far from zero.
        double ref = average;
        if (!std::isfinite(ref))
          ref = 0; // never let a poisoned value stick in the persistent reference
        else if (ref <= -phaseFold)
          ref += phaseFold;
        else if (ref > phaseFold)
          ref -= phaseFold;
        m_clockSync.m_ref = ref;
        m_clockSync.m_adjustSeeded = true;
      }
    }
    if (!isPaused)
      renderPts += phaseFold / 2 - m_clockSync.m_syncOffset;
  }
  else
  {
    // frames shown without sync on a live display only
    if (m_displayLost)
      m_clockSync.m_disabledFrames = 0;
    else if (!isPaused)
      m_clockSync.m_disabledFrames++;
    m_dvdClock.ClearVsyncAdjust(false);
    // Selection centres here too, as with sync: the newest due frame, none
    // early or late, the frame shown the one nearest the clock (rates that
    // don't match: within half a vblank either side, not up to two behind).
    // A fixed pulldown (23.976 on 59.94: 2:3) puts the clock at `den` points
    // a vblank/den apart against the frames, and a start on the grid puts one
    // on half a vblank, where jitter picked the 2:3 alignment and flipped it
    // mid-play. With den even the margin moves off it by half a spacing, to
    // the alignment with the picture early rather than the sound. Pictures
    // shorter than a vblank centre on half a picture, as with sync.
    if (m_presenterMode && pictureDuration > 0.0 && aml_presentation_validated())
    {
      syncOffMargin = phaseFold / 2;
      const double ratio = pictureDuration / frametime;
      for (int den = 1; den <= 5; den++)
      {
        const double cycles = ratio * den;
        if (std::abs(cycles - std::round(cycles)) < 0.0005 * den)
        {
          if (std::lround(phaseFold * den / frametime) % 2 == 0)
            syncOffMargin += frametime / (2 * den);
          break;
        }
      }
      if (!isPaused)
      {
        renderPts += syncOffMargin;
        syncOffCentred = true;
      }
    }
  }

  // A start the clock has yet to make (held for it, or in a scheduled start's
  // lead): the latency kept while paused would select frames up to the display
  // latency ahead of a clock that has not started, and they would be on
  // screen, ahead of the audio, when it does (measured: at 23.976 Hz the first
  // two frames lost and the picture two frames ahead at the start). Select by
  // the clock at the instant the frame will be on screen.
  int64_t startNs = 0;
  double startClock = 0.0;
  if (m_dvdClock.GetPendingStart(startNs, startClock))
  {
    double clockOnScreen = startClock;
    if (startNs)
    {
      struct timespec now = {};
      clock_gettime(CLOCK_MONOTONIC, &now);
      const int64_t nowNs = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
      const int64_t onScreenNs =
          (vblankNs > 0 ? vblankNs : nowNs) +
          std::llround((TimingLatencyMs(timing) - m_videoDelay) * 1000000.0);
      clockOnScreen += static_cast<double>(std::max<int64_t>(0, onScreenNs - startNs)) / 1000.0;
    }
    renderPts = clockOnScreen + (syncOffMargin > 0.0 ? syncOffMargin : phaseFold / 2);
    m_startGate = true;
  }
  else if (m_startGate)
  {
    bool published = false;
    m_dvdClock.GetVsyncPhaseGeneration(published);
    if (published || !m_clockSync.m_enabled)
      m_startGate = false;
  }

#if defined(HAS_LIBAMCODEC)
  GTLOG_FC(LOGDEBUG, LOGAVTIMING,
           "frameOnScreen: {:.3f} renderPts: {:.3f} nextFramePts: {:.3f} -> diff: {:.3f}  render: {:d} "
           "forceNext: {:d}",
           frameOnScreen / DVD_TIME_BASE, renderPts / DVD_TIME_BASE, nextFramePts / DVD_TIME_BASE,
           (renderPts - nextFramePts) / DVD_TIME_BASE, renderPts >= nextFramePts, m_forceNext);
#else
  CLog::LogFC(LOGDEBUG, LOGAVTIMING,
              "frameOnScreen: {:.3f} renderPts: {:.3f} nextFramePts: {:.3f} -> diff: {:.3f}  render: {:d} "
              "forceNext: {:d}",
              frameOnScreen / DVD_TIME_BASE, renderPts / DVD_TIME_BASE, nextFramePts / DVD_TIME_BASE,
              (renderPts - nextFramePts) / DVD_TIME_BASE, renderPts >= nextFramePts, m_forceNext);
#endif

  bool combined = false;
  if (m_presentsourcePast >= 0)
  {
    m_discard.push_back(m_presentsourcePast);
    m_presentsourcePast = -1;
    combined = true;
  }

  // The presenter releases straight to the video plane: no queue absorbs a
  // frame released late or early, it is shown late or early. Once selection
  // is centred on audio's phase, a due frame has half a frame of margin either
  // side, so the newest due frame is shown at once and none before it is due
  // (measured am9pro: a one-vsync display hold left the picture a frame
  // behind the audio for 7 vsyncs; at 25p on 50 Hz the early release below
  // put every frame on screen a display period, 20 ms, ahead of the audio).
  bool centred = m_presenterMode && syncOffCentred;
  if (m_presenterMode && m_clockSync.m_enabled && !isPaused)
  {
    bool published = false;
    m_dvdClock.GetVsyncPhaseGeneration(published);
    centred = published &&
              std::abs(m_clockSync.m_syncOffset + m_dvdClock.GetVsyncAdjust()) < phaseFold / 4;
  }

  if (renderPts >= nextFramePts || m_forceNext)
  {
    // see if any future queued frames are already due
    auto iter = m_queued.begin();
    int idx = *iter;
    int lateframes = 0;

    // the slot for rendering in time is [pts .. (pts + frametime)]
    // renderer/drivers have internal queues, being slightly late here does not mean that
    // we are really late. The likelihood that we recover decreases the greater m_lateframes
    // get. Skipping a frame is easier than having decoder dropping one (lateframes > 10)
    // m_lateframes is not modified in the loop below, so the relaxation is hoisted.
    constexpr double lateWindow = 0.98;
    // a frame shown late is shown late on the presenter's plane (see centred)
    const double x = centred ? 0 : (m_lateframes <= 6) ? lateWindow : 0;

    while (iter != m_queued.end())
    {
      if (renderPts < m_Queue[*iter].pts + x * frametime)
        break;
      // Count lateness against the FIXED window, never the relaxed one. Once
      // m_lateframes passes 6, x becomes 0 and the test above is the exact negation
      // of the enclosing `renderPts >= nextFramePts`, so counting with it makes the
      // counter self-sustaining: lateframes is then >= 1 on every pass, the reset at
      // `else m_lateframes = 0` below becomes unreachable, and the renderer's late
      // tolerance stays permanently halved (skip at 1.0 instead of 1.98 frametime),
      // throwing away the driver-queue slack this window exists to provide.
      // A single +m_frameTime CDVDClock::ErrorAdjust is enough to trigger it; only a
      // later negative correction, a display reset or a Configure would clear it.
      if (renderPts >= m_Queue[*iter].pts + lateWindow * frametime)
        lateframes++;
      idx = *iter;
      ++iter;
    }

    // skip late frames
    while (m_queued.front() != idx)
    {
      m_presentsourcePast = m_queued.front();
      m_queued.pop_front();

      if (m_presentsourcePast >= 0)
      {
        m_discard.push_back(m_presentsourcePast);
        m_QueueSkip++;
        m_presentsourcePast = -1;
      }
    }

    if (m_displayReset.exchange(false))
    {
      m_QueueSkip = 0;
      m_lateframes = 0;
    }

    if (lateframes)
      m_lateframes += lateframes;
    else
      m_lateframes = 0;

    m_presentstep = PRESENT_FLIP;
    if (m_presentsource != -1)
      m_discard.push_back(m_presentsource);
    m_presentsource = idx;
    m_queued.pop_front();
    m_presentpts = m_Queue[m_presentsource].pts - m_displayLatency;
    m_presentevent.notifyAll();

    m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());
  }
  else if (!combined && !centred && !m_startGate && renderPts > (nextFramePts - frametime))
  {
    m_lateframes = 0;
    m_presentstep = PRESENT_FLIP;
    m_presentsourcePast = m_presentsource;
    m_presentsource = m_queued.front();
    m_queued.pop_front();
    m_presentpts = m_Queue[m_presentsource].pts - m_displayLatency - frametime / 2;
    m_presentevent.notifyAll();
  }
}

void CRenderManager::DiscardBuffer()
{
  STxLog txLog; // 5.E2-6: after the lock
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock2(m_presentlock);
#if defined(HAS_LIBAMCODEC)
  // 5.E2-6 (review M1): a seek, a BD jump, VC_FLUSHED/VC_REOPEN discard here: the start picture
  // is re-accepted
  TxReacceptLocked("discard", txLog);
#endif

  while(!m_queued.empty())
  {
    m_discard.push_back(m_queued.front());
    m_queued.pop_front();
  }

  if(m_presentstep == PRESENT_READY)
    m_presentstep = PRESENT_IDLE;
  m_presentevent.notifyAll();
}

bool CRenderManager::GetStats(int &lateframes, double &pts, int &queued, int &discard)
{
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock lock(m_presentlock);
  lateframes = m_lateframes / 10;
  pts = m_presentpts;
  queued = m_queued.size();
  discard  = m_discard.size();
  return true;
}

bool CRenderManager::GetResumePts(double& pts, double& maxStep, double* frameTime)
{
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock);
  if (m_renderState != STATE_CONFIGURED || m_vConfiguring || m_fps <= 0.0f)
    return false;
  const double frametime = DVD_TIME_BASE / static_cast<double>(m_fps);
  if (frameTime)
    *frameTime = frametime;
  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock presentLock(m_presentlock);
  if (!m_queued.empty())
    pts = m_Queue[m_queued.front()].pts;
  else if (m_presentsource >= 0)
    pts = m_Queue[m_presentsource].pts + frametime;
  else
    return false;
  // paused, frames up to a vsync past the clock on screen are released
  float timingFps = m_timingFps.load();
#if defined(HAS_LIBAMCODEC)
  // 5.V2-4b: the last committed mode's
  if (m_composing)
    timingFps = ComposeNow().fps;
#endif
  const double vsync = DVD_TIME_BASE / static_cast<double>(timingFps);
  maxStep = m_displayLatency + vsync + frametime + DVD_MSEC_TO_TIME(5);
  return pts != DVD_NOPTS_VALUE;
}

void CRenderManager::CheckEnableClockSync(const STickTiming* timing)
{
  // refresh rate can be a multiple of video fps
  double diff = 1.0;
  bool refClockRunning = false;

  if (m_fps != 0)
  {
    double fps = static_cast<double>(m_fps);
    double refreshrate, clockspeed;
    int missedvblanks;
    refClockRunning = m_dvdClock.GetClockInfo(missedvblanks, clockspeed, refreshrate);
    if (refClockRunning)
    {
      fps *= clockspeed;
    }

    diff = static_cast<double>(TimingFps(timing)) / fps;
    if (diff < 1.0)
      diff = 1.0 / diff;

    // Calculate distance from nearest integer proportion
    diff = std::abs(std::round(diff) - diff);
  }

  // a lost display takes its phase with it; the next one is seeded on return
  if (m_displayLost)
    m_dvdClock.LoseVsyncAdjust();

  // Only phase-center flips / quantize audio corrections to vsync when the AML
  // hardware-vsync reference clock is actually driving CDVDClock. With the
  // clock on system time the fmod-phase average in PrepareNextRender is noise
  // and SetVsyncAdjust would quantize against a cadence nothing is locked to.
  if (refClockRunning && diff < 0.0005)
  {
    m_clockSync.m_enabled = true;
    // A phase is pending but no frame is being prepared (a still, or no video
    // queued): nothing will publish it soon, so a passthrough start must not
    // wait for it. Counted only while pending, from the drop on.
    if (!m_dvdClock.IsVsyncAdjustPending() || m_displayLost || m_dvdClock.IsPaused())
      m_clockSync.m_idleMoves = 0;
    else if (++m_clockSync.m_idleMoves > 31)
      m_dvdClock.SettleVsyncAdjust();
  }
  else
  {
    m_clockSync.m_enabled = false;
    // No phase is coming once the reference clock runs and the rates do not
    // match, or after a window's worth of frames without sync (reference
    // clock off); a relocking display may still enable it.
#if defined(HAS_LIBAMCODEC)
    const bool refClockOff =
        !OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_USE_DISPLAY_AS_CLOCK);
#else
    const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    const bool refClockOff =
        settings && !settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_USE_DISPLAY_AS_CLOCK);
#endif
    m_dvdClock.ClearVsyncAdjust(refClockOff ||
                                (!m_displayLost && (refClockRunning ||
                                                    m_clockSync.m_disabledFrames > 31)));
  }

  m_dvdClock.SetClockSyncEnabled(m_clockSync.m_enabled);
  m_playerPort->UpdateClockSync(m_clockSync.m_enabled);
}

bool CRenderManager::StartCoordinator()
{
#if defined(HAS_LIBAMCODEC)
  unsigned int stops;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    // a stop between the caller's test and here: no attach until the next PreInit
    if (m_coordinator || m_coordinatorStopped)
      return false;
    stops = m_coordinatorStops;
  }
  // presentation #4: the last stop's detach is done (and C's references from it gone) before C
  // can tick this manager again: its next PresentTick would drop them on C
  // review L5: on V (V24On, at a configure) nothing of C's is destroyed: main releases it
  FinishCDetach(!CServiceBroker::GetAppMessenger()->IsProcessThread());
  CPresentationCoordinator* coordinator = CPresentationCoordinator::Get();
  const bool delivers = coordinator && coordinator->AttachVideo(this);
  // V tests both under m_statelock (5.V2-4); a retry runs on V's configure, beside a stop on main.
  // The detach runs after the lock (the coordinator takes m_videoMutex before m_statelock)
  bool keep;
  {
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    keep = delivers && m_coordinatorStops == stops;
    if (keep)
    {
      m_coordinator = coordinator;
      m_coordinatorDelivers = true;
    }
  }
  if (coordinator && !keep)
    coordinator->DetachVideo(this);
  return keep;
#else
  return false;
#endif
}

void CRenderManager::StopCoordinator()
{
#if defined(HAS_LIBAMCODEC)
  CPresentationCoordinator* coordinator;
  bool presenter;
  {
    // 5.V2-4: V tests both under m_statelock; the detach runs after it (the coordinator takes
    // m_videoMutex before m_statelock)
    std::unique_lock<CRMTrackedSection> lock(m_statelock, std::defer_lock);
    if (V24On())
    {
      MAINCOUPLING_ACCESSOR("RM m_statelock");
      lock.lock();
    }
    coordinator = m_coordinator;
    m_coordinator = nullptr;
    m_coordinatorDelivers = false;
    m_coordinatorStopped = true;
    ++m_coordinatorStops;
    presenter = m_presenterMode;
  }
  if (coordinator)
    DetachFromCoordinator(coordinator);
  if (presenter)
    aml_set_video_presenter_active(false);
#endif
}

void CRenderManager::DetachFromCoordinator([[maybe_unused]] CPresentationCoordinator* coordinator)
{
#if defined(HAS_LIBAMCODEC)
  // presentation #4 (I1): main never waits for C's step at a stop. Owed before the request, so
  // C's note at its step's end always finds it
  m_detachOwed = true;
  if (coordinator->RequestDetachVideo(this))
    m_detachOwed = false;
  else
    GRAPHICSTICK::GTLogF(LOGINFO, "RMDETACH left to C's step");
#endif
}

void CRenderManager::FinishCDetach(bool keepForMain)
{
#if defined(HAS_LIBAMCODEC)
  if (m_detachOwed && !m_cDetached)
  {
    // C's step has not ended since the stop: only then is this a wait on C (one step, after a
    // whole close and open); the coordinator gone, no step runs
    const int64_t start = SteadyNs();
    if (CPresentationCoordinator* coordinator = CPresentationCoordinator::Get())
      coordinator->DetachVideo(this);
    GRAPHICSTICK::GTLogF(LOGINFO, "RMDETACH finished by a wait of {} us",
                         (SteadyNs() - start) / 1000);
    // without a coordinator nothing notes it: C runs no step
    m_cDetached = true;
  }
#endif
  DrainCLeftovers(keepForMain);
}

void CRenderManager::ShadowReference(SPresentResult& result, bool forced, const STickTiming* timing)
{
  // Phase 4 shadow (docs/presentation_planes_design.md, samurihl tree): what
  // audio would sync to if it followed the screen - the frame released last,
  // advanced from its vblank - against what it syncs to, clock + vsyncAdjust.
  // Measured only; nothing reads it back.
  // The anchor goes with the clock's phase: a pause, seek, display loss or
  // reset drops it, and the next released frame sets it again.
  // A frame forced out by a reconfigure is released without regard to the
  // clock: no anchor until the next one released by it. The presentation
  // reference advances at wall rate, so only normal speed is compared.
  bool hasPhase = false;
  const unsigned int generation = m_dvdClock.GetVsyncPhaseGeneration(hasPhase);
  const bool normalSpeed = std::abs(m_dvdClock.GetClockSpeed() - 1.0) <= 0.01;
  if (!result.playing || generation != m_shadowGeneration || !normalSpeed || forced)
  {
    m_shadowValid = false;
    m_shadowGeneration = generation;
  }
  if (!result.playing || !normalSpeed || forced)
    return;
  if (result.newFrame)
  {
    m_shadowPts = result.pts;
    m_shadowReleaseNs = m_prepareAnchorNs;
    m_shadowValid = true;
  }
  if (!m_shadowValid)
    return;

  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  const int64_t nowNs = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
  const double adjust = m_dvdClock.GetVsyncAdjust();
  const double clock = m_dvdClock.GetClock();
  const double presented =
      m_shadowPts + static_cast<double>(nowNs - m_shadowReleaseNs) / 1000000000.0 * DVD_TIME_BASE -
      DVD_MSEC_TO_TIME(TimingLatencyMs(timing) - m_videoDelay);
  result.shadow = true;
  result.shadowDiff = clock + adjust - presented;
  result.shadowAdjust = adjust;
  result.shadowSynced = m_clockSync.m_enabled;
  result.frametime = DVD_TIME_BASE / static_cast<double>(TimingFps(timing));
}

CRenderManager::SRefusedTicks CRenderManager::NoteRefusedTick(const SPresentTick& tick,
                                                              int64_t nowNs)
{
  SRefusedTicks ended;
  if (m_refused.ticks && m_refused.epoch != tick.epoch)
  {
    ended = m_refused;
    m_refused.ticks = 0;
  }
  if (!m_refused.ticks)
  {
    m_refused.epoch = tick.epoch;
    m_refused.sinceNs = nowNs;
    m_refused.holdSite = tick.holdSite;
    m_refused.holdTid = tick.holdTid;
    m_refused.holdReleaseNs = tick.holdReleaseNs;
  }
  m_refused.ticks++;
  return ended;
}

void CRenderManager::LogRefusedTicks(const SRefusedTicks& refused, int64_t endNs, bool published)
{
  const auto ms = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
  const char* end = published ? "published" : "superseded";
  if (refused.holdSite)
    CLog::Log(LOGINFO,
              "TIMING refused {} ticks / {:.1f} ms for epoch {} (hold {} tid {}), {} {:.1f} ms "
              "after the hold release",
              refused.ticks, ms(endNs - refused.sinceNs), refused.epoch, refused.holdSite,
              refused.holdTid, end, ms(endNs - refused.holdReleaseNs));
  else
    CLog::Log(LOGINFO, "TIMING refused {} ticks / {:.1f} ms for epoch {} (no hold release), {}",
              refused.ticks, ms(endNs - refused.sinceNs), refused.epoch, end);
}

void CRenderManager::LogAheadTicks(const SAheadTicks& ahead, int64_t endNs, const char* end)
{
  CLog::Log(LOGINFO,
            "TIMING {} {} ticks / {:.1f} ms for epoch {} (hold {} tid {}) at {:.6f} Hz "
            "{:.6f} ms, inputs {}{}: {}",
            ahead.commits ? "after-commit" : "ahead-of-main", ahead.ticks,
            static_cast<double>(endNs - ahead.sinceNs) / 1e6, ahead.epoch,
            ahead.holdSite ? ahead.holdSite : "none", ahead.holdTid, ahead.timing.fps,
            ahead.timing.latencyMs, ahead.inputsGen,
            ahead.commits ? StringUtils::Format(" commit {}", ahead.commits) : "", end);
}

#if defined(HAS_LIBAMCODEC)
void CRenderManager::ReencodeOnOutputChange()
{
  const uint64_t epoch = DISPLAYSTATE::TakeReencodeRequest();
  if (!epoch)
    return;
  TestStall("outputchanged", true);
  const char* outcome;
  bool reencoded = false;
  const int64_t startNs = SteadyNs();
  const char* encoding = nullptr;
  const char* locks = "no RM lock";
  if (V23On())
  {
    // the sink read (sysfs) before the lock; ConfigChanged and the new class under m_statelock,
    // as V blocked for the whole re-encode at HEAD; the GL and sysfs with no RM lock (a V
    // reconfigure meanwhile is applied by this pass's Configure)
    const bool isHdrDisplay =
        DISPLAYSTATE::HdrDisplay(CServiceBroker::GetWinSystem()->IsHDRDisplay());
    unsigned int dvOutputMode = 0;
    std::shared_ptr<CBaseRenderer> renderer;
    CRendererAML* aml = nullptr;
    VideoPicture picture;
    {
      MAINCOUPLING_ACCESSOR("RM m_statelock");
      std::unique_lock lock(m_statelock);
      CMainHold hold("B2-8 re-encode");
      if (m_renderState == STATE_CONFIGURED)
        renderer = m_pRenderer;
      aml = dynamic_cast<CRendererAML*>(renderer.get());
      if (!renderer)
        outcome = "not configured, the next picture configures";
      else if (!aml)
        outcome = "not an Amlogic renderer, no GUI encoding";
      else if (!aml->ConfigChanged(m_picture))
        outcome = "encoding current";
      else
      {
        picture.SetParams(m_picture);
        dvOutputMode = aml_dv_get_output_mode();
        aml->StoreGuiEncoding(picture, dvOutputMode, isHdrDisplay);
        reencoded = true;
        outcome = "ApplyGuiEncoding, no new picture, no RM lock";
      }
    }
    if (reencoded)
    {
      // 5.G2 GT-2 (M7): before the apply, which the shadow then compares with W's publish
      DISPLAYSTATE::RequestRegimeRepublish("reencode");
      aml->ApplyGuiEncoding(picture, dvOutputMode, isHdrDisplay, "reencode");
      encoding = aml->GuiEncodingName();
    }
  }
  else
  {
    // the configured picture's params, under the locks Configure() takes: a paused film or a
    // still has no next picture to run ConfigChanged
    MAINCOUPLING_ACCESSOR("RM m_statelock");
    std::unique_lock lock(m_statelock);
    MAINCOUPLING_ACCESSOR("RM m_presentlock");
    std::unique_lock lock2(m_presentlock);
    CMainHold hold("B2-8 re-encode", false);
    if (m_renderState != STATE_CONFIGURED || !m_pRenderer)
      outcome = "not configured, the next picture configures";
    // P5-89: a non-AML renderer's ConfigChanged reads m_picture's null videoBuffer, as V2-3's
    // on path refuses it
    else if (!dynamic_cast<CRendererAML*>(m_pRenderer.get()))
      outcome = "not an Amlogic renderer, no GUI encoding";
    else if (!m_pRenderer->ConfigChanged(m_picture))
      outcome = "encoding current";
    else
    {
      // its SetViewMode reads these
      const CVideoSettings settings = m_pRenderer->GetVideoSettings();
      RecordViewMode(settings.m_ViewMode, settings, "B2-8");
      // 5.G2 GT-2 (M7): before Configure's apply (a post: W's queue lock only)
      DISPLAYSTATE::RequestRegimeRepublish("reencode");
      reencoded = m_pRenderer->Configure(m_picture, m_fps, m_orientation);
      outcome = reencoded ? "CRendererAML::Configure, no new picture"
                          : "CRendererAML::Configure failed";
    }
    if (const auto* aml = dynamic_cast<const CRendererAML*>(m_pRenderer.get()); aml && reencoded)
      encoding = aml->GuiEncodingName();
    locks = "in CRendererAML::Configure, under the RM locks";
  }
  CLog::Log(LOGINFO, "OUTPUTDRIVE B2-8 re-encode epoch={}: {}", epoch, outcome);
  // 5.E2-7 (D9): B2-8 has run for this epoch, whatever the outcome
  DISPLAYSTATE::P533Clear(epoch, "B2-8 ran");
  if (!reencoded)
    return;
  if (encoding)
    LogGuiEncoding("OutputChanged", epoch, encoding, m_playerGen, m_fileGen.load(), startNs,
                   locks);
  // a static GUI is not redrawn on its own, so the plane would keep pixels encoded for the old
  // declaration; the overlay cache rebuilds for the new regime at that render. On the GT-4 route
  // still main's: its untimed graphics and the GUI (G redraws at the applied regime's change)
  OVERLAY::MarkDirty();
  CLog::Log(LOGINFO, "OUTPUTDRIVE B2-8 re-encode epoch={}: GUI marked dirty", epoch);
}

void CRenderManager::CheckCommittedFps(const SPresentTick& tick,
                                       const STickTiming* timing,
                                       SFpsMismatch& ended,
                                       SFpsMismatch& begun)
{
  DISPLAYSTATE::ModeTiming committed;
  const bool known = DISPLAYSTATE::CommittedTiming(committed);
  const float presented = TimingFps(timing);
  const bool mismatch = known && presented != committed.fps;
  if (m_fpsMismatch.ticks &&
      (!mismatch || m_fpsMismatch.epoch != tick.epoch || m_fpsMismatch.presented != presented ||
       m_fpsMismatch.committed != committed.fps))
  {
    ended = m_fpsMismatch;
    m_fpsMismatch.ticks = 0;
  }
  if (!mismatch)
    return;
  if (!m_fpsMismatch.ticks)
  {
    m_fpsMismatch = {tick.epoch, 0, SteadyNs(), presented, committed.fps};
    begun = m_fpsMismatch;
    begun.ticks = 1;
  }
  m_fpsMismatch.ticks++;
}
#endif

void CRenderManager::LogFpsMismatch(const SFpsMismatch& run, int64_t endNs, bool ended)
{
  if (!ended)
    CLog::Log(LOGERROR, "TIMING presented fps {:.6f} committed {:.6f}: begins in epoch {}",
              run.presented, run.committed, run.epoch);
  else
    CLog::Log(LOGERROR,
              "TIMING presented fps {:.6f} committed {:.6f}: {} ticks / {:.1f} ms for epoch {}",
              run.presented, run.committed, run.ticks,
              static_cast<double>(endNs - run.sinceNs) / 1e6, run.epoch);
}

void CRenderManager::PresentTick(const SPresentTick& tick, SPresentResult& result)
{
  // TICKDIAG (P5-2: kept): where a slow coordinator tick spends its time
  using diagClock = std::chrono::steady_clock;
  const auto diag0 = diagClock::now();
  auto diagLock = diag0, diagPresent = diag0, diagPrepare = diag0, diagFrame = diag0;
  struct DiagLog
  {
    const diagClock::time_point& t0;
    const diagClock::time_point& a;
    const diagClock::time_point& b;
    const diagClock::time_point& c;
    const diagClock::time_point& d;
    //! RC22: a lock C found taken, its owner then and when (log only, after the locks)
    SRMLockOwner stateOwner;
    int64_t stateAtNs = 0;
    SRMLockOwner presentOwner;
    int64_t presentAtNs = 0;
    ~DiagLog()
    {
      const auto us = [](auto from, auto to)
      { return std::chrono::duration_cast<std::chrono::microseconds>(to - from).count(); };
      const auto end = diagClock::now();
#if defined(HAS_LIBAMCODEC)
      // GT-D15 measurement: with the route requested from 3 ms (RC6's ~5 ms C bodies sat just
      // under 5), through the video path's log queue (C's thread)
      const int64_t threshold = GRAPHICSTICK::Requested() ? 3000 : 5000;
#else
      const int64_t threshold = 5000;
#endif
      const auto last = [&](auto t) { return t < t0 ? t0 : t; };
#if defined(HAS_LIBAMCODEC)
      // the owner C waited behind (over 3 ms), built here after both locks are released
      const int64_t stateWait = us(t0, last(a));
      const int64_t presentWait = us(last(a), last(b));
      // GT-D21: the takes this tick made (their time point moved off t0); stateAtNs and
      // presentAtNs are set only when C found the lock taken
      if (a != t0)
        LOCKWAIT::Note(LOCKWAIT::RM_STATE, stateAtNs != 0, stateWait * 1000);
      if (b != t0)
        LOCKWAIT::Note(LOCKWAIT::RM_PRESENT, presentAtNs != 0, presentWait * 1000);
      if (stateAtNs && stateWait > 3000)
        GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGREALPLAYER,
                              "RMLOCK C tick waited {} us for statelock: {}", stateWait,
                              CRenderManager::LockOwnerText(stateOwner, stateAtNs));
      if (presentAtNs && presentWait > 3000)
        GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGREALPLAYER,
                              "RMLOCK C tick waited {} us for presentlock: {}", presentWait,
                              CRenderManager::LockOwnerText(presentOwner, presentAtNs));
#endif
      if (us(t0, end) < threshold)
        return;
#if defined(HAS_LIBAMCODEC)
      // 3-5 ms (the route's measurement band) at debug: INFO keeps today's 5 ms line
      GRAPHICSTICK::GTLogFC(
          us(t0, end) < 5000 ? LOGDEBUG : LOGINFO,
          us(t0, end) < 5000 ? LOGREALPLAYER : CLog::LOG_COMPONENT_GENERAL,
#else
      CLog::Log(LOGINFO,
#endif
          "TICKDIAG total {} us: statelock {} presentlock {} prepare {} release {} rest {}",
          us(t0, end), us(t0, last(a)), us(last(a), last(b)), us(last(b), last(c)),
          us(last(c), last(d)), us(last(d), end));
    }
  } diagLog{diag0, diagLock, diagPresent, diagPrepare, diagFrame, {}, 0, {}, 0};

  // a refusal this tick ended, logged once the locks are released
  struct RefusedLog
  {
    SRefusedTicks ended;
    int64_t endNs = 0;
    bool published = false;
    SAheadTicks aheadEnded;
    const char* aheadEnd = nullptr;
    STickTiming aheadPublished{}; //!< set on a DIFF
    SFpsMismatch fpsEnded;
    SFpsMismatch fpsBegun;
    std::string firstPresent; //!< 5.V2-4: the file's first picture released
    std::string firstRelease; //!< 5.V3-1: the file's first release to the renderer
    std::string composed; //!< 5.V2-4b: a new composition
    ~RefusedLog()
    {
      if (!composed.empty())
        CLog::Log(LOGINFO, "VTIMING composed by the coordinator: {}", composed);
      if (!firstPresent.empty())
        CLog::Log(LOGINFO, "VCONFIGURE first present {}", firstPresent);
      if (!firstRelease.empty())
        CLog::Log(LOGINFO, "GEOMDIAG first release {}", firstRelease);
      if (aheadEnded.ticks)
        LogAheadTicks(aheadEnded, endNs, aheadEnd);
      if (aheadPublished.fps)
        CLog::Log(LOGERROR, "TIMING {} DIFF: published {:.6f} Hz {:.6f} ms",
                  aheadEnded.commits ? "after-commit" : "ahead-of-main", aheadPublished.fps,
                  aheadPublished.latencyMs);
      if (fpsEnded.ticks)
        LogFpsMismatch(fpsEnded, SteadyNs(), true);
      if (fpsBegun.ticks)
        LogFpsMismatch(fpsBegun, fpsBegun.sinceNs, false);
      if (ended.ticks)
        LogRefusedTicks(ended, endNs, published);
    }
  } refusedLog;

  // 5.E2-6: TXGATE lines after the locks (review L5)
  STxLog txLog;
  MAINCOUPLING_ACCESSOR("RM m_statelock");
  std::unique_lock lock(m_statelock, std::try_to_lock);
  if (!lock.owns_lock())
  {
    // RC22 measurement: who C waits behind (read before the wait, logged after the locks)
    diagLog.stateOwner = m_statelock.Owner();
    diagLog.stateAtNs = SteadyNs();
    lock.lock();
  }
  diagLock = diagClock::now();
  if (m_renderState != STATE_CONFIGURED || m_vConfiguring || !m_presenterMode || !m_pRenderer)
    return;
  result.configured = true;
#if defined(HAS_LIBAMCODEC)
  // GT-4 (review rA m3, rB m-2): main's GraphicsWithheld, its fullscreen read from main's
  // published snapshot, the last clause under the m_statelock held here
  if (GRAPHICSTICK::RouteOn())
  {
    GUISNAPSHOT::SSnapshot snapshot;
    const bool fullScreen = !GUISNAPSHOT::Read(snapshot) || !snapshot.valid ||
                            snapshot.fullScreenVideo;
    // GT-5 (item 10, GT-D15): C commits at this tick's slot and the commit shows at the next
    // vblank, so the start's first composition goes in the slot one tick before T0, on screen
    // at T0 with its frame; judged now, it waited for T0's own slot and landed one vblank late
    const int64_t landingNs =
        tick.periodNs > 0 ? (tick.vblankNs ? tick.vblankNs : tick.wokeNs) + tick.periodNs : 0;
    result.graphicsWithheld = fullScreen && GraphicsWithheldFullScreen(true, landingNs);
  }
#endif
  if (GeometryTickSession())
    FillGeometryIn(result.geom);
  result.displayLost = m_displayLost;
  result.playing = !m_displayLost && !m_dvdClock.IsPaused();
  if (PRESENTATION::ShadowActive() && tick.vblankNs)
  {
    if (!result.playing)
      m_csRunSinceNs = 0;
    else if (!m_csRunSinceNs)
      m_csRunSinceNs = tick.vblankNs;
    const int64_t sample[PRESENTATION::CS_COUNT] = {
        static_cast<int64_t>(tick.seq), tick.vblankNs,
        static_cast<int64_t>(m_dvdClock.GetClock()), result.playing ? 1 : 0,
        std::llround((m_dvdClock.GetClockSpeed() - 1.0) * 1e6), m_csRunSinceNs};
    PRESENTATION::CoordinatorBoard().Write(sample);
  }
  STickTiming aheadTiming;
  const STickTiming* timing = nullptr;
  bool composed = false;
#if defined(HAS_LIBAMCODEC)
  // 5.V2-4b: the coordinator is the timing's only writer: composed from the published inputs at
  // every tick, never refused for main
  if (m_composing)
  {
    composed = true;
    SCoordinatorTiming now;
    const STimingFacts facts = ReadTimingFacts();
    // C's tick (RC23): lock-free, valid until C's next GetRT
    const DISPLAYSTATE::DisplayState* state = DISPLAYSTATE::GetRT(DISPLAYSTATE::RT_C);
    now.toAudio = m_tweakToAudio;
    now.timing = ComposeTiming(state, facts.hdrType, facts.vblanks, now.toAudio);
    now.stateEpoch = state ? state->epoch : 0;
    now.factsGen = facts.gen;
    m_timingFps = now.timing.fps;
    m_timingLatencyMs = now.timing.latencyMs;
    m_timingEpoch = tick.epoch;
    if (m_ahead.ticks)
    {
      refusedLog.endNs = SteadyNs();
      refusedLog.aheadEnded = m_ahead;
      refusedLog.aheadEnd = "superseded";
      m_ahead.ticks = 0;
    }
    if (now != m_composedLast)
    {
      m_composedLast = now;
      refusedLog.composed = StringUtils::Format(
          "epoch {} tweak {:.3f} fps {:.3f} latency {:.3f} (refresh {:.3f} height {} hdr {}) | "
          "state epoch {} hdrType {} vblanks {} facts {} toAudio {}",
          tick.epoch, now.timing.tweakMs, now.timing.fps, now.timing.latencyMs,
          now.timing.refresh, now.timing.height, now.timing.hdrUsed, now.stateEpoch,
          static_cast<int>(facts.hdrType), facts.vblanks, facts.gen, now.toAudio);
    }
  }
#endif
  // the display timing of this display epoch has not been published yet
  if (!composed && m_timingEpoch != tick.epoch)
  {
    refusedLog.endNs = SteadyNs();
#if defined(HAS_LIBAMCODEC)
    // no input of main's last publish written since (a hold outside a mode set): its timing is
    // this epoch's. A write since waits for main.
    uint64_t inputsGen = 0;
    uint64_t commits = 0;
    const bool snapshot =
        aml_displaystate_on() && ReadTimingSnapshot(aheadTiming, inputsGen, commits);
    // 5.B2-3: a W commit main has not published: the committed mode's timing (I5)
    const uint64_t commitCount = m_commitTiming ? DISPLAYSTATE::CommitCount() : 0;
    uint64_t commitGen = 0;
    if (snapshot && commitCount > commits && ComposeCommitTiming(aheadTiming, commitGen))
    {
      inputsGen = commitGen;
      commits = commitCount;
    }
    else
      commits = 0;
    if (snapshot && (commits || inputsGen == aml_timing_inputs_gen()))
    {
      if (m_ahead.ticks && (m_ahead.epoch != tick.epoch || m_ahead.inputsGen != inputsGen ||
                            m_ahead.commits != commits))
      {
        refusedLog.aheadEnded = m_ahead;
        refusedLog.aheadEnd = "superseded";
        m_ahead.ticks = 0;
      }
      if (!m_ahead.ticks)
        m_ahead = {tick.epoch, 0, refusedLog.endNs, tick.holdSite, tick.holdTid, aheadTiming,
                   inputsGen, commits};
      m_ahead.ticks++;
      timing = &aheadTiming;
    }
    else if (m_ahead.ticks)
    {
      refusedLog.aheadEnded = m_ahead;
      refusedLog.aheadEnd = m_ahead.epoch == tick.epoch ? "refused after a write" : "superseded";
      m_ahead.ticks = 0;
    }
#endif
    if (!timing)
    {
      refusedLog.ended = NoteRefusedTick(tick, refusedLog.endNs);
      return;
    }
  }
#if defined(HAS_LIBAMCODEC)
  else if (!composed && m_ahead.ticks)
  {
    // main's publish for this epoch: with no write in between, the values the ticks used
    STickTiming published;
    uint64_t inputsGen = 0;
    uint64_t commits = 0;
    refusedLog.endNs = SteadyNs();
    refusedLog.aheadEnded = m_ahead;
    const bool read = ReadTimingSnapshot(published, inputsGen, commits);
    const bool write = inputsGen != m_ahead.inputsGen;
    // after-commit ticks: main's after-set latch writes before its publish; compare anyway
    if (!read || (m_ahead.commits ? commits != m_ahead.commits : write))
      refusedLog.aheadEnd = "published after a write";
    else if (published.fps == m_ahead.timing.fps &&
             published.latencyMs == m_ahead.timing.latencyMs)
      refusedLog.aheadEnd = write ? "published after a write, same" : "published, same";
    else
    {
      refusedLog.aheadEnd = write ? "published after a write, DIFF" : "published, DIFF";
      refusedLog.aheadPublished = published;
    }
    m_ahead.ticks = 0;
  }
#endif
  if (m_refused.ticks)
  {
    refusedLog.ended = m_refused;
    refusedLog.endNs = SteadyNs();
    // a later epoch may already be published when its first tick comes
    refusedLog.published = !timing && m_refused.epoch == tick.epoch;
    m_refused.ticks = 0;
  }

#if defined(HAS_LIBAMCODEC)
  if (m_commitTiming)
    CheckCommittedFps(tick, timing, refusedLog.fpsEnded, refusedLog.fpsBegun);
#endif

  CheckEnableClockSync(timing);

#if defined(HAS_LIBAMCODEC)
  // 5.E2-6 (D6, r1 Q1): CN's state for the gate's set, read here under m_statelock (the lock
  // order) with the display state; "committed" = the set's mode decision done or none due
  bool txCommitted = false;
  if (const unsigned int txGen = m_txGateGen.load())
  {
    // E2-8b D5: a shut gen is committed when W's OutputDone reached P
    if (txGen == m_txShutGen.load())
      txCommitted = m_txOutputGen == txGen && !m_displayLost;
    else
      txCommitted = m_modeFirstCfgGen == txGen &&
                    (m_modeFirstDecidedGen == txGen ||
                     !(m_bTriggerUpdateResolution || m_modeFirstInFlight || m_resolutionInFlight)) &&
                    !m_displayLost;
  }
#endif

  MAINCOUPLING_ACCESSOR("RM m_presentlock");
  std::unique_lock presentLock(m_presentlock, std::try_to_lock);
  if (!presentLock.owns_lock())
  {
    diagLog.presentOwner = m_presentlock.Owner();
    diagLog.presentAtNs = SteadyNs();
    presentLock.lock();
  }
  diagPresent = diagClock::now();
  lock.unlock();
#if defined(HAS_LIBAMCODEC)
  m_txPrerollDue = txCommitted;
  m_txPrerollThisTick = false;
  // H3: no re-show on a new epoch (the buffer is back with the decoder): logged, E2-8's
  if (m_txGate.engaged && m_txGate.shut && m_txGate.prerollShown &&
      tick.epoch != m_txGate.prerollEpoch && !m_txGate.prerollLostLogged)
  {
    m_txGate.prerollLostLogged = true;
    txLog.lines.push_back(StringUtils::Format(
        "TXGATE pre-roll lost set={} (epoch {} -> {}), re-anchor owed to E2-8", m_txGateGen.load(),
        m_txGate.prerollEpoch, tick.epoch));
  }
  m_txTickEpoch = tick.epoch;
#endif

  // the frame released at the previous vsync is on screen now
  if (m_presentstep == PRESENT_FRAME && m_presentsource >= 0 &&
      m_Queue[m_presentsource].presentmethod == PRESENT_METHOD_BOB)
    m_presentstep = PRESENT_FRAME2;
  else if (m_presentstep == PRESENT_FRAME || m_presentstep == PRESENT_FRAME2)
    m_presentstep = PRESENT_IDLE;

  if (m_queued.empty())
    m_presentstep = PRESENT_IDLE;
  else
  {
    m_presentTimer.Set(1000ms);
    if (m_presentstep == PRESENT_IDLE)
      m_presentstep = PRESENT_READY;
  }

  const int skipped = m_QueueSkip;
  const bool forced = m_forceNext;
#if defined(HAS_LIBAMCODEC)
  m_txLogSink = &txLog.lines;
#endif
  if (m_presentstep == PRESENT_READY)
    PrepareNextRender(tick.vblankNs, timing);
#if defined(HAS_LIBAMCODEC)
  m_txLogSink = nullptr;
#endif
  diagPrepare = diagClock::now();
  result.skipped = std::max(0, m_QueueSkip - skipped);

  if (m_presentstep == PRESENT_FLIP)
  {
    m_presentstep = PRESENT_FRAME;
    result.newFrame = true;
    result.pts = m_Queue[m_presentsource].pts;
    result.overlaySerial =
        m_Queue[m_presentsource].framedOverlays ? m_Queue[m_presentsource].overlaySerial : 0;
    result.segmentGen = m_Queue[m_presentsource].segmentGen;
  }
#if defined(HAS_LIBAMCODEC)
#endif

  // a worker's start picture: released where a waiting AddVideoPicture would be
  if (forced && m_forceGen >= 0 && m_presentstep != PRESENT_READY)
  {
    CLog::Log(LOGINFO, "OUTDIAG start picture released gen {} pts {:.3f}", m_forceGen,
              m_presentsource >= 0 ? m_Queue[m_presentsource].pts / DVD_TIME_BASE : -1.0);
    m_forceNext = false;
    m_forceDoneGen = m_forceGen;
    m_forceGen = -1;
    NotifyWorker();
  }

  // Drops go to the decoder before the new frame shows. Their overlays are
  // released by WaitForBuffer before the buffer is reused: the overlay lock
  // is held across the render thread's overlay pass. The source the render
  // thread is drawing overlays for is freed after it moves on.
  //
  // 5.V3-4f: on the path C wakes the worker after the tick (WakeWorkerOnC): it runs
  // real-time and, woken here, preempted C on its CPU before the frame's release
  const bool geometryTick = GeometryTickSession();
  bool wakeWorker = false;
  for (auto it = m_discard.begin(); it != m_discard.end();)
  {
    // 5.V3-5: on the path main draws from its pin record, not the buffer
    if ((*it != m_renderSource || geometryTick) &&
        (!m_pRenderer->NeedBuffer(*it) || !m_bRenderGUI))
    {
      m_pRenderer->ReleaseBuffer(*it);
      m_free.push_back(*it);
      it = m_discard.erase(it);
      if (geometryTick)
        wakeWorker = true;
      else
        NotifyWorker();
    }
    else
      ++it;
  }
  result.wakeWorker = wakeWorker;

  if (result.newFrame)
  {
#if defined(HAS_LIBAMCODEC)
    // 5.V3-4: C's tail takes the frame's decoder (no hand-off to main)
    if (result.geom.renderer)
    {
      // 5.E2-6 (D8): the engaged open's first release is not the after-Reset drop
      const bool startPicture = std::exchange(m_txFirstRelease, false);
      static_cast<CRendererAML*>(m_pRenderer.get())
          ->PresentFrameOnC(m_presentsource, result.qbufCodec, result.qbufShown, startPicture,
                            &result.qbufIndex);
      result.startPicture = m_txPrerollThisTick;
      if (m_txPrerollThisTick)
        txLog.lines.push_back(StringUtils::Format(
            "TXGATE pre-roll shown set={} epoch {} pts {:.3f} vblank {} shown {}",
            m_txGateGen.load(), tick.epoch, result.pts / DVD_TIME_BASE, tick.vblankNs,
            result.qbufShown));
      else if (m_txGate.logFirstAfterOpen)
      {
        m_txGate.logFirstAfterOpen = false;
        txLog.lines.push_back(StringUtils::Format(
            "TXGATE first after open set={} pts {:.3f} vblank {} shown {}{}", m_txGateGen.load(),
            result.pts / DVD_TIME_BASE, tick.vblankNs, result.qbufShown,
            startPicture ? " (first release)" : ""));
      }
    }
    else
#endif
      m_pRenderer->PresentFrame(m_presentsource);
    if (V24On() && m_firstPresentFile != m_fileGen)
    {
      m_firstPresentFile = m_fileGen;
      refusedLog.firstPresent =
          StringUtils::Format("player={} file={} pts {:.3f} s epoch {} rgen {}", m_playerGen,
                              m_firstPresentFile, result.pts / DVD_TIME_BASE, tick.epoch, m_rgen);
    }
    // 5.V3-1 (log only): the file's first release (the frame goes to the renderer at this tick's
    // vblank; a repeated pts is not queued again), against the settings landing; the RM lead
    const unsigned int fileGen = m_fileGen;
    if (m_diagReleaseFile.load() != fileGen)
    {
      const int64_t now = SteadyNs();
      m_diagReleaseNs = now;
      m_diagReleaseFile = fileGen;
      refusedLog.firstRelease = StringUtils::Format(
          "player={} file={} ({}) released at vblank {} ({} ns)", m_playerGen, fileGen,
          m_diagNextFile ? "next" : "first", tick.seq, tick.vblankNs);
      if (m_diagLandedFile.load() == fileGen)
        refusedLog.firstRelease += StringUtils::Format(
            ": landing - first release {:+.3f} ms",
            static_cast<double>(m_diagLandedNs.load() - now) / 1e6);
    }
    m_diagLead[std::min<size_t>(m_queued.size(), LEAD_BINS - 1)].fetch_add(
        1, std::memory_order_relaxed);
  }
  diagFrame = diagClock::now();

  ShadowReference(result, forced && result.newFrame, timing);

  m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());
  m_presentevent.notifyAll();
}
