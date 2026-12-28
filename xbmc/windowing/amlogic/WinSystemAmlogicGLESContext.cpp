/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "VideoSyncAML.h"
#include "VideoSyncTimeline.h"
#include "WinSystemAmlogicGLESContext.h"
#include "GraphicsPlaneAML.h"
#include "GuiSnapshot.h"
#include "Timekeeper.h"
#include "utils/PresentationTimeline.h"
#include "filesystem/File.h"
#include "cores/VideoPlayer/VideoRenderers/HdrGraphics.h"
#include "cores/VideoPlayer/VideoRenderers/HwDecRender/PresentationCoordinator.h"
#include "settings/AdvancedSettings.h"
#include "cores/DataCacheCore.h"
#include "platform/linux/SysfsPath.h"
#include "ServiceBroker.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "messaging/ApplicationMessenger.h"
#include "rendering/gles/GLESShader.h"
#include "rendering/gles/GuiCompositeShaderGLES.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/AMLUtils.h"
#include "utils/MathUtils.h"
#include "utils/StringUtils.h"
#include "utils/Variant.h"
#include "utils/XTimeUtils.h"
#include "utils/log.h"
#include "windowing/amlogic/SettingsMirror.h"
#include "windowing/amlogic/ThreadRole.h"
#include "threads/SingleLock.h"
#include "windowing/GraphicContext.h"
#include "windowing/WindowSystemFactory.h"
#include "windowing/amlogic/DisplayState.h"
#include "windowing/amlogic/GraphicsRegime.h"
#include "windowing/amlogic/OutputWorker.h"
#include "windowing/amlogic/WireClassProbe.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>

using namespace KODI;
using namespace KODI::WINDOWING::AML;
using namespace std::chrono_literals;

namespace KODI::WINDOWING::AML
{
// 5.B2-5a: main's mode set request, read on main and taken by value, with main's decision and
// W's shadow of it
struct SDriveShadow
{
  struct Decision
  {
    bool valid{true}; //!< the current mode was read
    bool noop{false};
    bool hdr{false};
    bool frac{false};
    bool stereo{false};
    bool hotplug{false};
    bool wire{false};
    bool force{false};
    bool fracReclock{false};
    bool notCommitted{false};
    const char* reply{"failed"};
  };
  uint64_t id{0};
  RESOLUTION_INFO res;
  bool fullScreen{false};
  RenderStereoMode stereo{RenderStereoMode::OFF};
  StreamHdrType hdrType{StreamHdrType::HDR_TYPE_NONE};
  bool nativeGUI{false};
  bool hotplug{false};
  bool fracRequest{false};
  uint64_t jobsStarted{0};
  uint64_t backupsVersion{0};
  bool posted{false};
  bool raced{false};
  bool wasNativeGUI{false};
  Decision main;
  Decision w;
};

// 5.B2-5b: one mode set of main's. The request is read on main and taken by value (W reads no
// CSettings and no plain member of main's); the reply is W's, read by main after the job
struct SDriveJob
{
  struct Backups
  {
    StreamHdrType hdrType{StreamHdrType::HDR_TYPE_NONE};
    RenderStereoMode stereo{RenderStereoMode::OFF};
    bool fullScreen{false};
    bool nativeGUI{false};
    bool windowCreated{false};
  };

  // the request (design §4.5)
  uint64_t id{0};
  RESOLUTION_INFO res;
  int resIndex{-1}; //!< GC's RESOLUTION, for a late reply's GC update
  std::string fbName;
  bool fullScreen{false};
  RenderStereoMode stereo{RenderStereoMode::OFF};
  StreamHdrType hdrType{StreamHdrType::HDR_TYPE_NONE};
  bool nativeGUI{false}; //!< DISABLEGUISCALING, read on main
  bool hotplug{false}; //!< GetHotPlug, read (and cleared) on main
  bool fracRequest{false}; //!< RM's re-clock request (its scope ends with RM's set call)
  bool originRm{false};
  bool filmStart{false}; //!< origin=rm for a start the player holds (5.B2-6, Q6)
  //! 5.G-1: a mid-play main-decision or user-pick set: SETTLE waits on the sink lock at delay 0
  bool midLock{false};
  int delay{0}; //!< videoscreen.delayrefreshchange, 0.1 s units
  uint32_t uiFormat{0};
  OUTPUT::Lane lane{OUTPUT::Lane::SETTINGS};
  Backups backups; //!< main's (m_hdrType, m_stereo_mode, m_bFullScreen, m_nativeGUI, created)
  CPresentationCoordinator* coordinator{nullptr};
  CGraphicsPlaneAML* graphicsPlane{nullptr}; //!< used on W only: W stops before G is freed

  // the reply
  OUTPUT::DriveReply kind{OUTPUT::DriveReply::FAILED};
  bool failedUnbound{false}; //!< E211-9: failed on a connected, unbound connector not confirmed dark
  bool armDelay{false}; //!< today's set reaches WSA's delay arming (r2 N4)
  bool settleArmed{false}; //!< 5.B2-6: W armed SETTLE for this set (main does not reset)
  bool tornDown{false}; //!< planes off and the reclaim ran (or, unparked, is main's to run)
  bool parkRetried{false}; //!< the park was not acked in 2 s; it was waited for 500 ms more
  bool unparked{false}; //!< nor then: the set ran unparked (S1' with the plane off, no cbuf)
  bool lostWalked{false}; //!< the lost walk ran: its LEDGER set is ledgerSet
  uint64_t ledgerSet{0};
  uint64_t lostGen{0}; //!< 5.B3-7a: the lost generation the walk armed (0 under off)
  int guiLocked{0}; //!< main's m_guiLocked when it posted the request
  uint64_t hotplugTables{0}; //!< 5.B3-7b: main's hotplug tables applied when it posted
  std::optional<SDarkRoute> route; //!< 5.B3-9a: W's Restore only (DarkRoutingOn)
  bool offRefused{false}; //!< S1''s GUI plane off was refused (the SB3 state)
  uint64_t uiEpoch{0}; //!< the UI surface epoch the job started
  uint64_t modeSeq{0}; //!< 5.V3-3: this set's mode publish seq, 0 if W did not commit
  Backups result;
  std::chrono::steady_clock::time_point modeSetAt{};
  int64_t parkMs{-1}, offMs{-1}, lostMs{-1}, commitMs{-1}, engageMs{-1};
  // 5.E2-8b (docs/phase5_e2_8b_impl.md D5, D5b)
  std::shared_ptr<DISPLAYSTATE::SStartJob> start; //!< the Start job this set runs, else null
  bool own{false}; //!< main's own set (SetFullScreenOnW's post)
  //! 5.E2-11 D2.6: W ran it while a deferred Restore was owed: forced as the Restore is
  bool restoreOwed{false};
  bool postActivation{false}; //!< own: WINDOW_FULLSCREEN_VIDEO was active at the set's start
  uint64_t runOrdinal{0}; //!< W's run ordinal (JobsStarted inside the job)
  uint64_t commitSeq{0}; //!< s_commitSeq at the commit result, else the value at its end
  //! FAILED: the kernel rejected the commit and the live mode (liveRes) runs on, unchanged
  bool fellBack{false};
  RESOLUTION_INFO liveRes;

  // the hand-over: main waits, bounded; a reply it gave up on goes to the late list
  std::mutex mutex;
  std::condition_variable cond;
  bool done{false};
  bool abandoned{false};
  //! 5.E2-12a D0.3: W did not run it at its dequeue (DEFERRED, HELD, DROPPED); main reads only
  //! this after its wait. deferredReply: its later run's reply is a late one
  OUTPUT::DriveReply verdict{OUTPUT::DriveReply::NONE};
  bool deferredReply{false};
  bool guiSetKept{false}; //!< 5.E2-8b: GC's in-flight count kept at the give-up (W ends it)
};
} // namespace KODI::WINDOWING::AML

namespace
{
// R5: an exhausted Mali surface crashes libMali; past this many GUI buffers locked, the frame
// stays in the back buffer
constexpr int GUI_LOCK_CAP = 4;
// one on screen, one committed, one ready: main is ahead of the display and waits for the next
// flip rather than draw into a fourth buffer Mali may have no memory for
constexpr int GUI_DRAW_CAP = 3;

// 5.E2-11 D3.1: a committed row against the carried start's, as the Restore's target is chosen
// (WSA SameFacts: the mode string in any case, the refresh within 0.01 Hz)
bool SameRow(const DISPLAYSTATE::ModeFacts& a, const DISPLAYSTATE::ModeFacts& b)
{
  return StringUtils::EqualsNoCase(a.strId, b.strId) && a.screenWidth == b.screenWidth &&
         a.screenHeight == b.screenHeight && std::abs(a.refresh - b.refresh) < 0.01f &&
         a.dwFlags == b.dwFlags;
}

// 5.E2-8b test hooks (transaction_stopat, transaction_startdelay): the Start job waits on W for
// up to ms, ended early by `release` or W's stop
void StartTestWait(int ms, const std::function<bool()>& release)
{
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < until && OUTPUT::COutputWorker::Get().Active() &&
         !release())
    std::this_thread::sleep_for(10ms);
}

void StartTestStopAt(const DISPLAYSTATE::SStartJob& start,
                     const char* point,
                     const std::function<bool()>& release)
{
  // 5.G-3: the Start job's hooks; a mid-play job is main's mid-play set, which has none
  if (start.midplay || aml_transaction_hooks().stopAt != point)
    return;
  CLog::Log(LOGWARNING, "TXTEST stopat {} T={}", point, start.T);
  const auto from = std::chrono::steady_clock::now();
  StartTestWait(3000, release);
  CLog::Log(LOGWARNING, "TXTEST released {} T={} after {} ms (job {})", point, start.T,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - from)
                .count(),
            DISPLAYSTATE::StartJobStateName(start.state.load()));
}

// W's copy of the set backups (m_hdrType, m_stereo_mode, m_bFullScreen, m_nativeGUI,
// m_bWindowCreated), written from main's after each set that ran the job
struct ShadowBackups
{
  StreamHdrType hdrType{StreamHdrType::HDR_TYPE_NONE};
  RenderStereoMode stereo{RenderStereoMode::OFF};
  bool fullScreen{false};
  bool nativeGUI{false};
  bool windowCreated{false};
};

std::mutex s_shadowMutex;
ShadowBackups s_shadowBackups;
uint64_t s_shadowBackupsVersion{0}; // 0: not seeded
// 5.E2-8b D5: the commit sequence the backups are as new as (W's Start job writes them at its
// commit; main writes only while the replies it applied are at least as new)
uint64_t s_shadowBackupsSeq{0};
uint64_t s_shadowSets{0};
uint64_t s_shadowMatch{0};
uint64_t s_shadowDiff{0};
uint64_t s_shadowRaced{0};
uint64_t s_shadowRacedDiff{0};

// W's jobs: the backup is the last window's (sized) value, the setting is the published one
bool GuiNativeOnW(bool backup, const RESOLUTION_INFO& res)
{
  const DISPLAYSTATE::GuiInputs inputs = DISPLAYSTATE::GetGuiInputs();
  return aml_gui_native_for(inputs.published ? inputs.nativeGui : backup, res.iScreenWidth,
                            res.iScreenHeight, res.fRefreshRate);
}

bool DriveShadowOn()
{
  static const bool on = []
  {
    const bool result = OUTPUT::OutputDriveOn() && !OUTPUT::OutputDriveSkip("B2-5a");
    if (result)
      CLog::Log(LOGINFO, "OUTPUTDRIVE B2-5a: W shadows the mode set decision");
    return result;
  }();
  return on;
}

// main: this set may take a 1000/1001 rate of its own at the live mode: a film's start, or a
// rate the user picks
bool FracReclockAsked()
{
  const char* origin = OUTPUT::CurrentRequestOrigin();
  return aml_frac_reclock_request() || (origin && std::string_view(origin) == "user-pick");
}

// a frac-only difference of a 24/30/60 mode that nobody asked to re-clock: the set would re-train
// at the held clock and change nothing, so it is no change (a stop after a 23.976 film)
bool HeldFracOnly(const RESOLUTION_INFO& cur, const RESOLUTION_INFO& res, bool fracDiffers,
                  bool fracRequest)
{
  const float familyRate = std::round(res.fRefreshRate);
  return fracDiffers && !fracRequest &&
         (familyRate == 24.0f || familyRate == 30.0f || familyRate == 60.0f) &&
         std::round(cur.fRefreshRate) == familyRate &&
         MathUtils::FloatEquals(cur.fRefreshRate, res.fRefreshRate, 0.06f);
}

// 5.B3-5 (design §6, every path): the current resolution for CreateNewWindow's decision. A
// connected CRTC with no mode (disabled) is a mode set required, with an empty current
// resolution that no "No need" test matches; today's predicate never reads that state
bool CurrentResolution(CAMLDisplay& display,
                       RESOLUTION_INFO& cur,
                       std::optional<bool> nativeGui,
                       bool& dark,
                       const SDarkRoute* route = nullptr,
                       bool* unbound = nullptr)
{
  dark = false;
  if (display.aml_get_native_resolution(&cur, nativeGui))
    return true;
  if (!display.aml_crtc_dark(route, unbound))
    return false;
  dark = true;
  cur = RESOLUTION_INFO(0, 0);
  CLog::Log(LOGWARNING, "CWinSystemAmlogicGLESContext: dark CRTC: mode set required");
  return true;
}

// on W, with no write: CreateNewWindow's no-op test, force reasons and re-clock request, from the
// request, W's backups and W's own reads (never GetHotPlug, which clears)
void ShadowDecide(CAMLDisplay& display, SDriveShadow& s)
{
  ShadowBackups b;
  {
    std::unique_lock lock(s_shadowMutex);
    b = s_shadowBackups;
    s.raced = s_shadowBackupsVersion != s.backupsVersion;
  }
  // the job this runs in is the one started since main's reads
  s.raced = s.raced || OUTPUT::COutputWorker::Get().JobsStarted() - 1 != s.jobsStarted;
  s.wasNativeGUI = b.nativeGUI;

  SDriveShadow::Decision& d = s.w;
  const RESOLUTION_INFO& res = s.res;
  const int fractional = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
  d.frac = display.aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR) != fractional;
  d.hdr = b.hdrType != s.hdrType;
  d.stereo = b.stereo != s.stereo;
  d.hotplug = s.hotplug;
  d.wire = display.aml_output_wire_stale();

  RESOLUTION_INFO cur;
  cur.iWidth = cur.iHeight = 0;
  bool dark = false;
  if (!CurrentResolution(display, cur, s.nativeGUI, dark))
  {
    d.valid = false;
    return;
  }

  const bool sameSize = cur.iWidth == res.iWidth && cur.iHeight == res.iHeight &&
                        cur.iScreenWidth == res.iScreenWidth &&
                        cur.iScreenHeight == res.iScreenHeight;
  const bool heldFrac = HeldFracOnly(cur, res, d.frac, s.fracRequest);
  d.noop = !dark && sameSize && b.fullScreen == s.fullScreen &&
           (cur.fRefreshRate == res.fRefreshRate || heldFrac) &&
           (cur.dwFlags & D3DPRESENTFLAG_MODEMASK) == (res.dwFlags & D3DPRESENTFLAG_MODEMASK) &&
           b.windowCreated && s.nativeGUI == b.nativeGUI && !d.hdr && !d.hotplug &&
           (!d.frac || heldFrac) && !d.stereo && !d.wire;
  if (d.noop)
  {
    d.reply = "done(noChange)";
    return;
  }

  if (d.hotplug || d.stereo)
    d.force = true;
  else if (sameSize && MathUtils::FloatEquals(cur.fRefreshRate, res.fRefreshRate, 0.06f))
    d.force = d.frac || d.hdr || d.wire;
  const float familyRate = std::round(res.fRefreshRate);
  d.fracReclock = d.frac && s.fracRequest &&
                  (familyRate == 24.0f || familyRate == 30.0f || familyRate == 60.0f);
  // posted, it runs beside main, whose connector cache it must not read (r1 M5)
  if (s.posted)
    d.reply = "commit";
  else
    d.notCommitted = !display.aml_get_display_connected() &&
                     !(d.hotplug && display.aml_hotplug_set_commits());
}

// on W, after main's commit in the same job
void ShadowCommitted(SDriveShadow& s, bool committed, bool notConnected)
{
  s.main.notCommitted = committed && notConnected;
  s.main.reply = !committed ? "failed" : s.main.notCommitted ? "not-committed" : "done";
  if (s.w.valid && !s.w.noop)
    s.w.reply = s.w.notCommitted ? "not-committed" : committed ? "done" : "failed";
}

void ShadowLog(const SDriveShadow& s, uint64_t ledgerSet, const char* handler)
{
  const SDriveShadow::Decision& m = s.main;
  const SDriveShadow::Decision& w = s.w;
  std::string diff;
  const auto field = [&diff](const char* name, bool differs)
  {
    if (differs)
      diff += (diff.empty() ? "" : ",") + std::string(name);
  };
  field("valid", m.valid != w.valid);
  field("noop", m.noop != w.noop);
  field("hdr", m.hdr != w.hdr);
  field("frac", m.frac != w.frac);
  field("stereo", m.stereo != w.stereo);
  field("hotplug", m.hotplug != w.hotplug);
  field("wire", m.wire != w.wire);
  field("force", m.force != w.force);
  field("reclock", m.fracReclock != w.fracReclock);
  field("reply", std::string(m.reply) != w.reply);

  const auto describe = [](const SDriveShadow::Decision& d)
  {
    std::string reasons;
    for (const auto& [name, on] : {std::pair{"hdr", d.hdr}, std::pair{"frac", d.frac},
                                   std::pair{"stereo", d.stereo}, std::pair{"hotplug", d.hotplug},
                                   std::pair{"wire", d.wire}})
      if (on)
        reasons += (reasons.empty() ? "" : ",") + std::string(name);
    return fmt::format("{} force({})={} reclock={} reply={}",
                       !d.valid ? "failed" : d.noop ? "noop" : "commit",
                       reasons.empty() ? "-" : reasons, d.force ? 1 : 0, d.fracReclock ? 1 : 0,
                       d.reply);
  };

  std::unique_lock lock(s_shadowMutex);
  ++s_shadowSets;
  if (s.raced)
  {
    ++s_shadowRaced;
    if (!diff.empty())
      ++s_shadowRacedDiff;
  }
  else if (diff.empty())
    ++s_shadowMatch;
  else
    ++s_shadowDiff;
  CLog::Log(LOGINFO,
            "OUTPUTDRIVE shadow set={} {}{} {} ledger={} w: {} main: {} nativeGUI={} was={} "
            "handler={} diff={}",
            s.id, diff.empty() ? "MATCH" : "DIFF", s.raced ? " raced" : "",
            s.posted ? "posted" : "job", ledgerSet, describe(w), describe(m), s.nativeGUI ? 1 : 0,
            s.wasNativeGUI ? 1 : 0, handler, diff.empty() ? "-" : diff);
  CLog::Log(LOGINFO,
            "OUTPUTDRIVE shadow count sets={} match={} diff={} raced={} raced_diff={}",
            s_shadowSets, s_shadowMatch, s_shadowDiff, s_shadowRaced, s_shadowRacedDiff);
}

// 5.B2-5b: replies main gave up on (after 15 s), for MessagePump
std::mutex s_lateMutex;
// sets run today's way after two unacked parks (W only; gate target 0)
int s_unparkedSets = 0;
std::vector<std::shared_ptr<SDriveJob>> s_late;

// a set with no mode set job: W shadows it after main's decision, on the lane its job would use
void PostDriveShadow(const std::shared_ptr<SDriveShadow>& shadow, CAMLDisplay* display)
{
  shadow->posted = true;
  OUTPUT::COutputWorker::Get().Post(
      shadow->hotplug ? OUTPUT::Lane::RESTORE : OUTPUT::Lane::SETTINGS, "drive shadow",
      [shadow, display]
      {
        ShadowDecide(*display, *shadow);
        ShadowLog(*shadow, 0, "-");
      });
}
} // namespace

CWinSystemAmlogicGLESContext::CWinSystemAmlogicGLESContext()
: m_pGLContext(new CEGLContextUtils(EGL_PLATFORM_GBM_MESA, "EGL_EXT_platform_base"))
{
}

void CWinSystemAmlogicGLESContext::Register()
{
  KODI::WINDOWING::CWindowSystemFactory::RegisterWindowSystem(CreateWinSystem, "aml");
}

std::unique_ptr<CWinSystemBase> CWinSystemAmlogicGLESContext::CreateWinSystem()
{
  return std::make_unique<CWinSystemAmlogicGLESContext>();
}

bool CWinSystemAmlogicGLESContext::InitWindowSystem()
{
  OUTPUT::StartAccounting();
  OUTPUT::CSettingsMirror::Get().Start();
  if (!CWinSystemAmlogic::InitWindowSystem())
  {
    return false;
  }

  if (!m_pGLContext->CreatePlatformDisplay(m_amlGBMUtils->GetDevice(), m_amlGBMUtils->GetDevice()))
  {
    m_pGLContext->Destroy();
    return false;
  }

  if (!m_pGLContext->InitializeDisplay(EGL_OPENGL_ES_API))
  {
    m_pGLContext->Destroy();
    return false;
  }

  EGLint renderableType{EGL_OPENGL_ES3_BIT};
  if (!m_pGLContext->ChooseConfig(renderableType))
  {
    renderableType = EGL_OPENGL_ES2_BIT;
    if (!m_pGLContext->ChooseConfig(renderableType))
    {
      m_pGLContext->Destroy();
      return false;
    }
  }

  CEGLAttributesVec contextAttribs;
  contextAttribs.Add({{EGL_CONTEXT_CLIENT_VERSION, (renderableType == EGL_OPENGL_ES3_BIT) ? 3 : 2}});

  if (!m_pGLContext->CreateContext(contextAttribs))
  {
    m_pGLContext->Destroy();
    return false;
  }

  if (CEGLUtils::HasExtension(GetEGLDisplay(), "EGL_ANDROID_native_fence_sync") &&
      CEGLUtils::HasExtension(GetEGLDisplay(), "EGL_KHR_fence_sync"))
  {
    m_eglFence = std::make_unique<KODI::UTILS::EGL::CEGLFence>(GetEGLDisplay());
  }

  // the coordinator presents on validated SoCs only: elsewhere its frame timing is unproven, and
  // the render thread releases frames as in stock
  const bool coordinator =
      aml_presentation_validated() &&
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoPresentationCoordinator;
  // On validated hardware the timekeeper owns display time and drives the
  // coordinator's video ticks. The timeline clock needs it; the shadow
  // comparison runs with it.
  m_tickOwner = coordinator && aml_presentation_validated() &&
                !XFILE::CFile::Exists("special://profile/tickowner_off");
  m_timelineClock = (aml_presentation_validated() &&
                     !XFILE::CFile::Exists("special://profile/timelineclock_off")) ||
                    aml_test_hook("timeline_clock");
  m_timekeeperShadow =
      m_timelineClock || aml_test_hook("timekeeper_shadow");
  StartTimekeeper();

  if (coordinator)
  {
    const bool ticks = m_tickOwner && m_timekeeper;
    m_coordinator = std::make_unique<CPresentationCoordinator>(
        m_amlDisplay->aml_get_Device_handle(), ticks ? m_timekeeper->TickFd() : -1,
        ticks ? m_timekeeper->CrtcId() : 0);
    if (!m_coordinator->Start())
      m_coordinator.reset();
  }
  OUTPUT::NoteCoordinatorStarted(m_coordinator != nullptr);
  KeepBootSlot(m_coordinator != nullptr);

  // 5.G2 GT-1 (D-G2-4, user ruling Q2 2026-11-21): the plane is on by default
  // on the SoCs it is validated on (not by the experimental opt-in), since 5.G2
  // draws on it; elsewhere it stays off as before. An explicit
  // advancedsettings.xml value always wins (graphicsplane 0 is the exit).
  const int configuredPlane =
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoGraphicsPlane;
  const bool planeFromFile = configuredPlane >= 0;
  const int graphicsPlane =
      planeFromFile ? configuredPlane : (aml_graphics_plane_validated() ? 1 : 0);
  CLog::Log(LOGINFO, "GPLANE graphicsplane={} ({})", graphicsPlane,
            planeFromFile ? "advancedsettings" : "default");
  if (graphicsPlane > 0 && !m_coordinator)
    // G commits through C; without it the HDR graphics stay on main's route B
    CLog::Log(LOGINFO, "GPLANE off (no coordinator)");
  // GT-7: the route's default, from what starts: before G's thread, whose start reads it
  const char* planeOff = nullptr;
  if (!m_coordinator)
    planeOff = "no coordinator";
  else if (graphicsPlane == 0)
    planeOff = "graphicsplane 0";
  else if (graphicsPlane == 2)
    planeOff = "graphicsplane test pattern";
  else if (!m_amlDisplay->HasOverlayPlane())
    planeOff = "no overlay plane";
  GRAPHICSTICK::LatchRequested(planeOff, planeFromFile);
  if (m_coordinator && graphicsPlane > 0)
  {
    m_graphicsPlane = std::make_unique<CGraphicsPlaneAML>(
        GetEGLDisplay(), m_amlGBMUtils->GetDevice(), m_amlDisplay->aml_get_Device_handle(),
        m_amlDisplay.get(), m_coordinator.get(), graphicsPlane == 2);
    if (!m_graphicsPlane->Start())
    {
      // Start() refuses only when the GUI's CRTC has no overlay plane
      CLog::Log(LOGINFO, "GPLANE off (no overlay plane)");
      m_graphicsPlane.reset();
    }
  }

  // a log-only thread: validated SoCs only (unvalidated audit step 2)
  if (aml_presentation_validated())
    WIRECLASS::CWireClassProbe::Get().Start();
  return true;
}

bool CWinSystemAmlogicGLESContext::DestroyWindowSystem()
{
  WIRECLASS::CWireClassProbe::Get().Stop();
  // 5.B3-10c: before W's stop, which drops later receipts (a plug-in after it must relight itself)
  OUTPUT::ExitHpdNoRestore();
  // the shutdown writes below run inline on main
  OUTPUT::COutputWorker::Get().Stop();

  // off while the coordinator runs and the GUI plane is still up to carry it
  // the jobs' raw copies of G and C (SDriveJob, m_wGraphicsPlane, m_wCoordinator) end with W:
  // its stop above ran or dropped every job, and a job built after it reads these nulls
  if (m_graphicsPlane)
  {
    m_graphicsPlane->Stop();
    m_wGraphicsPlane = nullptr;
    m_graphicsPlane.reset();
  }

  if (m_coordinator)
  {
    DetachGuiSurface();
    m_coordinator->Stop();
    m_wCoordinator = nullptr;
    m_coordinator.reset();
  }

  if (IsPresentationReady())
  {
    SetPresentationReady(false);
    m_amlDisplay->aml_set_drmDevice_active(false);
  }

  // normally gone at DestroyRenderSystem already, with the context current
  m_compositeShader.reset();

  m_pGLContext->DestroyContext();
  m_pGLContext->Destroy();
  const bool destroyed = CWinSystemAmlogic::DestroyWindowSystem();
  OUTPUT::CSettingsMirror::Get().Stop();
  OUTPUT::StopAccounting();
  return destroyed;
}

bool CWinSystemAmlogicGLESContext::CreateNewWindow(const std::string& name,
                                               bool fullScreen,
                                               RESOLUTION_INFO& res)
{
  RESOLUTION_INFO current_resolution;
  current_resolution.iWidth = current_resolution.iHeight = 0;
  MAINCOUPLING("GC GetStereoMode");
  const RenderStereoMode stereo_mode = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();

  // check for frac_rate_policy change
  int fractional_rate = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
  int cur_fractional_rate = m_amlDisplay->aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR);

  bool nativeGUI = aml_gui_native_for(
      CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
          CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING),
      res.iScreenWidth, res.iScreenHeight, res.fRefreshRate);

  MAINCOUPLING("GC GetHDRType");
  StreamHdrType hdrType = CServiceBroker::GetWinSystem()->GetGfxContext().GetHDRType();
  bool force_mode_switch_by_hdr = (m_hdrType != hdrType);
  bool force_mode_switch_by_stereo_mode = (m_stereo_mode != stereo_mode);
  bool force_mode_switch_by_fractional_rate = (cur_fractional_rate != fractional_rate);
  // 5.B2-5a: before GetHotPlug clears the flag
  const std::shared_ptr<SDriveShadow> shadow =
      m_outputWorkerStarted && DriveShadowOn()
          ? BeginDriveShadow(res, fullScreen, stereo_mode, hdrType, nativeGUI)
          : nullptr;
  bool force_mode_switch_by_hotplug = m_amlDisplay->GetHotPlug();
  bool force_mode_switch_by_wire = m_amlDisplay->aml_output_wire_stale();
  if (shadow)
  {
    SDriveShadow::Decision& d = shadow->main;
    d.hdr = force_mode_switch_by_hdr;
    d.frac = force_mode_switch_by_fractional_rate;
    d.stereo = force_mode_switch_by_stereo_mode;
    d.hotplug = force_mode_switch_by_hotplug;
    d.wire = force_mode_switch_by_wire;
  }

  // get current used resolution
  bool dark = false;
  if (!CurrentResolution(*m_amlDisplay, current_resolution, std::nullopt, dark))
  {
    CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext::{}: failed to receive current resolution", __FUNCTION__);
    if (shadow)
    {
      shadow->main.valid = false;
      PostDriveShadow(shadow, m_amlDisplay.get());
    }
    SetPresentationReady(false);
    return false;
  }

  const std::string new_hdrStr = CStreamDetails::HdrTypeToString(hdrType);
  const std::string old_hdrStr = CStreamDetails::HdrTypeToString(m_hdrType);
  CLog::Log(LOGDEBUG,
            "CWinSystemAmlogicGLESContext::{}: "
            "m_bWindowCreated: {}, "
            "hdrType: {}({}), "
            "force mode switch by - hdr: {}, frac rate: {}, stereo mode: {}, hotplug: {}, wire: {}",
            __FUNCTION__, m_bWindowCreated, new_hdrStr.empty() ? "none" : new_hdrStr,
            old_hdrStr.empty() ? "none" : old_hdrStr, force_mode_switch_by_hdr,
            force_mode_switch_by_fractional_rate, force_mode_switch_by_stereo_mode,
            force_mode_switch_by_hotplug, force_mode_switch_by_wire);
  CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: "
    "cur: iWidth: {:04d}, iHeight: {:04d}, iScreenWidth: {:04d}, iScreenHeight: {:04d}, fRefreshRate: {:02.2f}, dwFlags: {:02x}, nativeGUI: {}",
    __FUNCTION__,
    current_resolution.iWidth, current_resolution.iHeight, current_resolution.iScreenWidth, current_resolution.iScreenHeight,
    current_resolution.fRefreshRate, current_resolution.dwFlags, m_nativeGUI);
  CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: "
    "res: iWidth: {:04d}, iHeight: {:04d}, iScreenWidth: {:04d}, iScreenHeight: {:04d}, fRefreshRate: {:02.2f}, dwFlags: {:02x}, nativeGUI: {}",
    __FUNCTION__,
    res.iWidth, res.iHeight, res.iScreenWidth, res.iScreenHeight, res.fRefreshRate, res.dwFlags, nativeGUI);

  // check if mode switch is needed
  const bool heldFrac = HeldFracOnly(current_resolution, res,
                                     force_mode_switch_by_fractional_rate,
                                     FracReclockAsked());
  if (!dark && current_resolution.iWidth == res.iWidth &&
      current_resolution.iHeight == res.iHeight &&
      current_resolution.iScreenWidth == res.iScreenWidth &&
      current_resolution.iScreenHeight == res.iScreenHeight && m_bFullScreen == fullScreen &&
      (current_resolution.fRefreshRate == res.fRefreshRate || heldFrac) &&
      (current_resolution.dwFlags & D3DPRESENTFLAG_MODEMASK) ==
          (res.dwFlags & D3DPRESENTFLAG_MODEMASK) &&
      m_bWindowCreated && nativeGUI == m_nativeGUI && !force_mode_switch_by_hdr &&
      !force_mode_switch_by_hotplug && (!force_mode_switch_by_fractional_rate || heldFrac) &&
      !force_mode_switch_by_stereo_mode && !force_mode_switch_by_wire)
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: No need to create a new window{}",
              __FUNCTION__, heldFrac ? " (held 1000/1001 clock)" : "");
    if (shadow)
    {
      shadow->main.noop = true;
      shadow->main.reply = "done(noChange)";
      PostDriveShadow(shadow, m_amlDisplay.get());
    }
    EngagePendingDvOnMain(hdrType, "no mode set");
    return true;
  }

  // destroy old window, then create a new one
  DestroyWindow();
  OUTPUT::TestStopAt("3");

  // check if a forced mode switch is required
  if (force_mode_switch_by_hotplug)
  {
    m_force_mode_switch = true;
    m_hotplug_mode_switch = true;
  }
  else if (force_mode_switch_by_stereo_mode)
  {
    m_force_mode_switch = true;
  }
  else
  if (current_resolution.iWidth == res.iWidth && current_resolution.iHeight == res.iHeight &&
      current_resolution.iScreenWidth == res.iScreenWidth && current_resolution.iScreenHeight == res.iScreenHeight &&
      MathUtils::FloatEquals(current_resolution.fRefreshRate, res.fRefreshRate, 0.06f))
  {
    // same resolution, check frac rate and other parameter
    if (force_mode_switch_by_fractional_rate || force_mode_switch_by_hdr ||
        force_mode_switch_by_wire)
      m_force_mode_switch = true;
  }

  if (m_force_mode_switch)
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: force mode switch", __FUNCTION__);

  // a content start or a pick takes its 1000/1001 rate (24/30/60 families only), Kodi's start
  // resolution.ini's: a film before it can have left the other clock at the same mode string
  const float familyRate = std::round(res.fRefreshRate);
  const bool savedStart = !m_outputWorkerStarted && m_startLiveMode.has_value();
  m_frac_reclock = force_mode_switch_by_fractional_rate &&
                   (FracReclockAsked() || savedStart) &&
                   (familyRate == 24.0f || familyRate == 30.0f || familyRate == 60.0f);
  if (shadow)
  {
    shadow->main.force = m_force_mode_switch;
    shadow->main.fracReclock = m_frac_reclock;
    CAMLDisplay* const display = m_amlDisplay.get();
    m_shadowBefore = [shadow, display] { ShadowDecide(*display, *shadow); };
    m_shadowAfter = [shadow](bool committed, bool notConnected)
    { ShadowCommitted(*shadow, committed, notConnected); };
    m_driveShadow = shadow;
  }

  // refresh backup data
  const StreamHdrType oldHdrType = m_hdrType;
  const RenderStereoMode oldStereoMode = m_stereo_mode;
  const bool oldFullScreen = m_bFullScreen;
  const bool oldNativeGUI = m_nativeGUI;
  m_hdrType = hdrType;
  m_stereo_mode = stereo_mode;
  m_bFullScreen = fullScreen;
  m_nativeGUI = nativeGUI;

  const bool afterBootSet = m_outputWorkerStarted;
  if (!CWinSystemAmlogic::CreateNewWindow(name, fullScreen, res))
  {
    // Kodi's first set, to resolution.ini's mode or the setting's: the mode that runs is better
    // than no Kodi
    RESOLUTION_INFO live;
    if (!afterBootSet && !std::exchange(m_startModeRefused, true) &&
        m_amlDisplay->aml_get_native_resolution(&live) && !live.strId.empty() &&
        !StringUtils::EqualsNoCase(live.strId, "dummy_l"))
    {
      m_startLiveMode.reset();
      CServiceBroker::GetWinSystem()->GetGfxContext().ResetOverscan(live);
      CLog::Log(LOGWARNING, "CWinSystemAmlogicGLESContext::{}: mode {} refused, starting on {}",
                __FUNCTION__, res.strId, live.strId);
      res = live;
      CDisplaySettings::GetInstance().ApplyCalibrations();
      return CreateNewWindow(name, fullScreen, res);
    }
    // a rejected set: the live mode runs on, so the GUI comes back on it (C has no cleared
    // buffer for this epoch, as for an unparked set)
    if (!afterBootSet || !m_lastSetRejected || dark)
      return false;
    CLog::Log(LOGWARNING, "CWinSystemAmlogicGLESContext::{}: mode {} rejected, staying on {}",
              __FUNCTION__, res.strId, current_resolution.strId);
    m_hdrType = oldHdrType;
    m_stereo_mode = oldStereoMode;
    m_bFullScreen = oldFullScreen;
    m_nativeGUI = oldNativeGUI;
    m_nWidth = current_resolution.iWidth;
    m_nHeight = current_resolution.iHeight;
    m_fRefreshRate = current_resolution.fRefreshRate;
    if (!CreateSurfaceTail(current_resolution, afterBootSet))
      return false;
    m_bWindowCreated = true;
    m_fellBack = true;
    return false;
  }

  // the disc-session DV engage waits for this mode set, so the sink locks once
  EngagePendingDvOnMain(hdrType, "mode set");
  OUTPUT::TestStopAt("5");

  return CreateSurfaceTail(res, afterBootSet);
}

void CWinSystemAmlogicGLESContext::EngagePendingDvOnMain(StreamHdrType hdrType, const char* origin)
{
  // codec_dv #2 (12-12, ruled: post, don't wait): main never waits on W for the engage. What
  // main did after the wait follows the job instead: the wire probe's notice runs in it, and the
  // delay 0 display reset (CreateSurfaceTail) and the poll's reset wait for it (main's frame loop
  // reads the count), so the players still resume only on the engaged wire
  const WIRECLASS::Source source = WIRECLASS::FromHdrType(hdrType);
  ++m_dvEngagesPosted;
  if (aml_dv_engage_pending_disc_session(hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION,
                                         [this, origin, source]
                                         {
                                           WIRECLASS::CWireClassProbe::Get().Notify(origin,
                                                                                    source);
                                           --m_dvEngagesPosted;
                                           CLog::Log(LOGINFO,
                                                     "CWinSystemAmlogic: posted DV engage done "
                                                     "(main's {})",
                                                     origin);
                                         }))
    return;
  --m_dvEngagesPosted;
  WIRECLASS::CWireClassProbe::Get().Notify(origin, source);
}

bool CWinSystemAmlogicGLESContext::CreateSurfaceTail(const RESOLUTION_INFO& res, bool afterBootSet)
{
  uint32_t format = m_pGLContext->GetConfigAttrib(EGL_NATIVE_VISUAL_ID);
  // 5.B2-4: the new surface takes the epoch its detach started (never main's own)
  const bool surfaceEpoch = afterBootSet && SurfaceEpochOn() && m_coordinator;
  if (surfaceEpoch)
    m_surfaceEpoch = m_coordinator->UiEpoch();
  ResetGuiLockCap(res.iWidth, res.iHeight, format);
  if (!m_amlGBMUtils->CreateSurface(
          res.iWidth, res.iHeight, format, afterBootSet,
          surfaceEpoch ? std::optional<uint64_t>(m_surfaceEpoch) : std::nullopt))
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{} - failed to create GBM surface", __FUNCTION__);
    DestroyWindow();
    return false;
  }

  if (!m_pGLContext->CreatePlatformSurface(
          m_amlGBMUtils->GetSurface(),
          reinterpret_cast<EGLNativeWindowType>(m_amlGBMUtils->GetSurface())))
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{} - failed to create CreatePlatformSurface", __FUNCTION__);
    DestroyWindow();
    return false;
  }

  if (!m_pGLContext->BindContext())
  {
    DestroyWindow();
    return false;
  }

  // The new surface has no cached OSD frame for the dirty-driven GUI skip to
  // keep on screen.
  m_guiRepaintFrames = 3;

  // codec_dv #2: a newer set supersedes a reset still held for a posted engage
  m_resetAfterEngage = false;
  if (!m_delayDispReset && DisplayResetAllowed())
  {
    if (m_dvEngagesPosted.load() > 0)
    {
      m_resetAfterEngage = true;
      m_resetAfterEngageGen = m_windowLostGen;
      CLog::Log(LOGINFO, "CWinSystemAmlogic: display reset held for the posted DV engage");
    }
    else
      ResetDisplayNow(m_windowLostGen);
  }

  if (GetDRMConnected())
    SetPresentationReady(true);

  // booted without a display: the timekeeper starts with the first CRTC
  if (!m_timekeeper && StartTimekeeper() && m_coordinator && m_tickOwner)
    m_coordinator->SetTickSource(m_timekeeper->TickFd(), m_timekeeper->CrtcId());

  return true;
}

void CWinSystemAmlogicGLESContext::ResetDisplayNow(uint64_t lostGen)
{
  std::unique_lock<CCriticalSection> lock(m_resourceSection);
  // 5.B3-7a (O3): the caller's test, again inside the lock, with the set's lost generation
  if (OUTPUT::OrderingOn() && !ResetStillArmedLocked(lostGen, "delay 0"))
    return;
  // tell any shared resources
  for (std::vector<IDispResource *>::iterator i = m_resources.begin(); i != m_resources.end(); ++i)
  {
    (*i)->OnResetDisplay();
    LedgerReset(*i, 0ms);
  }
  LedgerResetDone();
  CloseLostSpan();
  DeliverRestoreSettled();
  lock.unlock();
  OUTPUT::TestStopAt("8");
}

bool CWinSystemAmlogicGLESContext::StartTimekeeper()
{
  const uint32_t crtc = GetDRMCrtcId();
  if (!(m_tickOwner || m_timekeeperShadow) || !crtc)
    return false;
  m_timekeeper =
      std::make_unique<CTimekeeper>(m_amlDisplay->aml_get_Device_handle(), crtc);
  if (!m_timekeeper->Start(m_timekeeperShadow))
  {
    m_timekeeper.reset();
    return false;
  }
  if (m_timelineClock)
    PRESENTATION::TimelineClockActive() = true;
  return true;
}

bool CWinSystemAmlogicGLESContext::InitRenderSystem()
{
  if (!CRenderSystemGLES::InitRenderSystem())
    return false;

  // Build the GUI composite program now, with the context current and no
  // render-manager lock held: built at the first composite Configure instead,
  // its 19-41 ms compile would stall the presentation coordinator's tick
  // (design §16.14). Kept for the session on validated hardware.
  if (aml_presentation_validated())
  {
    const auto start = std::chrono::steady_clock::now();
    const bool built = BuildCompositeShader();
    CLog::Log(LOGINFO, "CWinSystemAmlogicGLESContext: GUI composite program {} in {} ms",
              built ? "built" : "FAILED",
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count());
    // 5.G2 GT-2: compositeAvailable is main's to publish, once after this build
    DISPLAYSTATE::RegimeInit(built, UseLimitedColor(), GetGuiSdrPeakLuminance());
  }
  return true;
}

bool CWinSystemAmlogicGLESContext::DestroyRenderSystem()
{
  // the last point with the context and surface current (DestroyWindow unbinds it)
  m_compositeShader.reset();
  return CRenderSystemGLES::DestroyRenderSystem();
}

bool CWinSystemAmlogicGLESContext::BuildCompositeShader()
{
  // diag, for the TV look of the composite-unavailable fallback (ScalarPq):
  // special://profile/gcomposite_fail fails the build as a compile failure would
  // (one stat per build or composite Configure, never per frame)
  if (aml_test_hook("gcomposite_fail"))
  {
    CLog::Log(LOGWARNING, "CWinSystemAmlogicGLESContext: GUI composite refused (gcomposite_fail)");
    m_compositeShader.reset();
    m_guiCompositeTransfer = 0;
    return false;
  }

  // the range is compiled in: a kept program built for the other range is rebuilt
  const bool limited = UseLimitedColor();
  if (m_compositeShader && m_compositeShaderLimited == limited)
    return true;

  std::string defines;
  if (limited)
    defines += "#define KODI_LIMITED_RANGE 1\n";
  m_compositeShaderLimited = limited;
  m_compositeShader = std::make_unique<CGuiCompositeShaderGLES>(defines, true);
  // a new program has no LUTs
  m_guiCompositeTransfer = 0;
  if (!m_compositeShader->CompileAndLink())
  {
    CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to compile GUI composite shader");
    m_compositeShader.reset();
    return false;
  }
  return true;
}

bool CWinSystemAmlogicGLESContext::DestroyWindow()
{
  // the GUI plane still shows its last buffer, which carries the off commit;
  // at a mode switch the plane comes back with the next graphics frame
  if (m_graphicsPlane)
    m_graphicsPlane->SwitchOff("destroy_window");
  DetachGuiSurface();
  if (!SB3PROBE::On())
  {
    m_pGLContext->DestroySurface();
    return CWinSystemAmlogic::DestroyWindow();
  }
  // 5.B2 M5 (SB3 probe, log only): whether this destroy's RmFB took the UI plane off
  const auto steadyNs = []
  {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  };
  SB3PROBE::ArmRmFb();
  const int64_t destroyStart = steadyNs();
  m_pGLContext->DestroySurface();
  const int64_t destroyEnd = steadyNs();
  const SB3PROBE::RmFbResult rmFb = SB3PROBE::TakeRmFb();
  CLog::Log(LOGINFO,
            "SB3 egl destroyed mono={} took_us={} rmfb={} first_fb={} first_at_us={} first_us={}",
            destroyEnd, (destroyEnd - destroyStart) / 1000, rmFb.count, rmFb.firstFb,
            rmFb.count ? (rmFb.firstNs - destroyStart) / 1000 : -1, rmFb.firstUs);
  return CWinSystemAmlogic::DestroyWindow();
}

bool CWinSystemAmlogicGLESContext::ResizeWindow(int newWidth, int newHeight, int newLeft, int newTop)
{
  CRenderSystemGLES::ResetRenderSystem(newWidth, newHeight);
  return true;
}

bool CWinSystemAmlogicGLESContext::SetFullScreen(bool fullScreen, RESOLUTION_INFO& res, bool blankOtherDisplays)
{
  // 5.B2-5b: after the boot set, which stays inline (ruling 4, MC-40)
  if (OUTPUT::ModeSetsOnW())
    return SetFullScreenOnW(fullScreen, res);

  const uint64_t ledgerSet = m_ledgerSet;
  const int guiLocked = m_guiLocked;
  m_guiDiscarded = 0;
  const bool created = CreateNewWindow("", fullScreen, res);
  if (!created)
    ++m_failedSets;
  // fell back: the GUI is back on the live mode at GC's previous row, which GC reverts to
  const bool fellBack = std::exchange(m_fellBack, false);
  const char* const outcome = created ? "ok" : fellBack ? "fell-back" : "failed";
  if (const auto shadow = std::exchange(m_driveShadow, nullptr))
  {
    NoteDriveShadowBackups();
    ShadowLog(*shadow, m_ledgerSet, outcome);
  }
  // 5.B2-1: once per mode set that reached its lost walk
  if (m_ledgerSet != ledgerSet)
  {
    if (!created && !fellBack)
      LedgerSetFailed();
    CLog::Log(LOGINFO, "OUTPUTDRIVE set={} {} guiLocked {} discarded {}", m_ledgerSet.load(),
              outcome, guiLocked, m_guiDiscarded);
    m_guiLockedLogSet = created ? m_ledgerSet.load() : 0;
  }
  if (!created)
    return false;

  CRenderSystemGLES::ResetRenderSystem(res.iWidth, res.iHeight);
  return true;
}

std::shared_ptr<SDriveShadow> CWinSystemAmlogicGLESContext::BeginDriveShadow(
    const RESOLUTION_INFO& res,
    bool fullScreen,
    RenderStereoMode stereo,
    StreamHdrType hdrType,
    bool nativeGUI)
{
  static uint64_t id = 0;
  bool seeded;
  {
    std::unique_lock lock(s_shadowMutex);
    seeded = s_shadowBackupsVersion != 0;
  }
  if (!seeded)
    NoteDriveShadowBackups();

  auto shadow = std::make_shared<SDriveShadow>();
  shadow->id = ++id;
  shadow->res = res;
  shadow->fullScreen = fullScreen;
  shadow->stereo = stereo;
  shadow->hdrType = hdrType;
  shadow->nativeGUI = nativeGUI;
  shadow->hotplug = m_amlDisplay->PeekHotPlug();
  // the request's RAII scope ends with RM's set call, so it is taken here
  shadow->fracRequest = FracReclockAsked();
  shadow->jobsStarted = OUTPUT::COutputWorker::Get().JobsStarted();
  std::unique_lock lock(s_shadowMutex);
  shadow->backupsVersion = s_shadowBackupsVersion;
  return shadow;
}

void CWinSystemAmlogicGLESContext::NoteDriveShadowBackups()
{
  std::unique_lock lock(s_shadowMutex);
  if (m_appliedCommitSeq < s_shadowBackupsSeq)
    return;
  s_shadowBackups = {m_hdrType, m_stereo_mode, m_bFullScreen, m_nativeGUI, m_bWindowCreated};
  ++s_shadowBackupsVersion;
  s_shadowBackupsSeq = m_appliedCommitSeq;
}

void CWinSystemAmlogicGLESContext::NoteAppliedReply(const SDriveJob& job)
{
  m_appliedCommitSeq = std::max(m_appliedCommitSeq, job.commitSeq);
  if (job.runOrdinal >= m_appliedSet.runOrdinal)
    m_appliedSet = {job.runOrdinal, job.own, job.originRm, job.hotplug, job.postActivation};
}

bool CWinSystemAmlogicGLESContext::SetFullScreenOnW(bool fullScreen, RESOLUTION_INFO& res)
{
  m_guiDiscarded = 0;

  // 5.B3-7b (M9): GC's set inside a hotplug reply's adopt takes W's Restore, posting nothing
  if (auto adopt = std::exchange(m_adoptJob, nullptr))
  {
    // W's Restore ran synchronously before its reply was queued
    GUISNAPSHOT::NoteModeSeq(adopt->modeSeq);
    if (SupersededOnW(*adopt))
      return false;
    const auto handlerStart = std::chrono::steady_clock::now();
    const bool created = ApplyDriveReply(*adopt);
    OUTPUT::NoteDriveReply(adopt->kind, adopt->failedUnbound);
    ReportDriveSet(*adopt, created, -1,
                   std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - handlerStart)
                       .count(),
                   false);
    NoteDriveShadowBackups();
    if (!created)
      return false;
    CRenderSystemGLES::ResetRenderSystem(res.iWidth, res.iHeight);
    return true;
  }

  // 5.B3-7b: P5-9's timer on W waits while main's request is on W or being applied
  struct SMainRequest
  {
    SMainRequest(std::atomic_int& count, std::atomic_bool& stale) : m_count(count)
    {
      stale = true;
      ++m_count;
    }
    ~SMainRequest() { --m_count; }
    std::atomic_int& m_count;
  } mainRequest(m_mainRequests, m_guiInputsStale);

  // the request, read on main as CreateNewWindow reads it (r2 N2: W reads no CSettings)
  auto job = std::make_shared<SDriveJob>();
  // 5.E2-8b D5b (r9 L4): the recovery set of a Start adopt's throw takes the id reserved for it
  const char* origin = OUTPUT::CurrentRequestOrigin();
  // code review B-L2: by its own origin, so a hotplug catch's recovery set never takes it
  if (m_startRecovery.id && !m_startRecovery.taken && origin &&
      std::string_view(origin) == "start-recovery")
  {
    job->id = m_startRecovery.id;
    m_startRecovery.taken = true;
  }
  else
    job->id = OUTPUT::NextDriveId();
  job->own = true;
  // D5b: how main tells behind-gui (never from the window at the adopt)
  if (CServiceBroker::GetGUI())
    job->postActivation =
        CServiceBroker::GetGUI()->GetWindowManager().GetActiveWindow() == WINDOW_FULLSCREEN_VIDEO;
  job->res = res;
  job->resIndex = OUTPUT::DriveResolution();
  job->fbName = m_framebuffer_name;
  job->fullScreen = fullScreen;
  MAINCOUPLING("GC GetStereoMode");
  job->stereo = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();
  job->nativeGUI = aml_gui_native_for(
      CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
          CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING),
      res.iScreenWidth, res.iScreenHeight, res.fRefreshRate);
  MAINCOUPLING("GC GetHDRType");
  job->hdrType = CServiceBroker::GetWinSystem()->GetGfxContext().GetHDRType();
  job->hotplug = m_amlDisplay->GetHotPlug();
  job->fracRequest = FracReclockAsked();
  job->originRm = OUTPUT::DriveOriginRm();
  job->filmStart = OUTPUT::DriveFilmStart();
  job->delay = OUTPUT::CSettingsMirror::Get().GetInt("videoscreen.delayrefreshchange");
  job->uiFormat = m_pGLContext->GetConfigAttrib(EGL_NATIVE_VISUAL_ID);
  job->backups = {m_hdrType, m_stereo_mode, m_bFullScreen, m_nativeGUI, m_bWindowCreated};
  job->coordinator = m_coordinator.get();
  job->graphicsPlane = m_graphicsPlane.get();
  job->guiLocked = m_guiLocked;
  job->hotplugTables = m_hotplugTables;
  const uint64_t postedBefore = m_drivePosted;
  m_drivePosted = job->id;
  const bool pickOrigin = origin && std::string_view(origin) == "user-pick";
  job->midLock = aml_midplaytx_on() && !job->hotplug &&
                 ((job->originRm && !job->filmStart) || (!job->originRm && pickOrigin)) &&
                 OUTPUT::COutputWorker::UnpackWord(OUTPUT::COutputWorker::Get().LoadWord()).f != 0;
  // r1 L7: MidPlay for RM's decision, Restore for the hotplug set, Settings otherwise
  job->lane = job->hotplug    ? OUTPUT::Lane::RESTORE
              : job->originRm ? OUTPUT::Lane::MIDPLAY
                              : OUTPUT::Lane::SETTINGS;

  const auto posted = std::chrono::steady_clock::now();
  // 5.E2-12a D0.3: a request W defers, holds or drops answers main at once
  const auto onVerdict = [job, pickOrigin](OUTPUT::COutputWorker::DeferVerdict verdict,
                                           uint64_t reqId, uint32_t reqF)
  {
    using V = OUTPUT::COutputWorker::DeferVerdict;
    {
      std::unique_lock lock(job->mutex);
      job->verdict = verdict == V::DEFERRED ? OUTPUT::DriveReply::DEFERRED
                     : verdict == V::HELD   ? OUTPUT::DriveReply::HELD
                                            : OUTPUT::DriveReply::DROPPED;
      job->deferredReply = verdict != V::DROPPED;
      job->done = true;
    }
    job->cond.notify_all();
    if (verdict == V::DEFERRED && pickOrigin)
    {
      DISPLAYSTATE::STxInboxEntry entry;
      entry.kind = DISPLAYSTATE::STxInboxEntry::Kind::PICK_DEFERRED;
      entry.reqId = reqId;
      entry.f = reqF;
      entry.res = job->res;
      DISPLAYSTATE::PostTxInbox(std::move(entry));
    }
  };
  OUTPUT::COutputWorker::Get().PostRequest(job->lane, "mode set",
                                    [this, job]
                                    {
                                      // a throw replies failed, and main is answered
                                      try
                                      {
                                        RunModeSetJob(*job);
                                      }
                                      catch (const std::exception& e)
                                      {
                                        CLog::Log(LOGERROR, "OUTPUTDRIVE request {} threw: {}",
                                                  job->id, e.what());
                                        job->kind = OUTPUT::DriveReply::FAILED;
                                      }
                                      catch (...)
                                      {
                                        CLog::Log(LOGERROR, "OUTPUTDRIVE request {} threw",
                                                  job->id);
                                        job->kind = OUTPUT::DriveReply::FAILED;
                                      }
                                      if (OUTPUT::SettleOnW())
                                        SettleAfterJob(*job);
                                      bool late, guiSetKept;
                                      {
                                        std::unique_lock lock(job->mutex);
                                        job->done = true;
                                        late = job->abandoned || job->deferredReply;
                                        guiSetKept = job->guiSetKept;
                                      }
                                      job->cond.notify_all();
                                      // 5.E2-8b D4 step 7 (r6 L4): the late reply
                                      if (guiSetKept)
                                        DISPLAYSTATE::GuiSetInFlightEnded();
                                      if (late)
                                      {
                                        // a hotplug job waits for main's apply of it
                                        // (P13); counted first, so main's clear of the flag
                                        // sees the count
                                        ++m_lateReplies;
                                        m_guiInputsStale = true;
                                        std::unique_lock lock(s_lateMutex);
                                        s_late.push_back(job);
                                      }
                                    },
                                    onVerdict);

  // design §4.5: the gfx lock released across the wait (every recursion level); ERROR at 5 s,
  // given up at 15 s
  bool gaveUp = false;
  {
    CSingleExit gfxExit(CServiceBroker::GetWinSystem()->GetGfxContext());
    std::unique_lock lock(job->mutex);
    const auto done = [&job] { return job->done; };
    if (!job->cond.wait_for(lock, 5s, done))
    {
      CLog::Log(LOGERROR, "RPTIMEOUT setfullscreen: OUTPUTDRIVE request {} still waiting after "
                          "5000 ms", job->id);
      if (!job->cond.wait_for(lock, 10s, done))
      {
        job->abandoned = true;
        // 5.E2-8b (r6 L4): the job may still sit on W; P's Dekker step waits until it ends
        job->guiSetKept = DISPLAYSTATE::KeepGuiSetInFlight();
        gaveUp = true;
      }
    }
  }
  // 5.E2-12a D0.3 (r2 M-1): not run now: nothing of the job is read (a replay may be writing it)
  OUTPUT::DriveReply verdict;
  {
    std::unique_lock lock(job->mutex);
    verdict = job->verdict;
  }
  if (verdict != OUTPUT::DriveReply::NONE)
  {
    m_drivePosted = postedBefore;
    CLog::Log(LOGINFO, "OUTPUTDRIVE request {} {}", job->id, OUTPUT::DriveReplyName(verdict));
    OUTPUT::NoteDriveReply(verdict);
    return false;
  }
  const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - posted)
                          .count();
  // 5.V3-3: a job still W's (the give-up) is recorded by its late reply
  if (aml_geometrytick_inputs_on())
  {
    std::unique_lock lock(job->mutex);
    if (job->done)
      GUISNAPSHOT::NoteModeSeq(job->modeSeq);
  }

  bool created = false;
  bool fellBack = false;
  bool superseded = false;
  if (gaveUp)
  {
    // the outcome is unknown, not a failure: RM does not retry on it (review S1/S2); main's
    // ledger lines wait for the reply, which is applied when it comes if no request followed
    CLog::Log(LOGERROR,
              "OUTPUTDRIVE request {} given up after 15000 ms; its reply is applied when it "
              "comes, if it is still the latest request",
              job->id);
    SetPresentationReady(false);
    // the wire is unknown to main now: the next set runs in full
    m_bWindowCreated = false;
    OUTPUT::NoteDriveReply(OUTPUT::DriveReply::GAVE_UP);
  }
  else if (SupersededOnW(*job))
  {
    superseded = true;
    OUTPUT::NoteDriveReply(job->kind, job->failedUnbound);
  }
  else
  {
    const auto handlerStart = std::chrono::steady_clock::now();
    created = ApplyDriveReply(*job);
    OUTPUT::NoteDriveReply(job->kind, job->failedUnbound);
    ReportDriveSet(*job, created, waitMs,
                   std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - handlerStart)
                       .count(),
                   false);
    // 5.B3-7b: W's backups for its Restore
    if (m_wHotplug)
      NoteDriveShadowBackups();
    fellBack = job->fellBack;
  }
  if (gaveUp || (!created && !superseded) || fellBack)
    ++m_failedSets;
  if (!gaveUp)
    NoteStartRecoveryReply(*job, created && !fellBack);
  // fell back: the live mode runs at GC's previous row, which GC reverts to
  if (!created || fellBack)
    return false;

  CRenderSystemGLES::ResetRenderSystem(res.iWidth, res.iHeight);
  return true;
}

bool CWinSystemAmlogicGLESContext::SupersededOnW(const SDriveJob& job)
{
  // O2's epoch rule for main's own replies: a W hotplug job can tear the surface down between
  // this set's job and its handler; then that job's reply rebuilds, at C's current epoch
  if (!m_wHotplug || !job.tornDown || job.uiEpoch == m_coordinator->UiEpoch())
    return false;
  NoteAppliedReply(job);
  m_driveApplied = std::max(m_driveApplied, job.id);
  m_hdrType = job.result.hdrType;
  m_stereo_mode = job.result.stereo;
  m_bFullScreen = job.result.fullScreen;
  m_nativeGUI = job.result.nativeGUI;
  m_bWindowCreated = false;
  SetPresentationReady(false);
  NoteDriveShadowBackups();
  CLog::Log(LOGERROR,
            "OUTPUTDRIVE request {} reply {}: its epoch {} is not C's current {} (a W set since), "
            "main's backups only",
            job.id, OUTPUT::DriveReplyName(job.kind), job.uiEpoch, m_coordinator->UiEpoch());
  return true;
}

void CWinSystemAmlogicGLESContext::ReportDriveSet(
    const SDriveJob& job, bool created, int64_t waitMs, int64_t handlerMs, bool late)
{
  CLog::Log(late ? LOGERROR : LOGINFO,
            "OUTPUTDRIVE set request={} ledger={} origin={} reply={} handler={} park={} park_ms={} "
            "off_ms={} lost_ms={} commit_ms={} engage_ms={} wait_ms={} handler_ms={} "
            "uiepoch={} off={} guiLocked {}{}{}",
            job.id, job.ledgerSet,
            job.start      ? (job.start->midplay ? "p-midplay" : "start")
            : job.originRm ? "rm"
            : job.hotplug  ? "hotplug"
                           : "main",
            OUTPUT::DriveReplyName(job.kind), created ? "ok" : "failed",
            job.unparked ? "unacked" : job.parkRetried ? "retried" : "acked", job.parkMs,
            job.offMs, job.lostMs, job.commitMs, job.engageMs, waitMs, handlerMs, job.uiEpoch,
            !job.tornDown ? "-" : job.offRefused ? "refused" : "done", job.guiLocked,
            job.fellBack ? " fell-back" : "", late ? " (late)" : "");
  // 5.B2-1: once per mode set that reached its lost walk, from the job's own record (never a
  // compare of the live counter, which a job main gave up on may still move)
  if (job.lostWalked)
  {
    if (!created)
      LedgerSetFailed();
    // 5.B2-6, Q9: W committed but main's handler failed (no GUI surface): the set stays paused,
    // its SETTLE is dropped (W's FAILED reply logged this ERROR on W already)
    if (!created && job.kind != OUTPUT::DriveReply::FAILED && OUTPUT::SettleGatesOnW())
      // 5.V2-10 (Q14): W's SETTLE resumes them; C's cleared buffer stays up until main recovers
      CLog::Log(LOGERROR,
                "LEDGER set={} lost {} (request {}): GUI surface failed after a committed set: "
                "video resumed, GUI not ready",
                job.ledgerSet, m_ledgerLost.load(), job.id);
    else if (!created && job.kind != OUTPUT::DriveReply::FAILED && OUTPUT::SettleOnW())
      SettleHandlerFailed(job);
    CLog::Log(LOGINFO, "OUTPUTDRIVE set={} {} guiLocked {} discarded {}", job.ledgerSet,
              created ? "ok" : "failed", job.guiLocked, m_guiDiscarded);
    m_guiLockedLogSet = created ? job.ledgerSet : 0;
  }
}

void CWinSystemAmlogicGLESContext::RunModeSetJob(SDriveJob& job)
{
  // On W. Reads no CSettings and no plain member of main's: main waits (or gave up, an ERROR
  // path), so its state comes in the request and goes back in the reply. Today's
  // CreateNewWindow sequence, in today's order (5.B2-5c: the lost walk moved to after the park).
  const auto start = std::chrono::steady_clock::now();
  const auto sinceStart = [&start]
  {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - start)
        .count();
  };
  CAMLDisplay* const display = m_amlDisplay.get();
  const RESOLUTION_INFO& res = job.res;
  job.result = job.backups;
  // 5.E2-8b D5: this job's run ordinal (W bumped it at the dequeue); a set that returns before
  // its commit, or throws, carries the commit sequence current at its end
  job.runOrdinal = OUTPUT::COutputWorker::Get().JobsStarted();
  struct SCommitSeqAtEnd
  {
    explicit SCommitSeqAtEnd(SDriveJob& job) : m_job(job) {}
    ~SCommitSeqAtEnd()
    {
      if (!m_job.commitSeq)
        m_job.commitSeq = OUTPUT::CommitSeq();
    }
    SDriveJob& m_job;
  } commitSeqAtEnd(job);

  // the decision (GLES CreateNewWindow), from the request and W's own reads (D1)
  const int fractional_rate = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
  const int cur_fractional_rate =
      display->aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR);
  const bool force_mode_switch_by_hdr = job.backups.hdrType != job.hdrType;
  const bool force_mode_switch_by_stereo_mode = job.backups.stereo != job.stereo;
  const bool force_mode_switch_by_fractional_rate = cur_fractional_rate != fractional_rate;
  // 5.E2-11 D2.6: the set after a deferred Restore (the Start job, main's set, the owed Restore)
  // always commits, with the Restore's flags: lost walk, SETTLE, the reset, the handler
  job.restoreOwed = (job.start || job.own || job.hotplug) && m_wRestoreOwed.load();
  if (job.restoreOwed)
  {
    CLog::Log(LOGINFO, "OUTPUTDRIVE request {} discharges the owed restore (forced{})", job.id,
              !job.route && m_wOwedRoute ? ", the deferred read's dark route" : "");
    // D2.6: a dark, unbound link takes the routing commit, as the Restore it replaces would
    if (!job.route && m_wOwedRoute)
      job.route = m_wOwedRoute;
    if (job.start || (job.own && job.originRm))
      m_wOwedFilmRow = DISPLAYSTATE::FactsOf(job.res);
  }
  const bool force_mode_switch_by_hotplug = job.hotplug || job.restoreOwed;
  const bool force_mode_switch_by_wire = display->aml_output_wire_stale();
  // 5.G-4 (docs/phase5_g0_design.md §4.4, G-D8): a VS10 press is written inside the freeze and
  // always committed, so the wire's colour attributes follow the core
  const int vs10 = job.start ? job.start->vs10 : -1;
  // 5.G-5 (§4.5): a setting job takes the same freeze-first branch, its body before the commit
  const bool setting = job.start && job.start->setting;
  const bool bodyFirst = vs10 >= 0 || setting;

  RESOLUTION_INFO current_resolution;
  current_resolution.iWidth = current_resolution.iHeight = 0;
  if (OUTPUT::TestFailUnbound())
  {
    job.kind = OUTPUT::DriveReply::FAILED;
    job.failedUnbound = true;
    return;
  }
  bool dark = false;
  bool unbound = false;
  if (!CurrentResolution(*display, current_resolution, job.nativeGUI, dark,
                         job.route ? &*job.route : nullptr, &unbound))
  {
    CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext::{}: failed to receive current resolution",
              __FUNCTION__);
    job.kind = OUTPUT::DriveReply::FAILED;
    job.failedUnbound = display->aml_dark_refused_unbound();
    return;
  }

  const std::string new_hdrStr = CStreamDetails::HdrTypeToString(job.hdrType);
  const std::string old_hdrStr = CStreamDetails::HdrTypeToString(job.backups.hdrType);
  CLog::Log(LOGDEBUG,
            "CWinSystemAmlogicGLESContext::{}: "
            "m_bWindowCreated: {}, "
            "hdrType: {}({}), "
            "force mode switch by - hdr: {}, frac rate: {}, stereo mode: {}, hotplug: {}, wire: {}",
            __FUNCTION__, job.backups.windowCreated, new_hdrStr.empty() ? "none" : new_hdrStr,
            old_hdrStr.empty() ? "none" : old_hdrStr, force_mode_switch_by_hdr,
            force_mode_switch_by_fractional_rate, force_mode_switch_by_stereo_mode,
            force_mode_switch_by_hotplug, force_mode_switch_by_wire);
  CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: "
    "cur: iWidth: {:04d}, iHeight: {:04d}, iScreenWidth: {:04d}, iScreenHeight: {:04d}, fRefreshRate: {:02.2f}, dwFlags: {:02x}, nativeGUI: {}",
    __FUNCTION__,
    current_resolution.iWidth, current_resolution.iHeight, current_resolution.iScreenWidth, current_resolution.iScreenHeight,
    current_resolution.fRefreshRate, current_resolution.dwFlags, job.backups.nativeGUI);
  CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: "
    "res: iWidth: {:04d}, iHeight: {:04d}, iScreenWidth: {:04d}, iScreenHeight: {:04d}, fRefreshRate: {:02.2f}, dwFlags: {:02x}, nativeGUI: {}",
    __FUNCTION__,
    res.iWidth, res.iHeight, res.iScreenWidth, res.iScreenHeight, res.fRefreshRate, res.dwFlags, job.nativeGUI);

  // check if mode switch is needed
  const bool heldFrac = HeldFracOnly(current_resolution, res,
                                     force_mode_switch_by_fractional_rate, job.fracRequest);
  if (!dark && current_resolution.iWidth == res.iWidth &&
      current_resolution.iHeight == res.iHeight &&
      current_resolution.iScreenWidth == res.iScreenWidth &&
      current_resolution.iScreenHeight == res.iScreenHeight &&
      job.backups.fullScreen == job.fullScreen &&
      (current_resolution.fRefreshRate == res.fRefreshRate || heldFrac) &&
      (current_resolution.dwFlags & D3DPRESENTFLAG_MODEMASK) ==
          (res.dwFlags & D3DPRESENTFLAG_MODEMASK) &&
      job.backups.windowCreated && job.nativeGUI == job.backups.nativeGUI &&
      !force_mode_switch_by_hdr && !force_mode_switch_by_hotplug &&
      (!force_mode_switch_by_fractional_rate || heldFrac) && !force_mode_switch_by_stereo_mode &&
      !force_mode_switch_by_wire && !bodyFirst)
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: No need to create a new window{}",
              __FUNCTION__, heldFrac ? " (held 1000/1001 clock)" : "");
    // 5.E2-8b D5 step 2: a Start job commits here, before its hold and DV engage
    if (job.start && !job.start->Cas({DISPLAYSTATE::StartJobState::PARKING},
                                     DISPLAYSTATE::StartJobState::COMMITTED))
    {
      job.kind = OUTPUT::DriveReply::DROPPED;
      return;
    }
    // D7: parked only for a disc engage the set carries (today's engage runs parked); no
    // not-ready, no lost walk
    const bool dvPicture = job.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION;
    {
      std::optional<CAmlPresenterHold> hold;
      // its own site: not a set's PARK record, not counted by outputdrive_cstall's n (N5)
      if (dvPicture && aml_dv_disc_engage_pending())
        hold.emplace("mode set no-op");
      aml_dv_engage_pending_disc_session(dvPicture);
    }
    WIRECLASS::CWireClassProbe::Get().Notify("no mode set", WIRECLASS::FromHdrType(job.hdrType));
    job.kind = OUTPUT::DriveReply::DONE_NO_CHANGE;
    if (job.start)
    {
      job.commitSeq = OUTPUT::CommitSeq();
      job.start->OutputDone(false, job.commitSeq);
    }
    return;
  }

  // design §4.2 step 1: the park (not-ready is main's, from the reply). Not acked in 2 s: W
  // waits 500 ms more on the same held epoch (no release, no second PARK record). Not acked then,
  // the set runs unparked as today's park timeout does, and still takes the GUI plane off before
  // the commit, as today's unacked DetachSurface and EGL destroy do; only C's cleared buffer is
  // left out for that set
  CAmlPresenterHold hold("mode set");
  if (!hold.Parked())
  {
    CLog::Log(LOGWARNING, "OUTPUTDRIVE request {}: PARK not acked in 2 s, waiting 500 ms more",
              job.id);
    job.parkRetried = true;
    hold.Rewait(500);
  }
  // 5.E2-8b D5 step 3: a Start job a GUI set or P's exit dropped during its park is released
  // here: C skipped its UI commits while held, no plane went off
  if (job.start && !job.start->Cas({DISPLAYSTATE::StartJobState::PARKING},
                                   DISPLAYSTATE::StartJobState::COMMITTED))
  {
    CLog::Log(LOGINFO, "PARK released (start job dropped) T={} request {}", job.start->T, job.id);
    job.kind = OUTPUT::DriveReply::DROPPED;
    return;
  }
  // 5.E2-10 §4: a join's kept picture is not shown on the start's new mode
  if (job.start && !job.start->midplay && aml_frame_kept() && !aml_transaction_skip("keptdrop"))
    aml_drop_kept_frame("start job output change");
  if (job.start)
    StartTestStopAt(*job.start, "parked", [] { return false; });
  job.parkMs = sinceStart();
  OUTPUT::TestStopAt("1");
  job.armDelay = true;
  if (OUTPUT::SettleOnW())
    SettleSupersede(job);
  job.unparked = !hold.Parked();
  if (job.unparked)
    CLog::Log(LOGERROR,
              "PARK not acked twice: set runs unparked, plane off before the commit (request {}, "
              "n={})",
              job.id, ++s_unparkedSets);

  // WSA CreateNewWindow's lost walk. 5.B2-5c: right after the park (design §4.2 step 2), before
  // the planes off; outputdrive_order "today" and the skip keep B2-5b's order, after them
  const bool lostFirst = LostFirstSwitch();
  const auto lostWalk = [&]
  {
    job.lostGen = LostWalk();
    job.lostWalked = true;
    job.ledgerSet = m_ledgerSet.load();
    job.lostMs = sinceStart();
    CLog::Log(LOGINFO, "OUTPUTDRIVE B2-5c order={} set={}", lostFirst ? "lost-first" : "today",
              job.ledgerSet);
  };
  if (lostFirst)
  {
    lostWalk();
    // a throw in the planes off now comes after the lost: the reply must not keep the window,
    // or the next set can come out a no-change one and leave the lost owed
    job.result.windowCreated = false;
  }

  // step 3, at DestroyWindow's place in today's order: the graphics plane off, then rule S1'
  // (X1's GUI plane off, every GUI buffer back, the UI surface epoch); the EGL surface stays
  // until main's handler. 5.B2-7: both offs run by C in its held branch
  uint64_t epoch = job.coordinator->UiEpoch() + 1;
  if (OUTPUT::PlaneOffOnC())
    job.offRefused = !job.coordinator->PlanesOffForModeSet(
        job.graphicsPlane ? std::function<drmModeAtomicReqPtr(uint32_t)>(
                                [display](uint32_t primaryFb)
                                { return display->BuildOverlayOffRequest(primaryFb); })
                          : nullptr,
        [display] { return display->BuildUiPlaneOffRequestLocked(); }, epoch, job.uiFormat,
        !job.unparked);
  else
  {
    if (job.graphicsPlane)
      job.graphicsPlane->SwitchOff("mode_set");
    job.offRefused = !job.coordinator->ReclaimUiForModeSet(
        epoch, display->BuildUiPlaneOffRequestLocked(), job.uiFormat, !job.unparked);
  }
  job.uiEpoch = epoch;
  job.tornDown = true;
  job.result.windowCreated = false;
  job.offMs = sinceStart();
  OUTPUT::TestStopAt("3");

  // check if a forced mode switch is required
  bool force_mode_switch = false;
  bool hotplug_mode_switch = false;
  // 5.B3-9a: the routing commit is the link's one bring-up: neither flag, so no UPDATE after it
  const bool routing = dark && unbound;
  if (routing)
    CLog::Log(LOGINFO, "LINK commit kind=routing mode={} frac={}", res.strId, fractional_rate);
  else if (force_mode_switch_by_hotplug)
  {
    force_mode_switch = true;
    hotplug_mode_switch = true;
  }
  else if (force_mode_switch_by_stereo_mode)
  {
    force_mode_switch = true;
  }
  else if (current_resolution.iWidth == res.iWidth && current_resolution.iHeight == res.iHeight &&
           current_resolution.iScreenWidth == res.iScreenWidth &&
           current_resolution.iScreenHeight == res.iScreenHeight &&
           MathUtils::FloatEquals(current_resolution.fRefreshRate, res.fRefreshRate, 0.06f))
  {
    // same resolution, check frac rate and other parameter
    if (force_mode_switch_by_fractional_rate || force_mode_switch_by_hdr ||
        force_mode_switch_by_wire || bodyFirst)
      force_mode_switch = true;
  }

  if (force_mode_switch)
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: force mode switch", __FUNCTION__);

  // a content start takes the content's 1000/1001 rate (24/30/60 families only)
  const float familyRate = std::round(res.fRefreshRate);
  const bool frac_reclock = force_mode_switch_by_fractional_rate && job.fracRequest &&
                            (familyRate == 24.0f || familyRate == 30.0f || familyRate == 60.0f);

  // refresh backup data
  job.result = {job.hdrType, job.stereo, job.fullScreen, job.nativeGUI, false};

  // WSA CreateNewWindow: the lost walk (B2-5b's order), then the commit
  if (!lostFirst)
    lostWalk();
  if (vs10 >= 0)
  {
    aml_dv_set_vs10_mode_now(static_cast<unsigned int>(vs10));
    job.start->vs10Written = true;
    CLog::Log(LOGINFO, "OUTPUTDRIVE request {} vs10 written inside the freeze (commit forced)",
              job.id);
  }
  if (setting)
  {
    CLog::Log(LOGINFO, "MIDPLAY setting {} inside the freeze (request {}, commit forced)",
              job.start->settingName ? job.start->settingName : "?", job.id);
    job.start->setting();
  }
  // 5.E2-9a (transaction_commitstall, D7): W hangs inside the Start job's commit, after its walk
  const bool startHooks = job.start && !job.start->midplay;
  if (startHooks)
    if (const int ms = aml_transaction_hooks().commitStallMs; ms > 0)
    {
      CLog::Log(LOGWARNING, "TXTEST commitstall {} ms T={} request {}", ms, job.start->T, job.id);
      KODI::TIME::Sleep(std::chrono::milliseconds(ms));
    }

  // 5.E2-7 (D2a): on a real loss path session the commit's e+1 comes before the first link
  // write (draft42:104), a failed commit bumped too
  const bool wordAhead = aml_transaction_loss_real();
  if (wordAhead)
  {
    // 5.E2-11 D3.2: a Restore inside an open start's STARTING is row 10
    const auto open = job.hotplug && aml_transaction_loss_in_start() ? DISPLAYSTATE::TxOpenJob()
                                                                      : nullptr;
    OUTPUT::COutputWorker::Get().WordCommitAhead(open ? static_cast<uint32_t>(open->T) : 0);
  }
  // 5.E2-8b (transaction_commitfail): the Start job's commit fails, nothing written
  const bool commitFail = startHooks && aml_transaction_hooks().commitFail;
  if (commitFail)
    CLog::Log(LOGWARNING, "TXTEST commitfail T={} request {}", job.start->T, job.id);
  const bool committed =
      !commitFail &&
      display->set_native_resolution(res, job.fbName, job.stereo, force_mode_switch,
                                     hotplug_mode_switch, frac_reclock,
                                     force_mode_switch_by_hotplug && !routing &&
                                         OUTPUT::LinkRequestOn());
  if (routing)
    display->aml_log_routed(*job.route, committed);
  // today's true with no display and no hotplug set (r1 M5)
  const bool notConnected = committed && display->aml_set_not_connected();
  job.fellBack = !committed && !commitFail && !routing && !dark && display->aml_set_rejected();
  if (job.fellBack)
  {
    job.liveRes = current_resolution;
    // the next set decides from the mode that still runs
    job.result = job.backups;
    job.result.windowCreated = true;
    CLog::Log(LOGWARNING, "OUTPUTDRIVE request {} rejected {}: kept {} (fell back)", job.id,
              res.strId, current_resolution.strId);
  }
  // 5.E2-8b D5 step 4: every set that reaches its commit, a failed one too
  job.commitSeq = OUTPUT::NextCommitSeq();
  OUTPUT::TestStopAt("4");
  if (committed)
  {
    job.modeSeq = DISPLAYSTATE::PublishMode(*display, res, !job.fullScreen);
    // N3 / r1 B1: counted, and the timing bumped, before the unpark
    DISPLAYSTATE::NoteCommit();
    aml_timing_inputs_bump();
    // unparked: C may still be presenting; its cleared buffer is left out for this set
    if (!job.unparked)
      job.coordinator->PrepareClearedUi(res.iWidth, res.iHeight, epoch,
                                        [display](uint32_t fb, int& w, int& h)
                                        { return display->BuildFlipRequestLocked(fb, w, h); });
  }
  else if (job.fellBack && !job.unparked)
    job.coordinator->PrepareClearedUi(job.liveRes.iWidth, job.liveRes.iHeight, epoch,
                                      [display](uint32_t fb, int& w, int& h)
                                      { return display->BuildFlipRequestLocked(fb, w, h); });
  OUTPUT::TestStopAt("6");
  // where main took the time after its commit job: the delay counts from here
  job.modeSetAt = std::chrono::steady_clock::now();
  // 5.E2-3: the shadow word's epoch, after the park and the delay's mark (E2-3 review L3)
  if (!wordAhead && aml_transaction_shadow_on() && committed)
    OUTPUT::COutputWorker::Get().WordCommitted(notConnected);
  if (wordAhead)
    OUTPUT::COutputWorker::Get().WordCommitResult(committed, notConnected);
  job.commitMs = sinceStart();

  if (committed)
  {
    job.result.windowCreated = true;
    // the disc-session DV engage waits for this mode set, so the sink locks once
    aml_dv_engage_pending_disc_session(job.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION);
    WIRECLASS::CWireClassProbe::Get().Notify("mode set", WIRECLASS::FromHdrType(job.hdrType));
    OUTPUT::TestStopAt("5");
  }
  job.engageMs = sinceStart();
  // transaction_notcommitted: only the reply's kind; the word keeps the real display state
  const bool forceNotCommitted =
      committed && !notConnected && startHooks && aml_transaction_hooks().notCommitted;
  if (forceNotCommitted)
    CLog::Log(LOGWARNING, "TXTEST notcommitted T={} request {}", job.start->T, job.id);
  job.kind = !committed                       ? OUTPUT::DriveReply::FAILED
             : notConnected || forceNotCommitted ? OUTPUT::DriveReply::NOT_COMMITTED
                                                 : OUTPUT::DriveReply::DONE;
  // 5.E2-11 D2.6: a committed, connected set discharges it; a marked set that found no display
  // ends it too (the link is down: its reconnect brings its own Restore), so it never outlives
  // the start's commit
  if (job.kind == OUTPUT::DriveReply::DONE && m_wRestoreOwed.exchange(false))
    CLog::Log(LOGINFO, "OUTPUTDRIVE request {} committed: the owed restore discharged", job.id);
  else if (job.restoreOwed && job.kind == OUTPUT::DriveReply::NOT_COMMITTED &&
           m_wRestoreOwed.exchange(false))
    CLog::Log(LOGINFO, "OUTPUTDRIVE request {} not committed (no display): the owed restore "
                       "ends, the reconnect restores",
              job.id);
  if (!m_wRestoreOwed)
  {
    m_wOwedRoute.reset();
    m_wOwedFilmRow.reset();
  }
  // 5.E2-11 gate 3: the video's own committed set (the Start job, RM's) is the video's mode: GC's
  // row lags it (a legacy retry after a failed start job committed 50 Hz while GC still read the
  // GUI's 24 Hz; the next job recorded that and the reconnect restored it). E2-8b D5's window
  // still resets it from the start's commit to the adopt
  if (aml_transaction_loss_in_start() && job.kind == OUTPUT::DriveReply::DONE &&
      (job.start || (job.own && job.originRm)))
    RecordVideoModeAtCommit(job.res, job.id);
  // 5.E2-12b-2 (r2 M-1, code review H-1): a committed set (not a Restore) is W's last commit for
  // the file (the pin's fallback with the link out) and refreshes a gap's / an owed mark's target
  if (job.kind == OUTPUT::DriveReply::DONE && !job.hotplug && aml_disc_screen_hold())
    OUTPUT::COutputWorker::Get().RefreshTarget(
        OUTPUT::COutputWorker::UnpackWord(OUTPUT::COutputWorker::Get().LoadWord()).f,
        DISPLAYSTATE::FactsOf(job.res));
  if (job.start)
    StartCommitted(job, committed);
  // step 7: the unpark, at the hold's end
}

bool CWinSystemAmlogicGLESContext::ApplyDriveReply(SDriveJob& job)
{
  NoteAppliedReply(job);
  // P5-64: a set of main's own maps GC again
  if (job.kind == OUTPUT::DriveReply::DONE || job.kind == OUTPUT::DriveReply::DONE_NO_CHANGE)
    m_gcRowStale = false;
  m_driveApplied = std::max(m_driveApplied, job.id);
  // W's backups into main's members (main writes its own, r1 M9)
  m_hdrType = job.result.hdrType;
  m_stereo_mode = job.result.stereo;
  m_bFullScreen = job.result.fullScreen;
  m_nativeGUI = job.result.nativeGUI;
  if (job.tornDown)
  {
    m_nWidth = job.res.iWidth;
    m_nHeight = job.res.iHeight;
    m_fRefreshRate = job.res.fRefreshRate;
  }
  // today's not-ready: WSA CreateNewWindow and DestroyWindow, or the failed decision
  if (job.kind != OUTPUT::DriveReply::DONE_NO_CHANGE)
    SetPresentationReady(false);
  // r2 N4 / rev 3.1: armed for every reply that today reaches WSA's arming; after a failure
  // presentation stays not-ready, so the armed reset waits for a successful set's.
  // 5.B2-6: W's SETTLE instead; a reset main armed (the inline boot set's) is superseded
  if (OUTPUT::SettleOnW())
  {
    if (job.armDelay)
      m_delayDispReset = false;
  }
  else if (job.armDelay && job.delay > 0)
    ArmDelayedReset(job.delay,
                    job.tornDown ? job.modeSetAt : std::chrono::steady_clock::now());
  // 5.B3-7a (O3): an armed poll resets for this set's walk too (today's, at delay 0 as well)
  if (m_delayDispReset && job.lostWalked)
    m_pollLostGen = job.lostGen;

  switch (job.kind)
  {
    case OUTPUT::DriveReply::DONE_NO_CHANGE:
      return true;
    case OUTPUT::DriveReply::DONE:
    case OUTPUT::DriveReply::NOT_COMMITTED:
      if (const int ms = OUTPUT::TestHandlerStallMs(); ms > 0)
      {
        CLog::Log(LOGWARNING, "VCONFIGURE test stall {} ms before the handler of request {}", ms,
                  job.id);
        KODI::TIME::Sleep(std::chrono::milliseconds(ms));
      }
      // R4-L2: not-committed ran the reclaim too, so it rebuilds
      return RebuildGuiSurface(job, job.res);
    default:
      if (job.fellBack)
      {
        m_nWidth = job.liveRes.iWidth;
        m_nHeight = job.liveRes.iHeight;
        m_fRefreshRate = job.liveRes.fRefreshRate;
        return RebuildGuiSurface(job, job.liveRes);
      }
      m_bWindowCreated = job.result.windowCreated;
      if (job.tornDown && job.kind == OUTPUT::DriveReply::FAILED)
        m_lastFailedEpoch = job.uiEpoch;
      // Q9 (a): the film stays paused, the GUI frozen, until a set succeeds
      if (job.tornDown)
        CLog::Log(LOGERROR,
                  "OUTPUTDRIVE request {} {}: presentation not ready until a set succeeds",
                  job.id, OUTPUT::DriveReplyName(job.kind));
      return false;
  }
}

bool CWinSystemAmlogicGLESContext::RebuildGuiSurface(const SDriveJob& job,
                                                     const RESOLUTION_INFO& size)
{
  // rule S1', main's handler
  CPresentationCoordinator* const coordinator = m_coordinator.get();
  const uint64_t newEpoch = job.uiEpoch;
  bool forgot = false;
  {
    // 1. the asserts first: every buffer main locked is in C's returned list, and C holds no
    //    buffer below the epoch (C's own excluded); nothing else is applied before (R4-M3, SM2)
    const auto drained = [&]
    {
      coordinator->TakeReturned(m_guiReturned, m_guiReturnedEpochs);
      return !coordinator->HoldsUiEpochBelow(newEpoch) &&
             static_cast<int>(m_guiReturned.size()) == m_guiLocked;
    };
    // 2. read once, never waited for (I1): S1''s reclaim (ReclaimPlane, on W or C) handed every
    //    buffer below the epoch back before the reply was queued, and a submit after it is
    //    refused at once, so a miss here is an m_guiLocked leak (a count with no buffer behind
    //    it), which no wait would end
    const bool ok = drained();
    if (!ok)
    {
      // 3. no retry, nothing left unbounded
      CLog::Log(LOGERROR, "UI epoch not drained: guiLocked {} returned {} at epoch {}", m_guiLocked,
                m_guiReturned.size(), newEpoch);
      coordinator->ForgetUiEpoch(newEpoch);
      coordinator->TakeReturned(m_guiReturned, m_guiReturnedEpochs);
      forgot = true;
    }

    // 4. into the still-old surface: only buffers below the epoch
    int released = 0;
    for (size_t i = 0; i < m_guiReturned.size(); i++)
    {
      if (m_guiReturnedEpochs[i] >= newEpoch)
        CLog::Log(LOGERROR, "UIEPOCH ASSERT a buffer of epoch {} back at the rebuild for epoch {}",
                  m_guiReturnedEpochs[i], newEpoch);
      else if (m_amlGBMUtils->Release(m_guiReturned[i], m_guiReturnedEpochs[i]))
        released++;
    }
    m_guiReturned.clear();
    m_guiReturnedEpochs.clear();
    m_guiLocked -= released;
    if (m_guiLocked != 0)
    {
      CLog::Log(LOGERROR, "UIEPOCH ASSERT guiLocked {} at the EGL destroy (epoch {})", m_guiLocked,
                newEpoch);
      m_guiDiscarded += m_guiLocked;
      m_guiLocked = 0;
    }
  }

  // 5. the EGL destroy: the GUI plane is already off (S1'), so normally no RmFB disables it
  const bool planeMayBeUp = job.offRefused || forgot;
  if (!SB3PROBE::On())
    m_pGLContext->DestroySurface();
  else
  {
    SB3PROBE::ArmRmFb();
    const auto destroyStart = std::chrono::steady_clock::now();
    m_pGLContext->DestroySurface();
    const auto destroyEnd = std::chrono::steady_clock::now();
    const SB3PROBE::RmFbResult rmFb = SB3PROBE::TakeRmFb();
    const int64_t destroyStartNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       destroyStart.time_since_epoch())
                                       .count();
    CLog::Log(LOGINFO, "SB3 egl destroyed (handler) took_us={} rmfb={} first_fb={} first_at_us={} "
                       "first_us={}",
              std::chrono::duration_cast<std::chrono::microseconds>(destroyEnd - destroyStart)
                  .count(),
              rmFb.count, rmFb.firstFb,
              rmFb.count ? (rmFb.firstNs - destroyStartNs) / 1000 : -1, rmFb.firstUs);
  }
  if (planeMayBeUp)
    CLog::Log(LOGERROR, "PLANE ui may go off at the EGL destroy's RmFB (epoch {}, {})", newEpoch,
              forgot ? "epoch forgotten" : "off refused");
  CWinSystemAmlogic::DestroyWindow();

  // 6. the new surface, with the job's epoch (never main's own)
  uint32_t format = m_pGLContext->GetConfigAttrib(EGL_NATIVE_VISUAL_ID);
  m_surfaceEpoch = newEpoch;
  ResetGuiLockCap(size.iWidth, size.iHeight, format);
  // SM6: a failure here is "done, handler failed": no surface, presentation not ready, C's
  // buffer up, GC restored by the caller (no WINDOW_RESIZE); no detach or hold (R4-L3)
  bool created = m_amlGBMUtils->CreateSurface(size.iWidth, size.iHeight, format, true, newEpoch);
  if (!created)
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{} - failed to create GBM surface",
              __FUNCTION__);
  else if (!m_pGLContext->CreatePlatformSurface(
               m_amlGBMUtils->GetSurface(),
               reinterpret_cast<EGLNativeWindowType>(m_amlGBMUtils->GetSurface())))
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{} - failed to create CreatePlatformSurface",
              __FUNCTION__);
    created = false;
  }
  else if (!m_pGLContext->BindContext())
    created = false;
  if (!created)
  {
    m_pGLContext->DestroySurface();
    CLog::Log(LOGERROR, "OUTPUTDRIVE request {} done, handler failed: no GUI surface", job.id);
    return false;
  }
  m_bWindowCreated = job.result.windowCreated;

  // The new surface has no cached OSD frame for the dirty-driven GUI skip to
  // keep on screen.
  m_guiRepaintFrames = 3;

  // at delay 0, after the unpark (5.B2-5b), in today's place after the surface; 5.B2-6: unless
  // W's SETTLE has it (a film start's lock wait)
  if (!job.settleArmed && !m_delayDispReset && DisplayResetAllowed())
    ResetDisplayNow(job.lostGen);

  if (GetDRMConnected())
    SetPresentationReady(true);
  m_settleHandled = job.id;

  // booted without a display: the timekeeper starts with the first CRTC
  if (!m_timekeeper && StartTimekeeper() && m_coordinator && m_tickOwner)
    m_coordinator->SetTickSource(m_timekeeper->TickFd(), m_timekeeper->CrtcId());
  return true;
}

void CWinSystemAmlogicGLESContext::SettleSupersede(const SDriveJob& job)
{
  SSettle& settle = m_settle;
  if (!settle.armed)
    return;
  SettleWaitsMainEnds();
  CLog::Log(LOGINFO,
            "LEDGER settle set={} superseded by request {} before its reset ({} ms after its "
            "commit): lost {} owed into the next set (union)",
            settle.ledgerSet, job.id,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - settle.modeSetAt)
                .count(),
            m_ledgerLost.load());
  settle.armed = false;
  m_settleArmedPub = false;
  ++settle.gen;
  m_resetPending = false;
  if (const auto start = std::exchange(settle.start, nullptr))
    if (!(job.hotplug && SettleCarry(start)))
      start->SettleDone(DISPLAYSTATE::StartSettleKind::SUPERSEDED);
}

bool CWinSystemAmlogicGLESContext::SettleCarry(const std::shared_ptr<DISPLAYSTATE::SStartJob>& start)
{
  // 5.E2-11 D3.1: the open start's SETTLE, superseded by a Restore or cancelled by a loss, is
  // delivered by the next Restore to its committed row instead of ending the start
  if (!aml_transaction_loss_in_start() || aml_transaction_skip("restorecarry") ||
      DISPLAYSTATE::TxOpenJob() != start || m_wStartCommit.job.lock() != start)
    return false;
  if (m_wOwedStart != start)
  {
    DropStaleCarry();
    m_wOwedStart = start;
    m_wOwedStartRow = m_wStartCommit.row;
  }
  CLog::Log(LOGINFO, "SETTLE set={} start T={} carried to the next Restore", m_settle.ledgerSet,
            start->T);
  return true;
}

void CWinSystemAmlogicGLESContext::DropStaleCarry()
{
  // a stop, Back, Next or exit since the carry: the start is no longer the open job
  const auto open = DISPLAYSTATE::TxOpenJob();
  if (m_wOwedStart && m_wOwedStart != open)
  {
    const auto start = std::exchange(m_wOwedStart, nullptr);
    CLog::Log(LOGINFO, "SETTLE start T={} carry dropped: the start is no longer open", start->T);
    start->SettleDone(DISPLAYSTATE::StartSettleKind::CANCELLED);
  }
  if (m_settle.carried && m_settle.start && m_settle.start != open)
  {
    const auto start = std::exchange(m_settle.start, nullptr);
    m_settle.carried = false;
    CLog::Log(LOGINFO, "SETTLE set={} start T={} carry dropped: the start is no longer open",
              m_settle.ledgerSet, start->T);
    start->SettleDone(DISPLAYSTATE::StartSettleKind::CANCELLED);
  }
}

std::optional<DISPLAYSTATE::ModeFacts> CWinSystemAmlogicGLESContext::CarriedStartRow()
{
  DropStaleCarry();
  // carried, or riding on a Restore's armed SETTLE (a second loss in it: the same row)
  if (!m_wOwedStart && !(m_settle.armed && m_settle.carried && m_settle.start))
    return std::nullopt;
  return m_wOwedStartRow;
}

void CWinSystemAmlogicGLESContext::SettleWaitsMainEnds()
{
  SSettle& settle = m_settle;
  if (!settle.waitsMain)
    return;
  CLog::Log(LOGINFO, "SETTLE set={} waits main: handled={} ready={} hotplugPending={} {} ms",
            settle.ledgerSet, (settle.waitsMain & 1) ? 1 : 0, (settle.waitsMain & 2) ? 1 : 0,
            (settle.waitsMain & 4) ? 1 : 0,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - settle.waitsMainSince)
                .count());
  settle.waitsMain = 0;
}

void CWinSystemAmlogicGLESContext::SettleCancel(const char* why, bool lostGen)
{
  SSettle& settle = m_settle;
  SettleWaitsMainEnds();
  CLog::Log(LOGINFO, "SETTLE set={} request={} dropped: {}", settle.ledgerSet, settle.request,
            why);
  settle.armed = false;
  m_settleArmedPub = false;
  ++settle.gen;
  m_resetPending = false;
  if (const auto start = std::exchange(settle.start, nullptr))
    if (!(lostGen && SettleCarry(start)))
      start->SettleDone(DISPLAYSTATE::StartSettleKind::CANCELLED);
}

void CWinSystemAmlogicGLESContext::SettleHandlerFailed(const SDriveJob& job)
{
  CLog::Log(LOGERROR,
            "LEDGER owed after failed set set={} lost {} (request {}, handler failed): no reset "
            "until a set succeeds",
            job.ledgerSet, m_ledgerLost.load(), job.id);
  // before the post: a check already queued drops it too. m_settleHandled never names a request
  // whose handler failed, so no check can reset it meanwhile
  m_settleFailed = job.id;
  OUTPUT::COutputWorker::Get().Post(OUTPUT::Lane::RESTORE, "settle drop",
                                    [this, id = job.id]
                                    {
                                      if (m_settle.armed && m_settle.request == id)
                                        SettleCancel("its handler failed");
                                    });
}

void CWinSystemAmlogicGLESContext::SettleAfterJob(SDriveJob& job)
{
  // 5.E2-8b D5 step 5: a Start job's final reply from each return that arms nothing
  const auto startSettle = [&job](DISPLAYSTATE::StartSettleKind kind)
  {
    if (job.start)
      job.start->SettleDone(kind);
  };
  // 5.E2-11 D3.1: a carried start's SETTLE rides only on a Restore that arms its own on the
  // start's row; any other end of this Restore ends it (today's exit)
  struct SCarryEnd
  {
    std::shared_ptr<DISPLAYSTATE::SStartJob> start;
    uint64_t request;
    ~SCarryEnd()
    {
      if (!start)
        return;
      CLog::Log(LOGINFO, "SETTLE start T={} not delivered by restore request {}: cancelled",
                start->T, request);
      start->SettleDone(DISPLAYSTATE::StartSettleKind::CANCELLED);
    }
  } carried{job.hotplug ? std::exchange(m_wOwedStart, nullptr) : nullptr, job.id};
  const auto unarmed = [&job]
  {
    switch (job.kind)
    {
      case OUTPUT::DriveReply::DONE_NO_CHANGE:
        return DISPLAYSTATE::StartSettleKind::NO_CHANGE;
      case OUTPUT::DriveReply::FAILED:
        return DISPLAYSTATE::StartSettleKind::FAILED;
      case OUTPUT::DriveReply::FAILED_PARK:
        return DISPLAYSTATE::StartSettleKind::FAILED_PARK;
      default:
        return DISPLAYSTATE::StartSettleKind::NOT_ARMED;
    }
  };
  // no park: a no-change or a failed decision; an armed SETTLE stays, as today's timer
  if (!job.armDelay)
  {
    startSettle(unarmed());
    return;
  }
  if (job.kind == OUTPUT::DriveReply::FAILED)
  {
    startSettle(DISPLAYSTATE::StartSettleKind::FAILED);
    // Q9 (a): presentation stays not ready and nothing resets until a set succeeds
    if (!job.fellBack)
    {
      CLog::Log(LOGERROR,
                "LEDGER owed after failed set set={} lost {} (request {}): no reset until a set "
                "succeeds",
                job.ledgerSet, m_ledgerLost.load(), job.id);
      return;
    }
  }
  // at delay 0 main's handler resets at once, as today, except at a film start (Q6, D8), a
  // mid-play set (G-1) and a hotplug Restore under a playing video (G-D1: the resume waits for
  // the sink as a start does); a start with no display (not-committed) keeps the reset at once.
  // A fell-back set resets as at delay 0: the sink saw no mode change
  const bool restorePlaying = job.hotplug && DISPLAYSTATE::GetGuiInputs().videoPlaying;
  const int delay = job.fellBack ? 0 : job.delay;
  const bool lockWait =
      delay <= 0 && (job.fellBack ? restorePlaying
                                  : job.kind == OUTPUT::DriveReply::DONE &&
                                        (job.filmStart || job.midLock || restorePlaying));
  // 5.V2-10 (Q13): W arms it at delay 0 too, a start with no display included; main resets at
  // no delay
  const bool gatesOnW = OUTPUT::SettleGatesOnW();
  const bool atOnce = gatesOnW && delay <= 0 && !lockWait;
  if (gatesOnW)
    m_settleCommitted = job.id;
  if (delay <= 0 && !lockWait && !atOnce)
  {
    if (!job.fellBack)
      startSettle(unarmed());
    return;
  }

  SSettle& settle = m_settle;
  SettleWaitsMainEnds();
  const uint64_t gen = ++settle.gen;
  settle.armed = true;
  m_settleArmedPub = true;
  settle.request = job.id;
  settle.ledgerSet = job.ledgerSet;
  settle.lostGen = job.lostGen;
  settle.modeSetAt = job.modeSetAt;
  settle.delay = std::chrono::milliseconds(lockWait || atOnce ? 0 : delay * 100);
  settle.lockWait = lockWait;
  settle.atOnce = atOnce;
  settle.lockedReads = 0;
  settle.unreadableLogged = false;
  // a fell-back set's start had its FAILED above
  settle.start = job.fellBack ? nullptr : job.start;
  settle.carried = false;
  if (carried.start && job.kind == OUTPUT::DriveReply::DONE &&
      SameRow(DISPLAYSTATE::FactsOf(job.res), m_wOwedStartRow) &&
      DISPLAYSTATE::TxOpenJob() == carried.start)
  {
    settle.start = std::exchange(carried.start, nullptr);
    settle.carried = true;
  }
  if (!OUTPUT::COutputWorker::Get().PostAfter(OUTPUT::Lane::RESTORE, "settle",
                                              std::chrono::milliseconds(0),
                                              [this, gen] { SettleCheck(gen); }))
  {
    settle.armed = false;
    m_settleArmedPub = false;
    if (settle.carried)
      carried.start = settle.start;
    settle.start.reset();
    if (!job.fellBack)
      startSettle(DISPLAYSTATE::StartSettleKind::STOPPING);
    if (gatesOnW)
    {
      // only at Kodi's exit (the player is closed first): main resets at no delay
      CLog::Log(LOGWARNING, "SETTLE set={} request={} not armed: W is stopping, reset dropped",
                job.ledgerSet, job.id);
      job.settleArmed = true;
      return;
    }
    // W is stopping: main's handler resets as at delay 0
    CLog::Log(LOGWARNING, "SETTLE set={} request={} not armed: W is stopping", job.ledgerSet,
              job.id);
    return;
  }
  m_resetPending = true;
  job.settleArmed = true;
  CLog::Log(LOGINFO, "SETTLE set={} request={} armed: delay {} ms{}", job.ledgerSet, job.id,
            settle.delay.count(),
            !lockWait       ? (atOnce ? ", at once (delay 0)" : "")
            : job.filmStart ? ", sink lock wait (film start at delay 0)"
            : job.start     ? ", sink lock wait (mid-play at delay 0, origin=p-midplay)"
            : job.originRm  ? ", sink lock wait (mid-play at delay 0, origin=main-decision)"
            : restorePlaying && !job.midLock ? ", sink lock wait (a Restore while playing, delay 0)"
                            : ", sink lock wait (mid-play at delay 0, origin=user-pick)");
}

void CWinSystemAmlogicGLESContext::SettleCheck(uint64_t gen)
{
  SSettle& settle = m_settle;
  if (!settle.armed || settle.gen != gen)
    return;
  // 5.V2-10 (Q14): a GUI-surface failure after the commit does not hold the video and audio
  const bool gatesOnW = OUTPUT::SettleGatesOnW();
  if (!gatesOnW && m_settleFailed == settle.request)
  {
    SettleCancel("its handler failed");
    return;
  }
  const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - settle.modeSetAt);
  const auto cap = settle.delay + 3000ms;

  // today's SinkLockedAfterModeSet on W's clock: two locked reads 50 ms apart, the first no
  // sooner than 100 ms after the commit; an unreadable lock (G12B) counts as locked there
  if (!settle.atOnce && settle.lockedReads < 2 && since >= 100ms && since <= cap)
  {
    const int locked = aml_hdmi_sink_locked();
    if (locked < 0)
    {
      settle.lockedReads = 2;
      if (!settle.unreadableLogged)
      {
        settle.unreadableLogged = true;
        CLog::Log(LOGINFO, "SETTLE set={} sink lock unreadable: the 100 ms floor stands for it",
                  settle.ledgerSet);
      }
    }
    else if (locked == 1)
      settle.lockedReads++;
    else
      settle.lockedReads = 0;
  }
  const bool locked = settle.lockedReads >= 2;

  // once the set's handler has run; then as main's poll at delay > 0 (presentation ready, no
  // hotplug pending), as the handler's reset at delay 0
  const bool due = settle.atOnce || (since >= settle.delay && (locked || since > cap));
  // 5.V2-10 (Q12): W's own facts instead of main's handler flags; the connected read at delay > 0
  // only, as main's handler reset tests none
  const bool waitsW =
      gatesOnW && due &&
      (m_settleCommitted != settle.request ||
       (settle.delay.count() > 0 && !settle.lockWait && !GetDRMConnected()));
  const unsigned int waitsMain =
      !due ? 0
           : (gatesOnW ? 0
                       : (m_settleHandled != settle.request ? 1 : 0) |
                             (!settle.lockWait && !IsPresentationReady() ? 2 : 0)) |
                 (IsHotplugPending() ? 4 : 0);
  if (waitsMain)
  {
    if (!settle.waitsMain)
      settle.waitsMainSince = std::chrono::steady_clock::now();
    settle.waitsMain |= waitsMain;
  }
  if (due && !waitsW && !waitsMain && DisplayResetAllowed())
  {
    // 5.B3-7a (O3): the test above, again inside the lock, with the set's lost generation; a
    // drop ends this SETTLE unreset (owed to the next reset), as a supersede does
    std::unique_lock<CCriticalSection> lock(m_resourceSection, std::defer_lock);
    const bool ordering = OUTPUT::OrderingOn();
    if (ordering)
    {
      // hotplugworker_settlegap (test only): the window between the test and the lock, widened
      if (const int gapMs = OUTPUT::TestHotplugSettleGapMs(); gapMs > 0)
      {
        CLog::Log(LOGINFO, "HOTPLUG settle test gap {} ms", gapMs);
        KODI::TIME::Sleep(std::chrono::milliseconds(gapMs));
      }
      lock.lock();
      if (!ResetStillArmedLocked(settle.lostGen, "settle"))
      {
        SettleCancel("lost generation superseded", true);
        return;
      }
    }
    SettleWaitsMainEnds();
    settle.armed = false;
    m_settleArmedPub = false;
    m_resetPending = false;
    if (settle.delay.count() > 0)
      CLog::Log(LOGINFO, "CWinSystemAmlogic: display reset {} ms after the mode set ({})",
                since.count(), locked ? "delay and sink lock" : "sink never locked");
    CLog::Log(LOGINFO, "SETTLE set={} request={} reset on W {} ms after the commit: {} (delay {} "
                       "ms, lock wait {})",
              settle.ledgerSet, settle.request, since.count(),
              settle.atOnce ? "at once" : (locked ? "sink locked" : "sink never locked"),
              settle.delay.count(), settle.lockWait ? 1 : 0);
    if (!ordering)
      lock.lock();
    for (IDispResource* resource : m_resources)
    {
      resource->OnResetDisplay();
      LedgerReset(resource, settle.delay);
    }
    LedgerResetDone();
    CloseLostSpan();
    DeliverRestoreSettled();
    lock.unlock();
    // 5.E2-4: SettleDone{T, e} (shadow)
    if (aml_transaction_shadow_on())
      OUTPUT::COutputWorker::Get().ShadowSettleDone(settle.request);
    if (const auto start = std::exchange(settle.start, nullptr))
    {
      if (settle.carried)
        CLog::Log(LOGINFO, "SETTLE set={} start T={} delivered by restore request {}",
                  settle.ledgerSet, start->T, settle.request);
      start->SettleDone(DISPLAYSTATE::StartSettleKind::DONE);
    }
    OUTPUT::TestStopAt("8");
    return;
  }

  // the next check: the lock's 100 ms floor, then 50 ms reads (and polls); once locked, the
  // delay's end; past the cap only main's handler or a later set is waited for
  std::chrono::milliseconds next = 50ms;
  if (since < 100ms && !settle.atOnce)
    next = 100ms - since;
  else if (locked && since < settle.delay)
    next = settle.delay - since;
  else if (since > cap)
    next = 250ms;
  // an unlocked sink resets at the cap itself: the 50 ms reads drift and would land up to 50 ms
  // past it
  if (!locked && since <= cap)
    next = std::min(next, cap + 1ms - since);
  if (!OUTPUT::COutputWorker::Get().PostAfter(OUTPUT::Lane::RESTORE, "settle", next,
                                              [this, gen] { SettleCheck(gen); }))
  {
    // W is stopping: this SETTLE ends unreset
    if (const auto start = std::exchange(settle.start, nullptr))
      start->SettleDone(DISPLAYSTATE::StartSettleKind::STOPPING);
  }
}

bool CWinSystemAmlogicGLESContext::MessagePump()
{
  // 5.B2-5b (r1 L11): a reply main gave up on, applied normally when it comes (GC goes old ->
  // old -> new), only if no request was posted since, and only from the top-level loop, never
  // from a modal dialog's nested pump
  std::vector<std::shared_ptr<SDriveJob>> late;
  if (!CServiceBroker::GetGUI() || !CServiceBroker::GetGUI()->GetWindowManager().IsNested())
  {
    std::unique_lock lock(s_lateMutex);
    late.swap(s_late);
  }
  for (const auto& job : late)
  {
    GUISNAPSHOT::NoteModeSeq(job->modeSeq);
    // 5.E2-12a D0.6 (r1 H-5): by W's run order under fold, so a replayed request applies
    const bool newestRun = job->runOrdinal >= m_appliedSet.runOrdinal;
    // 5.E2-8b D5: W ran it, so it counts for the latest test and the backups' freshness
    NoteAppliedReply(*job);
    if (aml_transaction_fold() ? !newestRun : job->id != m_drivePosted)
    {
      if (aml_transaction_fold())
        CLog::Log(LOGINFO,
                  "OUTPUTDRIVE request {} late reply {} not applied: an older run ({} < {})",
                  job->id, OUTPUT::DriveReplyName(job->kind), job->runOrdinal,
                  m_appliedSet.runOrdinal);
      else
        CLog::Log(LOGERROR, "OUTPUTDRIVE request {} late reply {} not applied: request {} since",
                  job->id, OUTPUT::DriveReplyName(job->kind), m_drivePosted);
      continue;
    }
    // 5.B3-7b (O2, r6 M1): a torn-down late reply rebuilds only at C's current epoch; a W Restore
    // since then owns the surface
    if (m_wHotplug && job->tornDown && job->uiEpoch != m_coordinator->UiEpoch())
    {
      m_driveApplied = std::max(m_driveApplied, job->id);
      m_hdrType = job->result.hdrType;
      m_stereo_mode = job->result.stereo;
      m_bFullScreen = job->result.fullScreen;
      m_nativeGUI = job->result.nativeGUI;
      NoteDriveShadowBackups();
      CLog::Log(LOGERROR,
                "OUTPUTDRIVE request {} late reply {}: its epoch {} is not C's current {}, main's "
                "backups only",
                job->id, OUTPUT::DriveReplyName(job->kind), job->uiEpoch,
                m_coordinator->UiEpoch());
      continue;
    }
    CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
    std::unique_lock gfxLock(gfx);
    // 5.B3-7b (O1): no hotplug reply is applied by a pump inside this GC update
    DISPLAYSTATE::CGcSetScope gcSetScope;
    const auto start = std::chrono::steady_clock::now();
    DISPLAYSTATE::GcSetBegins();
    m_guiDiscarded = 0;
    const bool created = ApplyDriveReply(*job);
    if (created)
    {
      // a fell-back set's wire runs the live mode, never the request's row
      const RESOLUTION_INFO& wire = job->fellBack ? job->liveRes : job->res;
      CRenderSystemGLES::ResetRenderSystem(wire.iWidth, wire.iHeight);
      // GC and WINDOW_RESIZE, as at the end of today's set (FinishModeChange is a no-op here)
      int resIndex = job->resIndex;
      if (job->fellBack)
        resIndex = FindResolution(wire.strId, wire.fRefreshRate, wire.dwFlags);
      // 5.B3-7b (O2): a hotplug table since the request renumbered the rows: its mode by value
      else if (m_wHotplug && resIndex >= 0 && job->hotplugTables != m_hotplugTables)
      {
        resIndex = FindResolution(job->res.strId, job->res.fRefreshRate, job->res.dwFlags);
        CLog::Log(resIndex >= 0 ? LOGINFO : LOGERROR,
                  "OUTPUTDRIVE request {} late reply: {} by value on the hotplug table ({} -> {})",
                  job->id, job->res.strId, job->resIndex, resIndex);
      }
      if (resIndex >= 0)
        gfx.ApplyModeChange(static_cast<RESOLUTION>(resIndex));
    }
    if (m_wHotplug)
      NoteDriveShadowBackups();
    DISPLAYSTATE::GcSetEnds(created);
    NoteStartRecoveryReply(*job, created && !job->fellBack);
    ReportDriveSet(*job, created, -1,
                   std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count(),
                   true);
  }
  // uncounted once applied (or skipped), before this pump's GuiInputs publish
  m_lateReplies -= static_cast<int>(late.size());
  return CWinSystemAmlogic::MessagePump();
}

void CWinSystemAmlogicGLESContext::LatchRestoreInputs()
{
  // main, before the first W hotplug job: the field table's fixed sources (plan §4 B3-7b)
  m_wFbName = m_framebuffer_name;
  m_wUiFormat = m_pGLContext->GetConfigAttrib(EGL_NATIVE_VISUAL_ID);
  m_wCoordinator = m_coordinator.get();
  m_wGraphicsPlane = m_graphicsPlane.get();
  NoteDriveShadowBackups();
}

void CWinSystemAmlogicGLESContext::RunRestoreOnW(SHotplugReply& reply,
                                                 const RESOLUTION_INFO& res,
                                                 std::optional<int> dvLed)
{
  // the field table (plan §4 B3-7b): no CSettings, no CDisplaySettings and no GC on W
  ShadowBackups backups;
  {
    std::unique_lock lock(s_shadowMutex);
    backups = s_shadowBackups;
  }
  auto job = std::make_shared<SDriveJob>();
  job->id = OUTPUT::NextDriveId();
  job->res = res;
  aml_gui_fallback_scale(job->res);
  job->fbName = m_wFbName;
  job->fullScreen = backups.fullScreen;
  job->stereo = DISPLAYSTATE::GetGuiInputs().stereoMode;
  job->hdrType = backups.hdrType;
  job->nativeGUI = GuiNativeOnW(backups.nativeGUI, res);
  job->hotplug = true;
  job->route = DarkRouteOf(reply);
  job->delay = OUTPUT::CSettingsMirror::Get().GetInt("videoscreen.delayrefreshchange");
  job->uiFormat = m_wUiFormat;
  job->lane = OUTPUT::Lane::RESTORE;
  job->backups = {backups.hdrType, backups.stereo, backups.fullScreen, backups.nativeGUI,
                  backups.windowCreated};
  job->coordinator = m_wCoordinator;
  job->graphicsPlane = m_wGraphicsPlane;
  job->guiLocked = -1;
  // GC's set gives a frame packing mode its full height
  if (job->stereo == RenderStereoMode::HARDWAREBASED)
    job->res.iHeight = res.iScreenHeight * 2 + res.iBlanking;
  {
    // the wire takes W's DV_LED clamp, not the setting main writes at the reply (H5)
    std::optional<OUTPUT::CSettingsMirror::CScopedValue> led;
    if (dvLed)
      led.emplace(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED, *dvLed);
    try
    {
      RunModeSetJob(*job);
    }
    catch (const std::exception& e)
    {
      CLog::Log(LOGERROR, "OUTPUTDRIVE request {} threw: {}", job->id, e.what());
      job->kind = OUTPUT::DriveReply::FAILED;
    }
    catch (...)
    {
      CLog::Log(LOGERROR, "OUTPUTDRIVE request {} threw", job->id);
      job->kind = OUTPUT::DriveReply::FAILED;
    }
  }
  if (job->kind == OUTPUT::DriveReply::DONE)
    RestoreInStart(*job);
  if (OUTPUT::SettleOnW())
    SettleAfterJob(*job);
  reply.commitSeq = job->commitSeq;
  reply.restoreJob = job;
}

void CWinSystemAmlogicGLESContext::RestoreInStart(const SDriveJob& job)
{
  // 5.E2-11 D3.2, D3.3: a Restore committed connected inside an open start's STARTING (or its
  // carried SETTLE). A read, not a CAS: a START just after it costs only a log line (r4 L-6)
  if (!aml_transaction_loss_in_start())
    return;
  const auto start = DISPLAYSTATE::TxOpenJob();
  if (!start)
    return;
  const auto word = OUTPUT::COutputWorker::UnpackWord(OUTPUT::COutputWorker::Get().LoadWord());
  const bool starting =
      word.state == OUTPUT::COutputWorker::WordState::STARTING && word.t == start->T;
  // E211-8: a loss between SettleDone and STARTING holds STARTING (the span open); its Restore
  // commits with the word at NONE, and the still is re-shown as after a Restore in STARTING
  const bool heldStarting = word.state == OUTPUT::COutputWorker::WordState::NONE &&
                            word.t == start->T && start->SettleReplied() && !start->started;
  // a carried Restore only when it committed the start's row (else the start ends at its settle)
  if (!starting && !heldStarting &&
      (m_wOwedStart != start || !SameRow(DISPLAYSTATE::FactsOf(job.res), m_wOwedStartRow)))
    return;
  // P re-shows the pre-roll once per value (the next picture as the still)
  const uint64_t count = (start->restoreCommit.load() >> 32) + 1;
  start->restoreCommit.store(count << 32 | word.e);
  CLog::Log(LOGINFO, "{} T={} restore request {} committed in the start e={} ({})", start->Tag(),
            start->T, job.id, word.e,
            starting ? "STARTING" : heldStarting ? "STARTING held" : "carried SETTLE");
  if (!starting)
    return;
  // START waits for this Restore's reset (RESTORED{T, e})
  std::unique_lock<CCriticalSection> lock(m_resourceSection);
  m_restoreSettleJob = start;
}

void CWinSystemAmlogicGLESContext::DeliverRestoreSettled()
{
  // m_resourceSection held, after a reset's walk closed the span
  const auto start = std::exchange(m_restoreSettleJob, nullptr);
  if (!start)
    return;
  const auto word = OUTPUT::COutputWorker::UnpackWord(OUTPUT::COutputWorker::Get().LoadWord());
  if (word.state == OUTPUT::COutputWorker::WordState::STARTING && word.t == start->T &&
      !word.spanOpen)
    start->RestoreSettled(word.e);
}

const char* CWinSystemAmlogicGLESContext::RestoreFormName(RestoreForm form)
{
  switch (form)
  {
    case RestoreForm::ADOPT:
      return "adopt";
    case RestoreForm::BEHIND:
      return "behind";
    case RestoreForm::AHEAD:
      return "ahead";
    case RestoreForm::AHEAD_OF_FAILED:
      return "ahead of a failed set";
    case RestoreForm::NOT_TORN_DOWN:
      return "not torn down";
  }
  return "?";
}

CWinSystemAmlogicGLESContext::RestoreForm CWinSystemAmlogicGLESContext::HotplugRestoreForm(
    const SDriveJob& job) const
{
  if (!job.tornDown)
    return RestoreForm::NOT_TORN_DOWN;
  // C's epoch moves only at W's planes-off, so it names the last set that tore the surface down
  const uint64_t current = m_coordinator->UiEpoch();
  if (job.uiEpoch == current)
    return RestoreForm::ADOPT;
  if (job.uiEpoch < m_surfaceEpoch)
    return RestoreForm::BEHIND;
  return current == m_lastFailedEpoch ? RestoreForm::AHEAD_OF_FAILED : RestoreForm::AHEAD;
}

void CWinSystemAmlogicGLESContext::ApplyHotplugReplies()
{
  // 5.E2-8b D5b (r9 L4): the Start adopt's recovery set's reply, answered at a clear pump
  if (m_startRecovery.answerDue && !m_applyingReply && DISPLAYSTATE::GcSetDepth() == 0)
  {
    const auto recovery = std::exchange(m_startRecovery, {});
    if (recovery.recovered)
      recovery.job->AdoptAnswer(DISPLAYSTATE::StartAnswer::RECOVERED);
    else
    {
      // code review A-M1: answered, so RM's commit-in-flight does not outlive the start
      CLog::Log(LOGERROR, "{} T={} recovery set request {} failed: answer failed",
                recovery.job->Tag(), recovery.job->T, recovery.id);
      recovery.job->AdoptAnswer(recovery.job->midplay ? DISPLAYSTATE::StartAnswer::FAILED_SET
                                                      : DISPLAYSTATE::StartAnswer::FAILED);
    }
  }
  while (true)
  {
    SHotplugReply reply;
    std::shared_ptr<SDriveJob> start;
    {
      std::unique_lock lock(m_replyMutex);
      if (m_replies.empty() && m_startReplies.empty())
        return;
      // O1: never inside an apply or a GC set; the reply waits, untouched, for a clear pump
      if (m_applyingReply || DISPLAYSTATE::GcSetDepth() > 0)
      {
        const uint64_t id = m_replies.empty() ? 0 : m_replies.front().replyId;
        const uint64_t startId = m_startReplies.empty() ? 0 : m_startReplies.front()->id;
        lock.unlock();
        const char* where = m_applyingReply ? "inside an apply" : "inside a GC set";
        if (id && id != m_deferLogged)
        {
          m_deferLogged = id;
          CLog::Log(LOGINFO, "HOTPLUG reply {} apply deferred ({})", id, where);
        }
        if (startId && startId != m_startDeferLogged)
        {
          m_startDeferLogged = startId;
          CLog::Log(LOGINFO, "TXSTART reply request {} apply deferred ({})", startId, where);
        }
        return;
      }
      // D5: of the two fronts, the one W ran first; neither waits for a reply not yet queued
      if (!m_startReplies.empty() &&
          (m_replies.empty() || m_startReplies.front()->runOrdinal < m_replies.front().runOrdinal))
      {
        start = std::move(m_startReplies.front());
        m_startReplies.pop_front();
      }
      else
      {
        reply = std::move(m_replies.front());
        m_replies.pop_front();
      }
      // before the gate opens: P5-9's timer on W sees a reply in hand
      m_applyingReply = true;
    }
    if (start)
    {
      ApplyStartReply(start);
      continue;
    }
    // the take (HEAD's m_hotplugPending clear): the presentation gate opens here
    if (reply.upTo > m_poppedReceipt)
      m_poppedReceipt = reply.upTo;
    ApplyHotplugReply(reply);
    // D6 (log only): the apply the next "RENDERGATE span" line measures from
    m_renderGate.applyAt = SRenderGateProbe::Clock::now();
    m_renderGate.applyReply = reply.replyId;
  }
}

bool CWinSystemAmlogicGLESContext::RemapGcRow(const SHotplugReply& reply,
                                              const RESOLUTION_INFO& before)
{
  CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  const RESOLUTION current = gfx.GetVideoResolution();
  const RESOLUTION_INFO& now = CDisplaySettings::GetInstance().GetResolutionInfo(current);
  if (StringUtils::EqualsNoCase(now.strId, before.strId) &&
      std::abs(now.fRefreshRate - before.fRefreshRate) < 0.01f && now.dwFlags == before.dwFlags)
    return true;
  const int index = FindResolution(before.strId, before.fRefreshRate, before.dwFlags);
  if (index < 0)
  {
    CLog::Log(LOGERROR, "hotplug reply {}: current mode not in the new table ({} @ {:.3f})",
              reply.replyId, before.strId, before.fRefreshRate);
    SetPresentationReady(false);
    return false;
  }
  CLog::Log(LOGINFO, "HOTPLUG reply {}: GC's row {} re-mapped to {} ({} @ {:.3f})", reply.replyId,
            static_cast<int>(current), index, before.strId, before.fRefreshRate);
  gfx.ApplyModeChange(static_cast<RESOLUTION>(index));
  return true;
}

void CWinSystemAmlogicGLESContext::ApplyHotplugReply(SHotplugReply& reply)
{
  using Kind = SHotplugReply::Kind;
  const std::shared_ptr<SDriveJob> job = reply.restoreJob;
  // 5.V3-3: RunRestoreOnW finished the job before the reply was queued under m_replyMutex
  if (job)
    GUISNAPSHOT::NoteModeSeq(job->modeSeq);
  // 5.E2-8b D5: before any backups write below (a reply with no Restore: no set, no ordinal)
  if (job)
    NoteAppliedReply(*job);
  else
    m_appliedCommitSeq = std::max(m_appliedCommitSeq, reply.commitSeq);
  const RestoreForm form = job ? HotplugRestoreForm(*job) : RestoreForm::NOT_TORN_DOWN;
  // HEAD's not-ready per kind (r2 N1): every event's, then the set that re-readies
  const bool notReady = reply.kind == Kind::LOSS || reply.kind == Kind::LOSS_CAPSFAIL ||
                        reply.kind == Kind::THROW || reply.kind == Kind::RESTORE_DEFERRED ||
                        (job && (form == RestoreForm::ADOPT || form == RestoreForm::NOT_TORN_DOWN));
  const bool acts = notReady || job || reply.hasTable || reply.hasCaps;
  const char* step = "pop";
  bool adopted = false;
  struct SApplying
  {
    explicit SApplying(std::atomic_bool& flag) : m_flag(flag) { m_flag = true; }
    ~SApplying() { m_flag = false; }
    std::atomic_bool& m_flag;
  } applying(m_applyingReply);
  CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  try
  {
    if (acts)
    {
      const bool throwHere = OUTPUT::TestHotplugApplyThrow();
      const std::string throwAt = throwHere ? OUTPUT::TestHotplugApplyThrowAt() : "";
      step = "not-ready";
      if (notReady)
        SetPresentationReady(false);
      // GC's row by value, before the table renumbers it
      const RESOLUTION_INFO before = gfx.GetResInfo();
      // HotplugEvent's order: the caps (with the DV_LED value W's Restore used), then the table
      step = "caps";
      if (reply.hasCaps)
        ApplyHotplugCaps(reply);
      step = "table";
      if (reply.hasTable)
      {
        ApplyHotplugTable(reply, throwAt == "table");
        ++m_hotplugTables;
      }
      aml_timing_inputs_bump();
      if (throwAt == "after table")
        throw std::runtime_error("test throw after the table step");

      if (job)
      {
        step = RestoreFormName(form);
        // 5.B3-8's gate (H8): the refresh GC reads after its row is mapped, against the
        // committed one
        const auto logFps = [&gfx, &reply, form](int index)
        {
          if (!OUTPUT::RestoreRow2On())
            return;
          const auto state = DISPLAYSTATE::Get();
          if (!state)
            return;
          const float fps = gfx.GetFPS();
          CLog::Log(LOGINFO,
                    "HOTPLUG reply {} {} row {}: GetFPS {:.3f} DisplayState refresh {:.3f} fps "
                    "{:.3f}{} ({})",
                    reply.replyId, form == RestoreForm::ADOPT ? "adopted" : RestoreFormName(form),
                    index, fps, state->refresh, state->fps, state->fracHeld ? " frac-held" : "",
                    std::abs(fps - state->fps) < 0.01f ? "equal" : "DIFF");
        };
        // D5: GC left on the old numbering (its mode not in the table) keeps W's video mode
        // recorded, as GuiInputs would then carry another row's facts
        bool gcMapped = true;
        switch (form)
        {
          case RestoreForm::ADOPT:
          {
            // M9: HotplugEvent's two GC calls, the set taking W's reply (today's scan, r2 N4);
            // a fell-back Restore lands GC on the live mode
            const RESOLUTION_INFO& row = job->fellBack ? job->liveRes : job->res;
            const int index = FindResolution(row.strId, row.fRefreshRate, row.dwFlags);
            if (index < 0)
            {
              CLog::Log(LOGERROR, "hotplug reply {}: committed mode not in main's table ({} @ {:.3f})",
                        reply.replyId, row.strId, row.fRefreshRate);
              gcMapped = false;
              break;
            }
            m_adoptJob = job;
            // E2-8b NOTE: D9 excludes the set that takes m_adoptJob: the Restore's adopt is no
            // GUI set either (a Restore inside a start ends it through its SETTLE, D9)
            DISPLAYSTATE::SetInStartAdopt(true);
            gfx.SetVideoResolution(static_cast<RESOLUTION>(index), true);
            DISPLAYSTATE::SetInStartAdopt(false);
            adopted = !m_adoptJob;
            m_adoptJob.reset();
            if (!adopted)
              CLog::Log(LOGERROR, "hotplug reply {}: GC's set did not take the Restore",
                        reply.replyId);
            if (throwAt == "adopt")
              throw std::runtime_error("test throw after the adopt");
            gfx.ApplyModeChange(static_cast<RESOLUTION>(index));
            logFps(index);
            break;
          }
          case RestoreForm::BEHIND:
            gcMapped = RemapGcRow(reply, before);
            if (gcMapped)
              logFps(static_cast<int>(gfx.GetVideoResolution()));
            break;
          case RestoreForm::NOT_TORN_DOWN:
            gcMapped = RemapGcRow(reply, before);
            if (gcMapped)
              logFps(static_cast<int>(gfx.GetVideoResolution()));
            // the set failed: its LEDGER outcome, as main's own failed set reports it
            ReportDriveSet(*job, false, -1, -1, false);
            break;
          case RestoreForm::AHEAD:
            break;
          case RestoreForm::AHEAD_OF_FAILED:
          {
            // HEAD's end state: GC on the Restore's mode, presentation as the failed set left it
            const int index = FindResolution(job->res.strId, job->res.fRefreshRate, job->res.dwFlags);
            if (index >= 0)
              gfx.ApplyModeChange(static_cast<RESOLUTION>(index));
            else
            {
              CLog::Log(LOGERROR, "hotplug reply {}: committed mode not in main's table ({} @ {:.3f})",
                        reply.replyId, job->res.strId, job->res.fRefreshRate);
              gcMapped = false;
            }
            break;
          }
        }
        // P5-64: AHEAD leaves GC unmapped too
        m_gcRowStale = !gcMapped || form == RestoreForm::AHEAD;
        if (reply.videoMode && gcMapped)
          m_videoModeApplied = reply.replyId;
        else if (reply.videoMode)
          CLog::Log(LOGINFO, "HOTPLUG reply {}: the video's mode stays recorded (GC not mapped)",
                    reply.replyId);
        if (form != RestoreForm::ADOPT && form != RestoreForm::NOT_TORN_DOWN)
          CLog::Log(LOGINFO,
                    "OUTPUTDRIVE set request={} ledger={} origin=hotplug reply={} handler=not "
                    "adopted ({}) uiepoch={}: its lost owed into the next reset",
                    job->id, job->ledgerSet, OUTPUT::DriveReplyName(job->kind),
                    RestoreFormName(form), job->uiEpoch);
      }
      else if (reply.hasTable)
        m_gcRowStale = !RemapGcRow(reply, before);
      NoteDriveShadowBackups();
    }
    if (reply.upTo > m_appliedReceipt)
      m_appliedReceipt = reply.upTo;
    CLog::Log(LOGINFO, "HOTPLUG reply {} applied: kind={} upTo={} form={} receipts {}/{}/{}",
              reply.replyId, SHotplugReply::KindName(reply.kind), reply.upTo,
              job ? RestoreFormName(form) : "-", m_poppedReceipt.load(), m_appliedReceipt.load(),
              m_receiptSeq.load());
  }
  catch (...)
  {
    std::string what = "unknown exception";
    try
    {
      throw;
    }
    catch (const std::exception& e)
    {
      what = e.what();
    }
    catch (...)
    {
    }
    // r4 M2: dropped, never re-queued (a re-queued adopt would post a second mode set)
    DISPLAYSTATE::SetInStartAdopt(false);
    m_adoptJob.reset();
    if (reply.upTo > m_appliedReceipt)
      m_appliedReceipt = reply.upTo;
    CLog::Log(LOGERROR, "hotplug reply {} dropped after a throw at {}: {}; presentation {}",
              reply.replyId, step, what, IsPresentationReady() ? "ready" : "not-ready");
    const auto state = DISPLAYSTATE::Get();
    const int index =
        state ? FindResolution(state->strId, state->refresh, state->dwFlags) : -1;
    // D5: W's video mode stays recorded only for the retry, whose Restore re-targets it; the
    // recovery set and the re-map put GC on the committed mode here
    const bool retries = job && form == RestoreForm::ADOPT && !adopted && index < 0;
    if (reply.videoMode && !retries)
      m_videoModeApplied = reply.replyId;
    else if (reply.videoMode)
      CLog::Log(LOGINFO, "HOTPLUG reply {}: the video's mode stays recorded for the retry",
                reply.replyId);
    if (job && form == RestoreForm::ADOPT && !adopted)
    {
      // r5 M1: the wire is unknown to main now: one ordinary set by value, run in full
      m_bWindowCreated = false;
      if (index >= 0)
      {
        CLog::Log(LOGERROR, "hotplug reply {}: recovery set {} posted", reply.replyId, index);
        CServiceBroker::GetAppMessenger()->PostMsg(TMSG_SETVIDEORESOLUTION, index, 1, nullptr,
                                                   "recovery");
      }
      else
      {
        CLog::Log(LOGERROR, "hotplug reply {}: committed mode not in main's table, recovery by "
                            "the retry",
                  reply.replyId);
        // DisplayState's committed mode: the dropped Restore's, so the retry re-commits it
        PostHotplugRetry(state ? DISPLAYSTATE::ModeFacts{state->strId, state->screenWidth,
                                                         state->screenHeight, state->refresh,
                                                         state->dwFlags}
                               : DISPLAYSTATE::ModeFacts{job->res.strId, job->res.iScreenWidth,
                                                         job->res.iScreenHeight,
                                                         job->res.fRefreshRate,
                                                         job->res.dwFlags});
      }
    }
    else if (adopted && index >= 0)
    {
      // r6 L2: the surface is rebuilt; GC to the committed mode by value, no set
      CLog::Log(LOGERROR, "hotplug reply {}: adopted, GC re-mapped to {}", reply.replyId, index);
      try
      {
        gfx.ApplyModeChange(static_cast<RESOLUTION>(index));
      }
      catch (const std::exception& again)
      {
        CLog::Log(LOGERROR, "hotplug reply {}: the re-map threw too: {}", reply.replyId,
                  again.what());
      }
    }
    NoteDriveShadowBackups();
  }
}

bool CWinSystemAmlogicGLESContext::PostStartJob(
    const std::shared_ptr<DISPLAYSTATE::SStartJob>& start)
{
  // W's Restore inputs are latched at main's first pump after W's start (StartHotplugOnW); only
  // then does main apply Start replies (ApplyHotplugReplies)
  if (!m_wHotplug)
  {
    CLog::Log(LOGINFO, "{} job T={} not posted: the hotplug on W is not live", start->Tag(),
              start->T);
    return false;
  }
  if (start->state != DISPLAYSTATE::StartJobState::QUEUED)
  {
    CLog::Log(LOGERROR, "{} job T={} not posted: state {}", start->Tag(), start->T,
              DISPLAYSTATE::StartJobStateName(start->state));
    return false;
  }
  if (!OUTPUT::COutputWorker::Get().PostIfRunning(OUTPUT::Lane::START, "start job",
                                                  [this, start] { RunStartJob(start); }))
  {
    CLog::Log(LOGINFO, "{} job T={} not posted: W not running", start->Tag(), start->T);
    return false;
  }
  CLog::Log(LOGINFO, "{} job T={} posted (P) set={} {} @ {:.3f} hdr={} frac={}", start->Tag(),
            start->T, start->gen, start->res.strId, start->res.fRefreshRate,
            static_cast<int>(start->hdrType), start->fracRequest ? 1 : 0);
  return true;
}

bool CWinSystemAmlogicGLESContext::PostMidPlayJob(
    const std::shared_ptr<DISPLAYSTATE::SStartJob>& start)
{
  // PostRequest runs a request inline when W does not run: never on P
  if (!m_wHotplug || start->state != DISPLAYSTATE::StartJobState::QUEUED ||
      !OUTPUT::COutputWorker::Get().Active())
  {
    CLog::Log(LOGINFO, "MIDPLAY job seq={} not posted: {}", start->seq,
              !m_wHotplug ? "the hotplug on W is not live" : "W not running");
    return false;
  }
  // the verdict reaches P's inbox (no capture of the player: it may run after the player's end)
  const unsigned int jobSeq = start->seq;
  const uint64_t reqId = OUTPUT::COutputWorker::Get().PostRequest(
      OUTPUT::Lane::MIDPLAY, "midplay job", [this, start] { RunStartJob(start); },
      [jobSeq, start](OUTPUT::COutputWorker::DeferVerdict verdict, uint64_t reqId, uint32_t)
      {
        // never run, and no player left to decide again: the wire is unchanged
        if (verdict == OUTPUT::COutputWorker::DeferVerdict::DROPPED && !start->HasSink())
          DISPLAYSTATE::SetMidPlayPickOutcome(start->pickId,
                                              DISPLAYSTATE::PickOutcome::NOT_TAKEN);
        using Mid = DISPLAYSTATE::STxInboxEntry::Mid;
        DISPLAYSTATE::STxInboxEntry e;
        e.kind = DISPLAYSTATE::STxInboxEntry::Kind::MIDPLAY;
        e.reqId = reqId;
        e.jobSeq = jobSeq;
        e.mid = verdict == OUTPUT::COutputWorker::DeferVerdict::DEFERRED ? Mid::DEFERRED
                : verdict == OUTPUT::COutputWorker::DeferVerdict::HELD   ? Mid::HELD
                                                                          : Mid::DROPPED;
        DISPLAYSTATE::PostTxInbox(std::move(e));
      });
  CLog::Log(LOGINFO, "MIDPLAY job seq={} request={} @ {:.3f} hdr={} frac={} reqId={} posted",
            start->seq, start->res.strId, start->res.fRefreshRate,
            static_cast<int>(start->hdrType), start->fracRequest ? 1 : 0, reqId);
  return true;
}

void CWinSystemAmlogicGLESContext::RunStartJob(
    const std::shared_ptr<DISPLAYSTATE::SStartJob>& start)
{
  using State = DISPLAYSTATE::StartJobState;
  using Settle = DISPLAYSTATE::StartSettleKind;
  // 5.E2-11 D2.4: a queued job waits for the display span on its lane (W free); its state is
  // untouched, so P's and GC's drops still work. transaction_queuehold holds it the same way.
  // 5.G-3: a mid-play job is not re-posted (a re-post would re-tag it): OW's verdict holds it
  if (start->state.load() == State::QUEUED && !start->midplay)
  {
    const auto now = std::chrono::steady_clock::now();
    const int holdMs = aml_transaction_hooks().queueHoldMs;
    if (holdMs > 0 && m_wQueueHoldT != start->T)
    {
      m_wQueueHoldT = start->T;
      m_wQueueHoldUntil = now + std::chrono::milliseconds(holdMs);
      CLog::Log(LOGWARNING, "TXTEST queuehold {} T={}", holdMs, start->T);
    }
    const bool hookHold = holdMs > 0 && now < m_wQueueHoldUntil;
    const bool spanHold = aml_transaction_loss_in_start() && IsLostSpanOpen();
    if (spanHold && m_wSpanHeldT != start->T)
    {
      m_wSpanHeldT = start->T;
      CLog::Log(LOGINFO, "{} job T={} held: the display span is open", start->Tag(), start->T);
    }
    // a failed re-post (W stopping) runs on: the unrun job's STOPPING below
    if ((hookHold || spanHold) &&
        OUTPUT::COutputWorker::Get().PostAfter(OUTPUT::Lane::START, "start job", 50ms,
                                               [this, start] { RunStartJob(start); }))
      return;
  }
  StartTestStopAt(*start, "posted", [&start] { return start->state.load() != State::QUEUED; });
  // 5.E2-11 gate 2: a held job re-posts behind later sets, so one whose player exited (a stop
  // after a fullscreen exit leaves it QUEUED, r9 M1) would set the film's mode after the stop's
  // desktop set. The sink is cleared in P's OnExit, before main's stop set is posted
  if (aml_transaction_loss_in_start() && start->state.load() == State::QUEUED &&
      !start->HasSink() && start->Cas({State::QUEUED}, State::DROPPED))
  {
    CLog::Log(LOGINFO, "{} job T={} dropped: the player has exited", start->Tag(), start->T);
    start->SettleDone(Settle::DROPPED);
    return;
  }
  // 5.E2-11 D2.5: decided on caps older than the last publish: its mode on the new table by value
  // and the same sink, else main decides on the new caps (one decision, one re-lock)
  if (aml_transaction_loss_in_start() && start->state.load() == State::QUEUED &&
      StartJobCapsChanged(*start) && start->Cas({State::QUEUED}, State::DROPPED))
  {
    CLog::Log(LOGINFO, "{} job T={} dropped: the sink's caps changed since DECIDE", start->Tag(),
              start->T);
    start->SettleDone(Settle::DROPPED);
    return;
  }
  // D5 step 1
  if (!start->Cas({State::QUEUED}, State::PARKING))
  {
    start->SettleDone(Settle::DROPPED);
    return;
  }
  auto job = std::make_shared<SDriveJob>();
  job->start = start;
  job->lane = start->midplay ? OUTPUT::Lane::MIDPLAY : OUTPUT::Lane::START;
  const auto queueReply = [this, &job]
  {
    std::unique_lock lock(m_replyMutex);
    m_startReplies.push_back(job);
  };
  // W stopping drains its queue: the job is discarded unrun, and main answers failed (D5b)
  if (!OUTPUT::COutputWorker::Get().Active())
  {
    if (!start->Cas({State::PARKING}, State::COMMITTED))
    {
      start->SettleDone(Settle::DROPPED);
      return;
    }
    CLog::Log(LOGINFO, "{} job T={} discarded unrun: W is stopping", start->Tag(), start->T);
    job->runOrdinal = OUTPUT::COutputWorker::Get().JobsStarted();
    job->commitSeq = OUTPUT::CommitSeq();
    job->kind = OUTPUT::DriveReply::FAILED;
    start->ran = false;
    start->adoptPending = true;
    start->SettleDone(Settle::STOPPING);
    queueReply();
    return;
  }

  if (const int delayMs = start->midplay ? 0 : aml_transaction_hooks().startDelayMs)
  {
    CLog::Log(LOGWARNING, "TXTEST startdelay {} T={}", delayMs, start->T);
    StartTestWait(delayMs, [&start] { return start->state.load() != State::PARKING; });
  }

  // RunRestoreOnW's build: no CSettings, no CDisplaySettings and no GC on W
  ShadowBackups backups;
  {
    std::unique_lock lock(s_shadowMutex);
    backups = s_shadowBackups;
  }
  job->id = OUTPUT::NextDriveId();
  job->res = start->res;
  aml_gui_fallback_scale(job->res);
  job->resIndex = start->resIndex;
  job->fbName = m_wFbName;
  job->fullScreen = start->fullScreen;
  job->stereo = start->stereo;
  job->hdrType = start->hdrType;
  job->nativeGUI = GuiNativeOnW(backups.nativeGUI, start->res);
  job->fracRequest = start->fracRequest;
  job->filmStart = start->filmStart;
  job->midLock = start->midplay;
  job->delay = OUTPUT::CSettingsMirror::Get().GetInt("videoscreen.delayrefreshchange");
  job->uiFormat = m_wUiFormat;
  job->backups = {backups.hdrType, backups.stereo, backups.fullScreen, backups.nativeGUI,
                  backups.windowCreated};
  job->coordinator = m_wCoordinator;
  job->graphicsPlane = m_wGraphicsPlane;
  job->guiLocked = -1;
  start->ran = true;
  start->adoptPending = true;
  // 5.E2-11 (review B M-5): the wire takes W's DV_LED clamp, as the Restore's (H5)
  // 5.G-3: a mid-play job reads DV_LED as main's mid-play set does
  std::optional<OUTPUT::CSettingsMirror::CScopedValue> led;
  if (aml_transaction_loss_in_start() && !start->midplay)
    if (const std::optional<int> dvLed = StartJobDvLed())
      led.emplace(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED, *dvLed);
  try
  {
    RunModeSetJob(*job);
  }
  catch (const std::exception& e)
  {
    CLog::Log(LOGERROR, "OUTPUTDRIVE request {} (start job T={}) threw: {}", job->id, start->T,
              e.what());
    job->kind = OUTPUT::DriveReply::FAILED;
  }
  catch (...)
  {
    CLog::Log(LOGERROR, "OUTPUTDRIVE request {} (start job T={}) threw", job->id, start->T);
    job->kind = OUTPUT::DriveReply::FAILED;
  }
  led.reset();
  // a set that ended before its own CAS (a failed read, a throw) is past the drop CAS from here
  if (job->kind == OUTPUT::DriveReply::DROPPED ||
      !start->Cas({State::PARKING, State::COMMITTED}, State::COMMITTED))
  {
    // the wire runs the pick's mode when the set committed
    if (job->kind == OUTPUT::DriveReply::DONE)
      DISPLAYSTATE::SetMidPlayPickOutcome(start->pickId, DISPLAYSTATE::PickOutcome::TAKEN);
    start->adoptPending = false;
    start->SettleDone(Settle::DROPPED);
    return;
  }
  if (job->kind == OUTPUT::DriveReply::DONE || job->kind == OUTPUT::DriveReply::DONE_NO_CHANGE ||
      job->kind == OUTPUT::DriveReply::NOT_COMMITTED)
    StartTestStopAt(*start, "committed", [] { return false; });
  if (OUTPUT::SettleOnW())
    SettleAfterJob(*job);
  else
    start->SettleDone(job->kind == OUTPUT::DriveReply::DONE_NO_CHANGE ? Settle::NO_CHANGE
                      : job->kind == OUTPUT::DriveReply::FAILED       ? Settle::FAILED
                                                                      : Settle::NOT_ARMED);
  queueReply();
}

void CWinSystemAmlogicGLESContext::StartCommitted(SDriveJob& job, bool committed)
{
  // D5 step 4 (r1 M1): W's backups from the job, as new as its commit
  {
    std::unique_lock lock(s_shadowMutex);
    s_shadowBackups = {job.result.hdrType, job.result.stereo, job.result.fullScreen,
                       job.result.nativeGUI, job.result.windowCreated};
    ++s_shadowBackupsVersion;
    s_shadowBackupsSeq = job.commitSeq;
  }
  // r13 L4: a failed commit records no film row
  if (!committed)
    return;
  m_wStartCommit.commitSeq = job.commitSeq;
  m_wStartCommit.row = DISPLAYSTATE::FactsOf(job.res);
  m_wStartCommit.job = job.start;
  job.start->OutputDone(true, job.commitSeq);
}

std::optional<DISPLAYSTATE::ModeFacts> CWinSystemAmlogicGLESContext::PendingStartRow()
{
  // r4 M4, r5 M2: nothing committed since, main's adopt still owed, the start's video playing
  if (!m_wStartCommit.commitSeq || m_wStartCommit.commitSeq != OUTPUT::CommitSeq())
    return std::nullopt;
  const auto start = m_wStartCommit.job.lock();
  if (!start || !start->adoptPending || DISPLAYSTATE::TxOpenJob() != start)
    return std::nullopt;
  return m_wStartCommit.row;
}

void CWinSystemAmlogicGLESContext::NoteStartRecoveryReply(const SDriveJob& job, bool created)
{
  if (!m_startRecovery.id || job.id != m_startRecovery.id)
    return;
  m_startRecovery.answerDue = true;
  m_startRecovery.recovered = created;
}

void CWinSystemAmlogicGLESContext::ApplyStartReply(const std::shared_ptr<SDriveJob>& job)
{
  using Answer = DISPLAYSTATE::StartAnswer;
  using Form = DISPLAYSTATE::StartAdoptForm;
  DISPLAYSTATE::SStartJob& start = *job->start;
  if (const int stallMs = start.midplay ? 0 : aml_transaction_hooks().adoptStallMs)
  {
    CLog::Log(LOGWARNING, "TXTEST adoptstall {} T={}", stallMs, start.T);
    std::this_thread::sleep_for(std::chrono::milliseconds(stallMs));
  }
  // P13: GC moves at this adopt and GuiInputs carry it only from the next pump, so W's hotplug
  // jobs wait for that pump (raised before AdoptAnswer ends PendingStartRow)
  m_guiInputsStale = true;
  struct SApplying
  {
    explicit SApplying(std::atomic_bool& flag) : m_flag(flag) { m_flag = true; }
    ~SApplying() { m_flag = false; }
    std::atomic_bool& m_flag;
  } applying(m_applyingReply);
  // every form answers RM (after GC's set returned, outside the gfx lock), then tells P
  const auto answer = [&start](Answer a, Form f)
  {
    start.AdoptAnswer(a);
    start.TxAdopted(f);
  };
  const char* const kindName = OUTPUT::DriveReplyName(job->kind);
  // r14 L3: no ApplyDriveReply, whose default result would overwrite main's backups
  if (!start.ran)
  {
    CLog::Log(LOGINFO, "{} T={} reply: the job was discarded unrun", start.Tag(), start.T);
    answer(Answer::FAILED, Form::FAILED);
    return;
  }
  GUISNAPSHOT::NoteModeSeq(job->modeSeq);
  const bool failed =
      job->kind == OUTPUT::DriveReply::FAILED || job->kind == OUTPUT::DriveReply::FAILED_PARK;

  // 5.G-3 (§4.3 c): a mid-play no-change moves nothing on main (no GC set, no WINDOW_RESIZE)
  if (start.midplay && job->kind == OUTPUT::DriveReply::DONE_NO_CHANGE)
  {
    NoteAppliedReply(*job);
    OUTPUT::NoteDriveReply(job->kind, job->failedUnbound);
    answer(Answer::NO_CHANGE, Form::NO_CHANGE);
    return;
  }

  // the latest test (r14 L5): no applied reply W ran after this job
  if (job->runOrdinal < m_appliedSet.runOrdinal)
  {
    // D5b (r9 L1): behind-gui when the newest set is one of main's own GUI sets made with the
    // fullscreen video window active
    const bool gui = m_appliedSet.own && !m_appliedSet.originRm && !m_appliedSet.hotplug &&
                     m_appliedSet.postActivation;
    NoteAppliedReply(*job);
    CLog::Log(LOGINFO,
              "OUTPUTDRIVE set request={} ledger={} origin=start reply={} handler=not adopted "
              "({}: run {} < {}) uiepoch={}",
              job->id, job->ledgerSet, kindName, gui ? "behind-gui" : "behind", job->runOrdinal,
              m_appliedSet.runOrdinal, job->uiEpoch);
    // code review B-M1: no set tore the surface down since this job (C's epoch is still its
    // own) and none rebuilt it (the sets applied ahead of it were no-change): its surface rule
    // runs (rebuild, or a failed commit's bookkeeping), GC unmoved
    if (job->tornDown && job->uiEpoch == m_coordinator->UiEpoch() &&
        m_surfaceEpoch < job->uiEpoch)
    {
      CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
      bool created = false;
      {
        std::unique_lock gfxLock(gfx);
        DISPLAYSTATE::CGcSetScope gcSetScope;
        m_guiDiscarded = 0;
        created = ApplyDriveReply(*job);
        OUTPUT::NoteDriveReply(job->kind, job->failedUnbound);
        if (created)
        {
          const RESOLUTION_INFO& size = job->fellBack ? job->liveRes : job->res;
          CRenderSystemGLES::ResetRenderSystem(size.iWidth, size.iHeight);
        }
      }
      CLog::Log(created ? LOGINFO : LOGERROR,
                "TXSTART T={} reply not adopted: its torn-down surface {} at epoch {} (GC "
                "unmoved)",
                start.T, created ? "rebuilt" : "not rebuilt", job->uiEpoch);
      // the not-adopted line above is the set's OUTPUTDRIVE line; a handler that failed after a
      // commit still needs its ledger and settle bookkeeping (a second line, that case only)
      if (!created)
        ReportDriveSet(*job, created, -1, -1, false);
      NoteDriveShadowBackups();
    }
    // E2-8b NOTE: a failed job's answer stays FAILED_SET (its own set failed, nothing of it on
    // the wire) when a later set was applied first; its reply is not applied (as a late reply
    // of an older request is not)
    if (failed)
      answer(Answer::FAILED_SET, Form::FAILED);
    else if (gui)
      answer(Answer::BEHIND_GUI, Form::BEHIND_GUI);
    else
      answer(Answer::BEHIND, Form::BEHIND);
    return;
  }

  CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  // r12 M1, r13 M1: not GC's (a torn-down failed commit would read as an adopt): main's own
  // failure bookkeeping, as the late-reply path applies a reply
  if (failed)
  {
    bool created = false;
    {
      std::unique_lock gfxLock(gfx);
      DISPLAYSTATE::CGcSetScope gcSetScope;
      m_guiDiscarded = 0;
      if (!SupersededOnW(*job))
        created = ApplyDriveReply(*job);
      OUTPUT::NoteDriveReply(job->kind, job->failedUnbound);
    }
    // legacy sets the film's HDR type before its set, whatever the set's result (E28B-9)
    gfx.SetHDRType(job->hdrType);
    ReportDriveSet(*job, created, -1, -1, false);
    NoteDriveShadowBackups();
    answer(Answer::FAILED_SET, Form::FAILED);
    return;
  }

  // E2-8b NOTE: O2's epoch rule, as HotplugRestoreForm's: a W set tore the surface down since
  // this job (a Restore whose reply is not yet applied): main's backups only, and behind
  if (m_wHotplug && job->tornDown && job->uiEpoch != m_coordinator->UiEpoch())
  {
    SupersededOnW(*job);
    CLog::Log(LOGINFO,
              "OUTPUTDRIVE set request={} ledger={} origin=start reply={} handler=not adopted "
              "(behind: a W set since) uiepoch={}",
              job->id, job->ledgerSet, kindName, job->uiEpoch);
    answer(Answer::BEHIND, Form::BEHIND);
    return;
  }

  // 5.G-5 (code review r1 B2): a mid-play job keeps its own row (a pick's index, not an earlier
  // row of the same mode such as RES_DESKTOP)
  const int index =
      start.midplay ? FindResolutionPreferring(start.resIndex, job->res.strId,
                                               job->res.fRefreshRate, job->res.dwFlags)
                    : FindResolution(job->res.strId, job->res.fRefreshRate, job->res.dwFlags);
  if (index < 0)
  {
    // E2-8b NOTE: as the hotplug ADOPT's not-in-table exit: GC unmoved; the wire is unknown to
    // main, so the hand-back's set runs in full
    CLog::Log(LOGERROR, "{} T={} reply: committed mode not in main's table ({} @ {:.3f})",
              start.Tag(), start.T, job->res.strId, job->res.fRefreshRate);
    NoteAppliedReply(*job);
    if (job->tornDown)
    {
      m_bWindowCreated = false;
      SetPresentationReady(false);
    }
    NoteDriveShadowBackups();
    answer(Answer::FAILED, Form::FAILED);
    return;
  }

  // 5.G-5 (code review r1 B2): a setting job re-commits GC's own row: adopted as GC's set's adopt
  // form would (SetFullScreenOnW), with no GC set: no WINDOW_RESIZE, so the settings window over
  // the film never re-writes the screenmode (and opens no keep dialog); today's job sends none
  if (start.midplay && start.setting && index == static_cast<int>(gfx.GetVideoResolution()))
  {
    {
      std::unique_lock gfxLock(gfx);
      DISPLAYSTATE::CGcSetScope gcSetScope;
      m_guiDiscarded = 0;
      if (!SupersededOnW(*job))
      {
        const bool created = ApplyDriveReply(*job);
        OUTPUT::NoteDriveReply(job->kind, job->failedUnbound);
        ReportDriveSet(*job, created, -1, -1, false);
        NoteDriveShadowBackups();
        if (created)
          CRenderSystemGLES::ResetRenderSystem(job->res.iWidth, job->res.iHeight);
      }
    }
    gfx.SetHDRType(job->hdrType);
    CLog::Log(LOGINFO, "MIDPLAY setting job seq={} adopted on GC's row {}: no GC set", start.seq,
              index);
    answer(Answer::ADOPTED, Form::ADOPTED);
    return;
  }

  // M9's adopt: GC's set takes the reply (SetFullScreenOnW: ApplyDriveReply, the OUTPUTDRIVE set
  // line with origin=start, the backups), then GC's row and the start's HDR type
  bool adopted = false;
  const char* step = "adopt";
  try
  {
    DISPLAYSTATE::SetInStartAdopt(true);
    m_adoptJob = job;
    if (!start.midplay && aml_transaction_hooks().adoptThrow == "before")
    {
      CLog::Log(LOGWARNING, "TXTEST adoptthrow before T={}", start.T);
      throw std::runtime_error("test throw before the adopt");
    }
    // 5.G-3: main's mid-play order (RM's SetHDRType before its set), and no re-map, whose
    // second WINDOW_RESIZE main's mid-play set never sends
    if (start.midplay)
      gfx.SetHDRType(job->hdrType);
    gfx.SetVideoResolution(static_cast<RESOLUTION>(index), true);
    adopted = !m_adoptJob;
    m_adoptJob.reset();
    DISPLAYSTATE::SetInStartAdopt(false);
    if (adopted && !start.midplay)
    {
      step = "re-map";
      gfx.ApplyModeChange(static_cast<RESOLUTION>(index));
      gfx.SetHDRType(job->hdrType);
    }
  }
  catch (...)
  {
    DISPLAYSTATE::SetInStartAdopt(false);
    m_adoptJob.reset();
    std::string what = "unknown exception";
    try
    {
      throw;
    }
    catch (const std::exception& e)
    {
      what = e.what();
    }
    catch (...)
    {
    }
    CLog::Log(LOGERROR, "{} T={} reply dropped after a throw at {}: {}", start.Tag(), start.T, step,
              what);
    NoteAppliedReply(*job);
    const auto state = DISPLAYSTATE::Get();
    const int committed =
        state ? FindResolution(state->strId, state->refresh, state->dwFlags) : -1;
    if (!adopted)
    {
      // r5 M1: the wire is unknown to main now: one ordinary set by value, run in full
      m_bWindowCreated = false;
      if (committed >= 0)
      {
        m_startRecovery = {};
        m_startRecovery.id = OUTPUT::NextDriveId();
        m_startRecovery.job = job->start;
        CLog::Log(LOGERROR, "{} T={} reply: recovery set {} posted (request {})", start.Tag(),
                  start.T, committed, m_startRecovery.id);
        CServiceBroker::GetAppMessenger()->PostMsg(TMSG_SETVIDEORESOLUTION, committed, 1, nullptr,
                                                   "start-recovery");
        NoteDriveShadowBackups();
        answer(Answer::RECOVERING, Form::RECOVERING);
        return;
      }
      // E2-8b NOTE: no recovery set without the committed mode in main's table: failed, so the
      // hand-back's full set decides
      CLog::Log(LOGERROR, "{} T={} reply: committed mode not in main's table, no recovery",
                start.Tag(), start.T);
    }
    else if (committed >= 0)
    {
      // r6 L2: the surface is rebuilt; GC to the committed mode by value, no set
      try
      {
        gfx.ApplyModeChange(static_cast<RESOLUTION>(committed));
      }
      catch (const std::exception& again)
      {
        CLog::Log(LOGERROR, "{} T={} reply: the re-map threw too: {}", start.Tag(), start.T,
                  again.what());
      }
    }
    NoteDriveShadowBackups();
    answer(Answer::FAILED, Form::FAILED);
    return;
  }
  if (!adopted)
  {
    CLog::Log(LOGERROR, "{} T={} reply: GC's set did not take the Start job", start.Tag(), start.T);
    NoteAppliedReply(*job);
    answer(Answer::FAILED, Form::FAILED);
    return;
  }
  answer(Answer::ADOPTED, Form::ADOPTED);
}

void CWinSystemAmlogicGLESContext::SetVSyncImpl(bool enable)
{
  if (!m_pGLContext->SetVSync(enable))
  {
    CLog::Log(LOGERROR, "{},Could not set egl vsync", __FUNCTION__);
  }
}

void CWinSystemAmlogicGLESContext::PresentRender(bool rendered, bool videoLayer)
{
  // codec_dv #2: the delay 0 reset CreateSurfaceTail held for a posted DV engage, at the first
  // frame after the engage ran (before the not-ready return: today's reset did not need ready)
  const bool engagePosted = m_dvEngagesPosted.load() > 0;
  if (m_resetAfterEngage && !engagePosted)
  {
    m_resetAfterEngage = false;
    if (DisplayResetAllowed())
    {
      CLog::Log(LOGINFO, "CWinSystemAmlogic: display reset after the posted DV engage");
      ResetDisplayNow(m_resetAfterEngageGen);
    }
    else
      CLog::Log(LOGINFO, "CWinSystemAmlogic: display reset after the posted DV engage dropped: "
                         "the display is lost again (owed to the next reset)");
  }

  const bool hotplugPending = IsHotplugPending();
  if (hotplugPending || !IsPresentationReady())
  {
    if (m_wHotplug.load())
    {
      RenderGateSkip(rendered, hotplugPending);
      FinishGatedFrame(rendered);
    }
    KODI::TIME::Sleep(10ms);
    return;
  }

  SRenderGateProbe::Clock::time_point gateEntry{};
  if (m_renderGate.Tracking())
  {
    gateEntry = SRenderGateProbe::Clock::now();
    if (m_renderGate.open)
      RenderGateOpen(rendered, gateEntry);
    m_renderGate.curSwapUs = -1;
    m_renderGate.curWaitUs = -1;
    m_renderGate.curLockUs = -1;
    m_renderGate.curBuildUs = -1;
    m_renderGate.curTaken = false;
    m_renderGate.curSubmit = m_coordinator ? "-" : "legacy";
  }

  // GT-6: C cleared the GUI plane (or main caught up with the presented regime): draw it again
  if (const uint64_t repaints = DISPLAYSTATE::GuiRepaints(); repaints != m_guiRepaintsSeen)
  {
    m_guiRepaintsSeen = repaints;
    m_guiRepaintFrames = std::max(m_guiRepaintFrames, 3);
  }
  if (m_guiRepaintFrames > 0)
    CServiceBroker::GetGUI()->GetWindowManager().MarkDirty();

  aml_note_present(rendered);
  SetVSync(true);
  // a frame without a video pass (or without the graphics) takes them off. Route C only: on the
  // GT route main's sets are empty, so m_hdrGraphicsShown is false there
  if (rendered && !m_hdrGraphicsThisFrame && m_hdrGraphicsShown)
  {
    PresentHdrGraphics(SHdrGraphics());
    m_hdrGraphicsSelfClears++;
  }
  bool paced = false;
  if (m_coordinator)
  {
    ReleaseReturnedGuiBuffers();
    if (rendered)
      paced = SubmitGuiFrame();
  }
  else if (rendered)
  {
#if defined(EGL_ANDROID_native_fence_sync) && defined(EGL_KHR_fence_sync)
    if (m_eglFence)
    {
      int fd = m_amlDisplay->TakeOutFenceFd();
      if (fd != -1)
      {
        m_eglFence->CreateKMSFence(fd);
        m_eglFence->WaitSyncGPU();
      }

      m_eglFence->CreateGPUFence();
    }
#endif

    // Ignore errors - eglSwapBuffers() sometimes fails during modeswaps on AML,
    // there is probably nothing we can do about it
    const auto swapAt = m_renderGate.Tracking() ? SRenderGateProbe::Clock::now()
                                                : SRenderGateProbe::Clock::time_point{};
    m_pGLContext->TrySwapBuffers();
    if (m_renderGate.Tracking())
      m_renderGate.curSwapUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                   SRenderGateProbe::Clock::now() - swapAt)
                                   .count();

#if defined(EGL_ANDROID_native_fence_sync) && defined(EGL_KHR_fence_sync)
    if (m_eglFence)
    {
      int fd = m_eglFence->FlushFence();
      m_amlDisplay->SetInFenceFd(fd);

      m_eglFence->WaitSyncCPU();
    }
#endif

    if (m_amlGBMUtils && m_amlGBMUtils->LockFrontBuffer(m_amlDisplay->aml_get_Device_handle()))
    {
      if (const auto state = DISPLAYSTATE::LinkState())
        m_amlDisplay->FlipPage(*state, m_amlGBMUtils->GetFBId());
      else
        m_amlDisplay->FlipPage(m_amlGBMUtils->GetFBId());
      if (m_guiRepaintFrames > 0)
        m_guiRepaintFrames--;
    }
  }
  if (m_renderGate.after >= 0)
    RenderGateAfter(rendered, gateEntry, SRenderGateProbe::Clock::now());
  if (m_wHotplug.load())
  {
    m_renderGate.begun = false;
    // after the present: the line stays out of the probe's timed window
    if (m_gateFinish.open)
      LogGatedFinishes();
  }

  // The loop paces on the vblank unless the video release's poll or the wait
  // for the GUI frame's commit does.
  if (!paced && (m_coordinator || !rendered) && (!videoLayer || aml_video_presenter_active()))
  {
    // no vblank to wait on (disconnected, CRTC off): pace as the video
    // release's 50 ms poll did, not at 100% CPU
    if (!DrmVsync() && (m_coordinator || aml_video_presenter_active()))
      KODI::TIME::Sleep(50ms);
  }

  // polled every frame so the lock reads count from the mode set. 5.B2-6: under on only the
  // inline boot set arms it; W's sets run SETTLE on W's clock. codec_dv #2: not before a posted
  // DV engage has run (its sink lock would be the pre-engage one)
  const bool locked = m_delayDispReset && !engagePosted && SinkLockedAfterModeSet();
  const auto sinceModeSet = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - m_modeSetAt);
  // a link that never reports lock must not hold the start past the delay + 3 s
  if (m_delayDispReset && !engagePosted && m_dispResetTimer.IsTimePast() &&
      (locked || sinceModeSet > m_resetDelay + 3000ms) && DisplayResetAllowed())
  {
    m_delayDispReset = false;
    // 5.B3-7a (O3): the test above, again inside the lock, with the armed set's lost generation;
    // a drop disarms the poll (owed to the next reset)
    std::unique_lock<CCriticalSection> lock(m_resourceSection, std::defer_lock);
    const bool ordering = OUTPUT::OrderingOn();
    if (ordering)
    {
      lock.lock();
      if (!ResetStillArmedLocked(m_pollLostGen, "poll"))
        return;
    }
    CLog::Log(LOGINFO, "CWinSystemAmlogic: display reset {} ms after the mode set ({})",
              sinceModeSet.count(), locked ? "delay and sink lock" : "sink never locked");
    if (!ordering)
      lock.lock();
    // tell any shared resources
    for (std::vector<IDispResource *>::iterator i = m_resources.begin(); i != m_resources.end(); ++i)
    {
      (*i)->OnResetDisplay();
      LedgerReset(*i, m_resetDelay);
    }
    LedgerResetDone();
    CloseLostSpan();
    DeliverRestoreSettled();
    lock.unlock();
    OUTPUT::TestStopAt("8");
  }
}

bool CWinSystemAmlogicGLESContext::SubmitGuiFrame()
{
  // R5: keep this frame in the back buffer and draw it again
  if (m_guiLocked >= GUI_LOCK_CAP)
  {
    // 5.B2-4 gate (P5-38): counted under on
    if (m_outputWorkerStarted && SurfaceEpochOn() &&
        (++m_guiLockCapStops <= 3 || m_guiLockCapStops % 100 == 0))
      CLog::Log(LOGINFO, "UIEPOCH GUI_LOCK_CAP stop {}", m_guiLockCapStops);
    CServiceBroker::GetGUI()->GetWindowManager().MarkDirty();
    if (m_renderGate.Tracking())
      m_renderGate.curSubmit = "lock-cap";
    return false;
  }

  int fence = -1;
#if defined(EGL_ANDROID_native_fence_sync) && defined(EGL_KHR_fence_sync)
  if (m_eglFence)
    m_eglFence->CreateGPUFence();
#endif

  // Ignore errors - eglSwapBuffers() sometimes fails during modeswaps on AML,
  // there is probably nothing we can do about it
  const auto swapAt = m_renderGate.Tracking() ? SRenderGateProbe::Clock::now()
                                              : SRenderGateProbe::Clock::time_point{};
  static uint64_t s_swapFails = 0;
  const bool swapped = m_pGLContext->TrySwapBuffers();
  const EGLint swapError = swapped ? EGL_SUCCESS : eglGetError();
  if (!swapped && (++s_swapFails <= 5 || s_swapFails % 100 == 0))
    CLog::Log(LOGINFO, "CWinSystemAmlogic: GUI swap failed ({:#x}) holding {} buffers, n={}",
              swapError, m_guiLocked, s_swapFails);
  // review: a swap that succeeds holding the cap proves the cap wrong (a transient failure, a
  // leaked count): main stops waiting for a flip that may never come
  if (swapped && m_guiLockCap && m_guiLocked >= m_guiLockCap)
  {
    CLog::Log(LOGINFO, "CWinSystemAmlogic: GUI swap succeeded holding {} buffers: limit {} raised",
              m_guiLocked, m_guiLockCap);
    m_guiLockCap = m_guiLocked + 1;
  }
  if (!swapped)
    GuiFrameLost(swapError == EGL_BAD_ALLOC ? m_guiLocked : 0);
  if (m_renderGate.Tracking())
    m_renderGate.curSwapUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                 SRenderGateProbe::Clock::now() - swapAt)
                                 .count();

#if defined(EGL_ANDROID_native_fence_sync) && defined(EGL_KHR_fence_sync)
  if (m_eglFence)
    fence = m_eglFence->FlushFence();
#endif

  uint32_t fbId = 0;
  const auto lockAt = m_renderGate.Tracking() ? SRenderGateProbe::Clock::now()
                                              : SRenderGateProbe::Clock::time_point{};
  const int known = m_amlGBMUtils->KnownBuffers();
  gbm_bo* bo = m_amlGBMUtils->LockFront(m_amlDisplay->aml_get_Device_handle(), fbId);
  // drawn with every buffer held and no new one made: Mali dropped the drawing without an error,
  // and this buffer still has its old picture
  if (bo && m_guiDrawnFull && m_amlGBMUtils->KnownBuffers() == known)
  {
    m_amlGBMUtils->Release(bo);
    bo = nullptr;
    GuiFrameLost(known);
  }
  else if (bo)
    m_guiLostInRow = 0;
  m_guiDrawnFull = false;
  const auto buildAt = m_renderGate.Tracking() ? SRenderGateProbe::Clock::now()
                                               : SRenderGateProbe::Clock::time_point{};
  drmModeAtomicReqPtr req = nullptr;
  if (bo)
  {
    // 5.B3-4: under hotplugworker the request is built from the published state
    if (const auto state = DISPLAYSTATE::LinkState())
      req = m_amlDisplay->BuildFlipRequest(*state, fbId);
    else
      req = m_amlDisplay->BuildFlipRequest(fbId);
  }
  if (m_renderGate.Tracking())
  {
    const auto builtAt = SRenderGateProbe::Clock::now();
    m_renderGate.curLockUs =
        std::chrono::duration_cast<std::chrono::microseconds>(buildAt - lockAt).count();
    if (bo)
      m_renderGate.curBuildUs =
          std::chrono::duration_cast<std::chrono::microseconds>(builtAt - buildAt).count();
    m_renderGate.curSubmit = !bo ? "no-buffer" : !req ? "no-request" : "ok";
  }
  if (!req)
  {
    if (bo)
      m_amlGBMUtils->Release(bo);
    if (fence >= 0)
      close(fence);
    return false;
  }

  m_guiLocked++;
  // GT-6: the encoding this frame was drawn in, for C's knob order (sRGB before main's first
  // apply)
  const uint8_t applied = DISPLAYSTATE::GetMainApplied().tag;
  const uint64_t seq = m_coordinator->SubmitUi(
      bo, fbId, req, fence, m_surfaceEpoch,
      applied ? applied
              : DISPLAYSTATE::KnobTag(DISPLAYSTATE::GuiEncoding::Srgb, DISPLAYSTATE::SKnobs()),
      GRAPHICSTICK::MainHandBack());
  if (!seq)
  {
    // 5.B2-4 (SM4): refused, a buffer of a surface C no longer takes
    if (m_amlGBMUtils->Release(bo, m_surfaceEpoch))
      m_guiLocked--;
    if (m_renderGate.Tracking())
      m_renderGate.curSubmit = "refused";
    return false;
  }
  if (m_guiRepaintFrames > 0)
    m_guiRepaintFrames--;
  if (m_guiLockedLogSet && m_guiRepaintFrames == 0)
  {
    CLog::Log(LOGINFO, "OUTPUTDRIVE set={} guiLocked {} after the repaint frames", m_guiLockedLogSet,
              m_guiLocked);
    m_guiLockedLogSet = 0;
  }

  // At most one frame ahead: this one is committed once the previous flip
  // lands, as the render thread's own flip used to wait for it. Rendering the
  // next frame overlaps that flip.
  const auto waitAt = m_renderGate.Tracking() ? SRenderGateProbe::Clock::now()
                                              : SRenderGateProbe::Clock::time_point{};
  const bool taken = m_coordinator->WaitTaken(seq, 50ms);
  if (!taken)
  {
    static int s_guiTakenTimeouts = 0;
    if (const int n = ++s_guiTakenTimeouts; n <= 3 || n % 100 == 0)
      CLog::Log(LOGERROR, "RPTIMEOUT gui_taken: GUI frame {} not taken by C in 50 ms (n={})", seq,
                n);
  }
  if (m_renderGate.Tracking())
  {
    m_renderGate.curWaitUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                 SRenderGateProbe::Clock::now() - waitAt)
                                 .count();
    m_renderGate.curTaken = taken;
  }
  return true;
}

void CWinSystemAmlogicGLESContext::RenderGateSkip(bool rendered, bool hotplugPending)
{
  using namespace std::chrono;
  SRenderGateProbe& g = m_renderGate;
  const auto now = SRenderGateProbe::Clock::now();
  if (!g.open)
  {
    if (g.after >= 0)
      RenderGateFlush("a new span");
    g.open = true;
    g.hotplug = hotplugPending;
    g.start = now;
    g.maxGapUs = 0;
    g.drawn = 0;
    g.unbegun = 0;
    g.skipped = 0;
  }
  else
    g.maxGapUs =
        std::max<int64_t>(g.maxGapUs, duration_cast<microseconds>(now - g.lastSkip).count());
  g.lastSkip = now;
  g.skipped++;
  if (rendered && g.begun)
    g.drawn++;
  else if (rendered)
    g.unbegun++;
  g.begun = false;
}

void CWinSystemAmlogicGLESContext::RenderGateOpen(bool rendered,
                                                  SRenderGateProbe::Clock::time_point now)
{
  using namespace std::chrono;
  SRenderGateProbe& g = m_renderGate;
  g.open = false;
  g.openedAt = now;
  const auto ms = [](auto d) { return duration_cast<milliseconds>(d).count(); };
  const bool applied = g.applyAt > g.start;
  const bool begun = g.begun;
  CLog::Log(LOGINFO,
            "RENDERGATE span {} ms ({}): {} frames drawn, {} presents skipped ({} drawn without a "
            "BeginRender), max gap {} ms; open {} ms after reply {}'s apply, its BeginRender +{} "
            "ms, present {} ms after it ({})",
            ms(now - g.start), g.hotplug ? "hotplug" : "not-ready", g.drawn, g.skipped, g.unbegun,
            g.maxGapUs / 1000, applied ? std::to_string(ms(now - g.applyAt)) : "-",
            applied ? std::to_string(g.applyReply) : "-",
            applied && begun ? std::to_string(ms(g.beginAt - g.applyAt)) : "-",
            begun ? std::to_string(ms(now - g.beginAt)) : "-",
            !rendered ? "undrawn"
            : begun   ? "drawn"
                      : "drawn without a BeginRender");
  g.after = 0;
  g.undrawn = 0;
}

void CWinSystemAmlogicGLESContext::RenderGateAfter(bool rendered,
                                                   SRenderGateProbe::Clock::time_point entry,
                                                   SRenderGateProbe::Clock::time_point done)
{
  using namespace std::chrono;
  SRenderGateProbe& g = m_renderGate;
  const auto from = g.applyAt > g.start ? g.applyAt : g.openedAt;
  if (!rendered)
  {
    g.undrawn++;
    if (entry - g.openedAt > 2s)
      RenderGateFlush("2 s");
    return;
  }
  const int i = g.after;
  g.atMs[i] = duration_cast<milliseconds>(entry - from).count();
  g.begunAt[i] = g.begun;
  g.drawUs[i] = g.begun ? duration_cast<microseconds>(entry - g.beginAt).count() : -1;
  g.swapUs[i] = g.curSwapUs;
  g.lockUs[i] = g.curLockUs;
  g.buildUs[i] = g.curBuildUs;
  g.submit[i] = g.curSubmit;
  g.waitUs[i] = g.curWaitUs;
  g.taken[i] = g.curTaken;
  g.presentUs[i] = duration_cast<microseconds>(done - entry).count();
  if (++g.after == SRenderGateProbe::AFTER)
    RenderGateFlush("done");
}

void CWinSystemAmlogicGLESContext::RenderGateFlush(const char* why)
{
  SRenderGateProbe& g = m_renderGate;
  std::string frames;
  const auto us = [](int64_t v)
  { return v < 0 ? std::string("-") : fmt::format("{:.1f}", v / 1000.0); };
  for (int i = 0; i < g.after; i++)
    frames += fmt::format(
        " | +{} ms: draw {}{} swap {} lock {} build {} submit {} wait {}{} present {}", g.atMs[i],
        us(g.drawUs[i]), g.begunAt[i] ? "" : " (no BeginRender)", us(g.swapUs[i]), us(g.lockUs[i]),
        us(g.buildUs[i]), g.submit[i], us(g.waitUs[i]),
        g.waitUs[i] < 0 ? ""
        : g.taken[i]    ? " taken"
                        : " timeout",
        us(g.presentUs[i]));
  CLog::Log(LOGINFO, "RENDERGATE after the span ({}, from {}): {} drawn presents, {} undrawn{}",
            why, g.applyAt > g.start ? "the apply" : "the open", g.after, g.undrawn, frames);
  g.after = -1;
}

void CWinSystemAmlogicGLESContext::FinishGatedFrame(bool rendered)
{
  using namespace std::chrono;
  SGateFinish& f = m_gateFinish;
  if (!f.open)
    f = SGateFinish{true};
  if (!rendered)
    return;
  // On the S6's Mali driver each frame drawn into the unswapped back buffer is its own GPU job
  // (~3 ms of GUI) that only a swap or a finish runs, not a flush or a clear: left queued while
  // the gate holds the swap, they all ran inside the first swap after it (~600 ms for ~200
  // frames) and their memory stayed held (+45-60 MB). Run here, each costs main its own GPU time
  // on top of the gate's 10 ms sleep. Not at R5's cap: a job forced with no free surface buffer
  // is the libMali crash, and the returned buffers are not released while the gate is shut
  if (m_coordinator && m_guiLocked >= GUI_LOCK_CAP)
  {
    f.capSkips++;
    return;
  }
  const auto at = steady_clock::now();
  glFinish();
  const int64_t us = duration_cast<microseconds>(steady_clock::now() - at).count();
  f.finishes++;
  f.sumUs += us;
  f.maxUs = std::max(f.maxUs, us);
}

void CWinSystemAmlogicGLESContext::LogGatedFinishes()
{
  const SGateFinish& f = m_gateFinish;
  if (f.finishes > 0 || f.capSkips > 0)
    CLog::Log(LOGINFO,
              "RENDERGATE finish: {} gated frames finished, {} skipped at R5's lock cap, sum "
              "{:.1f} ms, max {:.1f} ms",
              f.finishes, f.capSkips, f.sumUs / 1000.0, f.maxUs / 1000.0);
  m_gateFinish = SGateFinish{};
}

void CWinSystemAmlogicGLESContext::ReleaseReturnedGuiBuffers()
{
  m_coordinator->TakeReturned(m_guiReturned, m_guiReturnedEpochs);
  if (!m_outputWorkerStarted || !SurfaceEpochOn())
  {
    for (gbm_bo* bo : m_guiReturned)
      m_amlGBMUtils->Release(bo);
    m_guiLocked -= static_cast<int>(m_guiReturned.size());
  }
  else
  {
    // 5.B2-4 (SM1): filtered on C's epoch before the bo is touched
    int released = 0;
    for (size_t i = 0; i < m_guiReturned.size(); i++)
    {
      if (m_guiReturnedEpochs[i] != m_surfaceEpoch)
        CLog::Log(LOGERROR, "UIEPOCH ASSERT a buffer of epoch {} returned at surface epoch {}",
                  m_guiReturnedEpochs[i], m_surfaceEpoch);
      else if (m_amlGBMUtils->Release(m_guiReturned[i], m_guiReturnedEpochs[i]))
        released++;
    }
    m_guiLocked -= released;
    if (m_guiLocked < 0)
    {
      CLog::Log(LOGERROR, "UIEPOCH ASSERT m_guiLocked {}", m_guiLocked);
      m_guiLocked = 0;
    }
  }
  m_guiReturned.clear();
  m_guiReturnedEpochs.clear();
}

void CWinSystemAmlogicGLESContext::DetachGuiSurface()
{
  if (!m_coordinator)
    return;
  // 5.B2-4: the UI epoch steps here until 5.B2-5 moves the reclaim into W's park (r1 L9)
  const bool surfaceEpoch = m_outputWorkerStarted && SurfaceEpochOn();
  uint64_t epoch = 0;
  if (surfaceEpoch)
    epoch = m_coordinator->DetachUiSurfaceNewEpoch(
        m_pGLContext->GetConfigAttrib(EGL_NATIVE_VISUAL_ID));
  else
    m_coordinator->DetachUiSurface();
  ReleaseReturnedGuiBuffers();
  if (surfaceEpoch && m_coordinator->HoldsUiEpochBelow(epoch))
    CLog::Log(LOGERROR, "UIEPOCH ASSERT C still holds a GUI buffer below epoch {}", epoch);
  m_guiDiscarded += m_guiLocked;
  // anything still counted belongs to the old surface and never comes back
  m_guiLocked = 0;
}

// Clear the OSD/overlay plane to opaque black at playback teardown. On this
// dual-plane box the OSD/GBM plane keeps scanning out its cached front buffer
// until a real cleared present swaps in (see the compositing notes above); when
// a BD menu / subtitle overlay is still up at stop, the overlay renderer is
// destroyed and no normal render pass overdraws those pixels, so the stale menu
// lingers. Present a genuine cleared buffer through the vetted PresentRender
// path (guarded LockFrontBuffer + fence handshake), once per buffer in the
// swap chain, paced on vblank so each NONBLOCK atomic commit settles before the
// next buffer is reused. Caller guarantees the rendering thread + current
// context.
bool CWinSystemAmlogicGLESContext::GuiPlaneIsPQ() const
{
  // published by main's own ApplyGuiEncoding and EndRenderSession: the overlay renderer reads it
  // on main, in step with the knobs and the GUI shaders' transfer
  return DISPLAYSTATE::GetMainApplied().encoding == DISPLAYSTATE::GuiEncoding::ScalarPq;
}

bool CWinSystemAmlogicGLESContext::GuiCompositeIsHlg() const
{
  // main's own state, set by SetGuiCompositing on main where the overlay renderer reads it
  return m_guiCompositing && m_guiCompositeTransfer == AVCOL_TRC_ARIB_STD_B67;
}

bool CWinSystemAmlogicGLESContext::HdrGraphicsOnPlane() const
{
  return m_guiCompositing && m_graphicsPlane && m_graphicsPlane->CanShow();
}

const char* CWinSystemAmlogicGLESContext::GraphicsTickRefusal() const
{
  if (!m_graphicsPlane)
    return "graphicsplane";
  return m_graphicsPlane->TickRefusal();
}

void CWinSystemAmlogicGLESContext::PresentHdrGraphics(const SHdrGraphics& graphics)
{
  if (!m_graphicsPlane)
    return;
  SHdrGraphics shown = graphics;
  shown.limited = UseLimitedColor();
  shown.handBack = GRAPHICSTICK::MainHandBack();
  m_hdrGraphicsThisFrame = true;
  m_hdrGraphicsShown = !shown.images.empty();
  m_graphicsPlane->Show(std::move(shown));
}

void CWinSystemAmlogicGLESContext::ClearOverlayPlane()
{
  if (m_hdrGraphicsShown)
  {
    PresentHdrGraphics(SHdrGraphics());
    m_hdrGraphicsSelfClears++;
  }

  if (!m_pGLContext || !m_amlGBMUtils)
    return;

  // Bind the default framebuffer: on a DV/HDR (composite) disc the GUI FBO may
  // still be bound, and a raw glClear would clear that offscreen texture rather
  // than the back buffer that is presented.
  if (m_guiFbo.IsValid() && m_guiFbo.IsBound())
    m_guiFbo.EndRender();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDisable(GL_SCISSOR_TEST);

  // Opaque black: makes the OSD plane itself black regardless of the amvideo
  // plane teardown (a transparent clear would let residual video show through).
  // black is 0 in every transfer function, so this is correct on the PQ
  // composite plane too, without running the composite shader.
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);

  for (int i = 0; i < 3; i++)
  {
    if (BeginGuiDraw())
    {
      glClear(GL_COLOR_BUFFER_BIT);
      PresentRender(true, false);
    }
    DrmVsync();
  }

  m_guiFboClean = true;
}

// GUI HDR/DV compositing. The GUI/OSD is rendered into an sRGB FBO, then a
// single full-screen pass transforms it sRGB -> BT.709->BT.2020 -> ST2084 PQ
// (CGuiCompositeShaderGLES) into the OSD plane back buffer. This does the
// transfer/gamut/PQ conversion ONCE, post-blend, so anti-aliased and
// translucent GUI edges blend correctly in sRGB rather than in PQ space (the
// per-primitive shader encode did the latter -> aliased menu text). Ported
// from CWinSystemGbmGLESContext; Amlogic has no Kodi-managed DRM planes but is
// structurally dual-plane - the OSD/GBM plane is alpha-composited over the
// separate amvideo hardware plane by the VPP - so the GBM D2P branches are
// taken unconditionally here.
bool CWinSystemAmlogicGLESContext::SetGuiCompositing(int colorTransfer)
{
  m_guiCompositing = (colorTransfer != 0);

  if (m_guiCompositing)
  {
    if (!BuildCompositeShader())
    {
      m_guiCompositing = false;
      DISPLAYSTATE::PublishRegimeComposite(false, "composite build");
      return false;
    }

    // GUI reference white follows videoscreen.guipeakluminance instead of the
    // composite's hardcoded 203 nits, so the setting is a working brightness
    // control here too and means the same thing as on the per-primitive path.
    // At the shipped default this is ~199 nits, i.e. a <2% change from before.
    const float peak(CGuiCompositeShaderGLES::PeakFromPQCode(GetGuiSdrPeakLuminance()));
    if (colorTransfer == m_guiCompositeTransfer && peak == m_guiCompositePeak)
      return true;
    m_compositeShader->SetSdrPeak(peak);

    if (!m_compositeShader->CreateLUTs(colorTransfer))
    {
      // CreateLUTs commits only on success: LUTs this program built for the same transfer
      // are still live, so keep compositing with them at the old reference white (as
      // BeginGuiComposite does for a live peak change, and G's raster since 3159b6ef78),
      // never drop to the scalar fallback for a peak change
      if (colorTransfer == m_guiCompositeTransfer)
      {
        CLog::Log(LOGWARNING, "CWinSystemAmlogicGLESContext: GUI peak luminance change "
                              "rejected, keeping the previous reference white");
        m_compositeShader->SetSdrPeak(m_guiCompositePeak);
        m_guiCompositePeak = peak;
        return true;
      }
      CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to create LUTs");
      m_compositeShader.reset();
      m_guiCompositing = false;
      DISPLAYSTATE::PublishRegimeComposite(false, "composite luts");
      return false;
    }
    m_guiCompositeTransfer = colorTransfer;
    m_guiCompositePeak = peak;
    // a composite rebuilt after a failure is available again (no epoch when it already was)
    DISPLAYSTATE::PublishRegimeComposite(true, "composite built");
  }
  else
  {
    m_guiFbo.Cleanup();
    m_guiFboWidth = 0;
    m_guiFboHeight = 0;
    m_hdrFbo.Cleanup();
    m_hdrFboWidth = 0;
    m_hdrFboHeight = 0;
    m_hdrFboHasContent = false;
    m_hdrFboUnavailable = false;
    // Compiling the program takes 19-41 ms (design §16.14), inside
    // CRenderManager::Configure under the locks the presentation coordinator's
    // tick needs: every SDR -> composite segment change cost the tick one or two
    // vblanks. On validated hardware the program is kept for the next composite
    // segment (its LUTs are rebuilt there, under 1 ms); only the FBOs go.
    if (!aml_presentation_validated())
      m_compositeShader.reset();
  }

  return m_guiCompositing;
}

void CWinSystemAmlogicGLESContext::ResetGuiLockCap(int width, int height, uint32_t format)
{
  // a mode set rebuilds the surface at the same size: the limit holds (no frame lost to relearn
  // it). A wrong one clears itself at the next swap that succeeds holding it
  const uint64_t surface = (static_cast<uint64_t>(width & 0xffff) << 48) |
                           (static_cast<uint64_t>(height & 0xffff) << 32) | format;
  if (surface != m_guiLockCapSurface || !m_guiLockCap)
  {
    // native 4K: Mali never has the memory for a third buffer. Not learned from a failed swap, as
    // the draw after one can crash the S6's libMali
    m_guiLockCap = width > 1920 && height > 1080 ? GUI_DRAW_CAP - 1 : GUI_DRAW_CAP;
  }
  m_guiLockCapSurface = surface;
  m_guiDrawnFull = false;
  m_guiStarvedSince.reset();
  m_guiRetryAt = {};
  m_guiLostInRow = 0;
}

void CWinSystemAmlogicGLESContext::GuiFrameLost(int held)
{
  // held: the buffers held when Mali had none to draw into (0: lost for another reason)
  static uint64_t s_lost = 0;
  if (++s_lost <= 20 || s_lost % 100 == 0)
    CLog::Log(LOGINFO, "CWinSystemAmlogic: GUI frame lost holding {} buffers, n={}", held, s_lost);
  // one buffer is always on screen: a limit of one would never be met
  if (held > 1 && (!m_guiLockCap || held < m_guiLockCap))
  {
    m_guiLockCap = held;
    CLog::Log(LOGINFO, "CWinSystemAmlogic: main draws holding fewer than {} GUI buffers from now on",
              held);
  }
  // a shortage that lasts: once in a while, not with every pass
  if (++m_guiLostInRow > 3)
    m_guiRetryAt = std::chrono::steady_clock::now() + 500ms;
  // nothing else may change on screen: draw it again. Twice, as Mali also drops the frame after a
  // failed swap
  m_guiRepaintFrames = std::max(m_guiRepaintFrames, 2);
  CServiceBroker::GetGUI()->GetWindowManager().MarkDirty();
}

bool CWinSystemAmlogicGLESContext::WaitForGuiBuffer()
{
  // drawn while C holds every buffer of the surface and Mali has no memory for one more (native
  // 4K: two buffers), the frame has nowhere to go and is lost: the swap fails (EGL_BAD_ALLOC), or
  // succeeds with an old picture if a buffer came back since. On the S6 the next draw can crash.
  // Stock never draws then: its flip blocks main. Here main waits for C's next flip instead, and
  // skips the pass without one (a commit can block for two periods, C is parked in a mode set)
  if (!m_coordinator || !m_guiLockCap || m_guiLocked < m_guiLockCap || IsHotplugPending() ||
      !IsPresentationReady())
    return true;
  static uint64_t s_waits = 0;
  static uint64_t s_timeouts = 0;
  constexpr auto GUI_BUFFER_WAIT = std::chrono::milliseconds(50);
  const auto deadline = std::chrono::steady_clock::now() + GUI_BUFFER_WAIT;
  s_waits++;
  ReleaseReturnedGuiBuffers();
  while (m_guiLocked >= m_guiLockCap)
  {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline ||
        !m_coordinator->WaitUiReturned(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)))
    {
      if (++s_timeouts <= 5 || s_timeouts % 100 == 0)
        CLog::Log(LOGINFO,
                  "CWinSystemAmlogic: no GUI buffer back after {} ms (holding {}), waits={} "
                  "timeouts={}",
                  GUI_BUFFER_WAIT.count(), m_guiLocked, s_waits, s_timeouts);
      return false;
    }
    ReleaseReturnedGuiBuffers();
  }
  return true;
}

bool CWinSystemAmlogicGLESContext::BeginGuiDraw()
{
  const auto now = std::chrono::steady_clock::now();
  if (now < m_guiRetryAt)
  {
    KODI::TIME::Sleep(10ms);
    return false;
  }
  if (WaitForGuiBuffer())
    m_guiStarvedSince.reset();
  else
  {
    // a count that is wrong must not stop the GUI for good: one try a second
    if (!m_guiStarvedSince)
      m_guiStarvedSince = now;
    if (now - *m_guiStarvedSince < 1s)
      return false;
    m_guiStarvedSince = now;
    CLog::Log(LOGWARNING, "CWinSystemAmlogic: no GUI buffer for 1 s, drawing without");
  }
  m_guiDrawnFull |= m_coordinator && m_amlGBMUtils &&
                    m_guiLocked >= std::max(m_amlGBMUtils->KnownBuffers(), 1);
  return true;
}

bool CWinSystemAmlogicGLESContext::BeginRender()
{
  if (!BeginGuiDraw() || !CRenderSystemGLES::BeginRender())
    return false;

  if (m_wHotplug.load())
    m_renderGate.begun = true;
  if (m_renderGate.Tracking())
    m_renderGate.beginAt = SRenderGateProbe::Clock::now();

  // The HDR overlay FBO holds content only for the frame whose video pass drew
  // it (EndHdrOverlayRender sets this again). Without the reset, a window with
  // no video pass - the user backing out to a skin window without a
  // videowindow, or RenderWithoutPicture returning early - kept compositing the
  // last subtitle/menu frame under the GUI until playback stopped.
  m_hdrFboHasContent = false;
  m_hdrGraphicsThisFrame = false;

  // CApplication::Render runs the video pass (RenderEx) before the GUI here. HDR
  // overlays go to their own FBO when it can be created (BeginHdrOverlayRender)
  // and fall back to this back buffer otherwise. Clear before that pass rather
  // than after it, or the composite would present a fallback draw wiped - and
  // letterbox areas would keep stale swap-chain content otherwise.
  if (m_guiCompositing)
  {
    // the scissor box still holds whatever the previous frame's GUI left
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
  }

  return true;
}

bool CWinSystemAmlogicGLESContext::BeginGuiComposite(bool guiWillRender)
{
  if (!m_guiCompositing)
    return false;

  m_guiWillRender = guiWillRender;

  int width = m_nWidth;
  int height = m_nHeight;

  // create or recreate FBO if size changed
  if (!m_guiFbo.IsValid() || m_guiFboWidth != width || m_guiFboHeight != height)
  {
    m_guiFbo.Cleanup();

    if (!m_guiFbo.Initialize())
    {
      CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to initialize GUI FBO");
      return false;
    }

    // half float: the composite divides the premultiplied colour by alpha, and 8 bits keep only
    // a few levels of a dark colour at low alpha (a dark fade bands). A native 4K GUI is dithered
    // into 8 bits instead: twice the bytes halves its frame rate over HDR (G12B and S6, 12-21)
    const bool halfFloat = width * height <= 1920 * 1080;
    m_guiFboHalfFloat = halfFloat && m_guiFbo.CreateAndBindToTexture(GL_TEXTURE_2D, width, height,
                                                                     GL_RGBA16F, GL_HALF_FLOAT);
    if (!m_guiFboHalfFloat)
    {
      if (halfFloat)
        CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: no half-float GUI FBO {}x{}: 8-bit",
                  width, height);
      if (!m_guiFbo.CreateAndBindToTexture(GL_TEXTURE_2D, width, height, GL_RGBA))
      {
        CLog::Log(LOGERROR,
                  "CWinSystemAmlogicGLESContext: failed to create GUI FBO texture {}x{}", width,
                  height);
        m_guiFbo.Cleanup();
        return false;
      }
    }

    if (GetEnabledFrontToBackRendering() && !m_guiFbo.AttachDepthBuffer(width, height))
    {
      CLog::Log(LOGERROR,
                "CWinSystemAmlogicGLESContext: failed to attach depth buffer to GUI FBO {}x{}",
                width, height);
      m_guiFbo.Cleanup();
      return false;
    }

    m_guiFboWidth = width;
    m_guiFboHeight = height;
    m_guiFboClean = false; // fresh FBO is undefined, force a clear
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext: created GUI FBO {}x{} ({})", width,
              height, m_guiFboHalfFloat ? "half float" : "8-bit, dithered");
  }

  // GUI render skipped this frame: leave the FBO bind/clear out. The prior
  // sRGB GUI content is implicitly preserved and the cached composited OSD
  // front buffer keeps being scanned out (PresentRender skips the swap).
  if (!guiWillRender)
    return true;

  // Pick up a live guipeakluminance change so GUI brightness can be dialled in
  // while a disc is playing, rather than only at the next stream start. One
  // settings read per composited frame - cheaper than the per-primitive path,
  // which already reads it on every shader enable (CGLESShader::OnEnabled) - and
  // the LUT is rebuilt only when the value actually moves.
  if (m_compositeShader)
  {
    const float peakCode = GetGuiSdrPeakLuminance();
    DISPLAYSTATE::ShadowMainPeak(peakCode);
    const float peak(CGuiCompositeShaderGLES::PeakFromPQCode(peakCode));
    if (peak != m_guiCompositePeak)
    {
      m_compositeShader->SetSdrPeak(peak);
      if (!m_compositeShader->CreateLUTs(m_guiCompositeTransfer))
      {
        // CreateLUTs commits only on success, so the previous LUTs are still
        // live and the GUI keeps rendering correctly at the old reference white.
        // Put the shader's peak back in step with them, but still record the
        // requested value so a failed rebuild is not retried on every frame.
        CLog::Log(LOGWARNING, "CWinSystemAmlogicGLESContext: GUI peak luminance change "
                              "rejected, keeping the previous reference white");
        m_compositeShader->SetSdrPeak(m_guiCompositePeak);
      }
      m_guiCompositePeak = peak;
    }
  }

  if (!m_guiFbo.BeginRender())
    return false;
  CGLESShader::s_dither = m_guiFboHalfFloat ? 0.0f : 1.0f;

  // Clear only when the FBO holds stale content; idle frames are already clean.
  if (!m_guiFboClean)
  {
    // a split GUI leaves the scissor on one eye; the FBO spans both
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    m_guiFboClean = true;
  }

  return true;
}

bool CWinSystemAmlogicGLESContext::BeginHdrOverlayRender()
{
  // route B: m_hdrFbo is made here only, never on the GT route or route C (the plane shows them)
  if (!m_guiCompositing)
    return false;

  const int width = m_nWidth;
  const int height = m_nHeight;
  if (!m_hdrFbo.IsValid() || m_hdrFboWidth != width || m_hdrFboHeight != height)
  {
    m_hdrFbo.Cleanup();
    // half float, as the GUI FBO: the composite divides by alpha
    if (!m_hdrFbo.Initialize() ||
        (!m_hdrFbo.CreateAndBindToTexture(GL_TEXTURE_2D, width, height, GL_RGBA16F,
                                          GL_HALF_FLOAT) &&
         !m_hdrFbo.CreateAndBindToTexture(GL_TEXTURE_2D, width, height, GL_RGBA)))
    {
      CLog::Log(LOGERROR,
                "CWinSystemAmlogicGLESContext: failed to create HDR overlay FBO {}x{}, "
                "drawing HDR overlays onto the back buffer",
                width, height);
      m_hdrFbo.Cleanup();
      m_hdrFboWidth = 0;
      m_hdrFboHeight = 0;
      m_hdrFboHasContent = false;
      m_hdrFboUnavailable = true;
      return false;
    }
    m_hdrFboWidth = width;
    m_hdrFboHeight = height;
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext: created HDR overlay FBO {}x{}", width,
              height);
  }

  if (!m_hdrFbo.BeginRender())
  {
    m_hdrFboUnavailable = true;
    return false;
  }
  m_hdrFboUnavailable = false;

  // the scissor box still holds whatever the previous frame's GUI left
  glDisable(GL_SCISSOR_TEST);
  glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glEnable(GL_SCISSOR_TEST);
  return true;
}

void CWinSystemAmlogicGLESContext::EndHdrOverlayRender(bool drawn)
{
  // drawn == true only ever follows a successful BeginHdrOverlayRender
  if (drawn)
    m_hdrFbo.EndRender();
  m_hdrFboHasContent = drawn && m_hdrFbo.IsValid();
}

void CWinSystemAmlogicGLESContext::EndGuiComposite()
{
  CGLESShader::s_dither = 0.0f;
  if (m_guiWillRender)
    m_guiFbo.EndRender();
}

// CompositeGui is the last GL operation in the frame (called just before the
// swap). GL state other than the viewport and scissor box is not restored; the
// next frame sets its own.
void CWinSystemAmlogicGLESContext::CompositeGui()
{
  if (!m_guiFbo.IsValid() || !m_guiFbo.IsBound() || !m_compositeShader)
    return;

  // m_guiFboClean tracks whether the FBO is empty AND the cached OSD front
  // buffer is valid; only update it when the GUI actually rendered this frame.
  if (m_guiWillRender)
  {
    const bool guiEmpty = (GetGUIElementCount() == 0);
    m_guiFboClean = guiEmpty;
    if (guiEmpty)
      return;
  }
  else if (m_guiFboClean)
  {
    return;
  }

  // GUI didn't re-render: the cached composited PQ frame is still in the OSD
  // plane front buffer. Skip the shader pass entirely; PresentRender skips the
  // swap (hasRendered==false) and the display HW keeps scanning it out while
  // the amvideo plane updates independently.
  if (!m_guiWillRender)
    return;

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, m_guiFbo.Texture());

  glEnable(GL_BLEND);

  // The OSD plane is alpha-composited over the amvideo plane by the VPP. The
  // default blend also multiplies the stored alpha (leaving src.a^2); the
  // hardware composite then reads that squared alpha and translucent GUI
  // pixels render at the wrong opacity. Composite the stored alpha "over"
  // (src.a + dst.a * (1 - src.a)) instead: the back buffer is cleared to 0, so
  // this is exactly src.a except under HDR overlays already drawn by the video
  // pass, which keep their coverage.
  glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

  // orthographic projection (screen coords, Y-down)
  float w = static_cast<float>(m_guiFboWidth);
  float h = static_cast<float>(m_guiFboHeight);

  GLfloat proj[16] = {2.0f / w, 0, 0, 0, 0, -2.0f / h, 0, 0, 0, 0, -1, 0, -1.0f, 1.0f, 0, 1};

  // a split GUI leaves the viewport on one eye; the FBO spans both
  CRect viewPort;
  GetViewPort(viewPort);
  SetViewPort(CRect(0.0f, 0.0f, w, h));

  m_compositeShader->SetProjection(proj);
  m_compositeShader->SetHdrTexture(m_hdrFboHasContent ? m_hdrFbo.Texture() : 0);
  m_compositeShader->Enable();

  GLint posLoc = m_compositeShader->GetPosLoc();
  GLint texLoc = m_compositeShader->GetTexLoc();

  GLfloat vert[4][2] = {{0, 0}, {w, 0}, {w, h}, {0, h}};
  GLfloat tex[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
  GLubyte idx[4] = {0, 1, 3, 2};

  glVertexAttribPointer(posLoc, 2, GL_FLOAT, GL_FALSE, 0, vert);
  glVertexAttribPointer(texLoc, 2, GL_FLOAT, GL_FALSE, 0, tex);
  glEnableVertexAttribArray(posLoc);
  glEnableVertexAttribArray(texLoc);

  glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_BYTE, idx);

  glDisableVertexAttribArray(posLoc);
  glDisableVertexAttribArray(texLoc);

  m_compositeShader->Disable();
  SetViewPort(viewPort);
}

EGLDisplay CWinSystemAmlogicGLESContext::GetEGLDisplay() const
{
  return m_pGLContext->GetEGLDisplay();
}

EGLSurface CWinSystemAmlogicGLESContext::GetEGLSurface() const
{
  return m_pGLContext->GetEGLSurface();
}

EGLContext CWinSystemAmlogicGLESContext::GetEGLContext() const
{
  return m_pGLContext->GetEGLContext();
}

EGLConfig  CWinSystemAmlogicGLESContext::GetEGLConfig() const
{
  return m_pGLContext->GetEGLConfig();
}

std::unique_ptr<CVideoSync> CWinSystemAmlogicGLESContext::GetVideoSync(CVideoReferenceClock *clock)
{
  // the timeline clock, once the timekeeper has published (before its first
  // vblank the board is empty, and the kernel's vblanks are the source)
  int64_t tl[PRESENTATION::TL_COUNT];
  if (PRESENTATION::TimelineClockActive() && PRESENTATION::TimelineBoard().Read(tl))
    return std::make_unique<CVideoSyncTimeline>(clock);
  return std::make_unique<CVideoSyncAML>(clock);
}

bool CWinSystemAmlogicGLESContext::SupportsStereo(const RenderStereoMode mode) const
{
  const std::string videoStereoMode{CServiceBroker::GetDataCacheCore().GetVideoStereoMode()};

  if (m_amlDisplay->aml_display_support_3d() &&
      mode == RenderStereoMode::HARDWAREBASED &&
      (videoStereoMode.empty() || videoStereoMode == "mono" || videoStereoMode == "block_lr" ||
       videoStereoMode == "block_rl")) {
    // yes, we support hardware based MVC decoding
    return true;
  }

  if (m_amlDisplay->aml_display_support_3d() && mode == RenderStereoMode::HARDWAREBASED &&
      aml_support_h264mvc())
  {
    CDataCacheCore& dataCache{CServiceBroker::GetDataCacheCore()};
    CDisplaySettings& displaySettings{CDisplaySettings::GetInstance()};
    const std::shared_ptr<CSettings> settings{
        CServiceBroker::GetSettingsComponent()->GetSettings()};
    const std::vector<CVariant> whitelist{
        settings->GetList(CSettings::SETTING_VIDEOSCREEN_WHITELIST)};
    const int desktopWidth{
        displaySettings.GetResolutionInfo(displaySettings.GetCurrentResolution()).iScreenWidth};
    const float fps{dataCache.GetVideoFps()};

    if (aml_full_stereo_eye_height(videoStereoMode, dataCache.GetVideoWidth(),
                                   dataCache.GetVideoHeight()) == 1080 &&
        settings->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) !=
            ADJUST_REFRESHRATE_OFF)
    {
      for (size_t i = RES_DESKTOP; i < displaySettings.ResolutionInfoSize(); ++i)
      {
        const RESOLUTION_INFO& info{displaySettings.GetResolutionInfo(static_cast<RESOLUTION>(i))};
        const std::string resString{displaySettings.GetStringFromRes(static_cast<RESOLUTION>(i))};
        const bool listed{
            whitelist.empty()
                ? info.iScreenWidth >= desktopWidth
                : std::any_of(whitelist.begin(), whitelist.end(),
                              [&resString](const CVariant& entry)
                              { return entry.asString() == resString; })};

        if (listed && (info.dwFlags & D3DPRESENTFLAG_MODE3DFP) &&
            (info.dwFlags & D3DPRESENTFLAG_PROGRESSIVE) && info.iScreenHeight == 1080 &&
            MathUtils::FloatEquals(info.fRefreshRate, fps, 0.01f))
          return true;
      }
    }
  }

  if (mode == RenderStereoMode::SPLIT_VERTICAL &&
      (videoStereoMode == "block_lr" || videoStereoMode == "block_rl"))
    return false;

  return CRenderSystemGLES::SupportsStereo(mode);
}
