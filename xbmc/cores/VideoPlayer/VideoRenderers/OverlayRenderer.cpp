/*
 *      Initial code sponsored by: Voddler Inc (voddler.com)
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "OverlayRenderer.h"

#include "OverlayRendererUtil.h"
#include "ServiceBroker.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlay.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayImage.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayLibass.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlaySpu.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayStereoUtils.h"
#include "cores/VideoPlayer/DVDSubtitles/DVDSubtitlesLibass.h"
#include "cores/VideoPlayer/DVDOverlayContainer.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/SubtitlesSettings.h"
#include "utils/TimeUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"
#include "windowing/amlogic/SettingsMirror.h"
#if defined(HAS_LIBAMCODEC)
#include "windowing/amlogic/GraphicsTick.h"
#include "windowing/amlogic/ThreadRole.h"
#else
#define MAINCOUPLING(what) static_cast<void>(0)
#define MAINCOUPLING_ACCESSOR(what) static_cast<void>(0)
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

using namespace KODI;
using namespace OVERLAY;

COverlay::COverlay()
{
  m_x = 0.0f;
  m_y = 0.0f;
  m_width = 0.0f;
  m_height = 0.0f;
  m_type = TYPE_NONE;
  m_align = ALIGN_SCREEN;
  m_pos = POSITION_RELATIVE;
}

COverlay::~COverlay() = default;

void OVERLAY::MarkDirty()
{
  CServiceBroker::GetGUI()->GetWindowManager().MarkDirty();
}

unsigned int CRenderer::m_textureid = 1;

CRenderer::CRenderer()
{
  CServiceBroker::GetSettingsComponent()->GetSubtitlesSettings()->RegisterObserver(this);
}

CRenderer::~CRenderer()
{
  CServiceBroker::GetSettingsComponent()->GetSubtitlesSettings()->UnregisterObserver(this);
  Flush();
}

void CRenderer::AddOverlay(std::shared_ptr<CDVDOverlay> o, double pts, int index, int depth)
{
  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);

  SElement   e;
  e.pts = pts;
  e.depth = depth;
  e.overlay_dvd = std::move(o);
  m_buffers[index].push_back(e);
}

void CRenderer::Release(std::vector<SElement>& list)
{
  list.clear();
}

std::vector<CRenderer::SElement>* CRenderer::BufferFor(int idx)
{
  if (idx < 0 || idx >= NUM_BUFFERS || m_timedOnPlane)
    return nullptr;
  return m_framed ? &m_frameList : &m_buffers[idx];
}

const std::vector<CRenderer::SElement>* CRenderer::BufferFor(int idx) const
{
  if (idx < 0 || idx >= NUM_BUFFERS || m_timedOnPlane)
    return nullptr;
  return m_framed ? &m_frameList : &m_buffers[idx];
}

void CRenderer::UnInit()
{
  if (m_saveSubtitlePosition)
  {
    m_saveSubtitlePosition = false;
    CDisplaySettings::GetInstance().UpdateCalibrations();
    CServiceBroker::GetSettingsComponent()->GetSettings()->Save();
  }

  Flush();
}

void CRenderer::Flush()
{
  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);

  for(std::vector<SElement>& buffer : m_buffers)
    Release(buffer);
  Release(m_frameList);
  m_frameSerial = 0;
  Release(m_presentLatest);
  m_presentLatestGroup.reset();

  ReleaseCache();
  Reset();
}

void CRenderer::Reset()
{
  m_subtitlePosition = 0;
  m_subtitlePosResInfo = -1;
}

void CRenderer::Release(int idx)
{
  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);
  Release(m_buffers[idx]);
}

void CRenderer::ReleaseCache()
{
  m_textureCache.clear();
  m_assLast.clear();
  m_textureid++;
}

// A texture bakes in its conversion: a PQ-authored overlay converted to sRGB
// for an SDR destination is wrong once the destination is PQ, and the reverse;
// so is one converted PQ -> HLG for an HLG composite.
// The regime changes when a renderer configures (e.g. a disc screen shown with
// no playlist, then its first video engaging the HDR composite); a static menu
// is never re-posted, so its stale texture would stay until the next change.
// The brightness of subtitle pictures is baked in too.
void CRenderer::ReleaseCacheOnRegimeChange()
{
  const int pqDestination = ShouldConvertPQPaletteToSRGB(true)  ? 0
                            : ShouldConvertPQPaletteToHLG(true) ? 2
                                                                : 1;
  const bool ownWhite = SubtitlesHaveOwnWhite();
  if (pqDestination != m_cachePqDestination || m_pictureLook.light != m_cacheLight ||
      ownWhite != m_cacheOwnWhite || (ownWhite && m_pictureLook.peak != m_cachePeak))
  {
    if (m_cachePqDestination != -1)
      ReleaseCache();
    m_cachePqDestination = pqDestination;
    m_cacheLight = m_pictureLook.light;
    m_cacheOwnWhite = ownWhite;
    m_cachePeak = m_pictureLook.peak;
  }
}

void CRenderer::ReleaseUnused()
{
  for (auto it = m_textureCache.begin(); it != m_textureCache.end(); )
  {
    bool found = false;
    for (auto& buffer : m_buffers)
    {
      for (auto& dvdoverlay : buffer)
      {
        if (dvdoverlay.overlay_dvd && dvdoverlay.overlay_dvd->m_textureid == it->first)
        {
          found = true;
          break;
        }
      }
      if (found)
        break;
    }
    for (auto& dvdoverlay : m_frameList)
    {
      if (found)
        break;
      if (dvdoverlay.overlay_dvd && dvdoverlay.overlay_dvd->m_textureid == it->first)
        found = true;
    }
    for (auto& dvdoverlay : m_presentLatest)
    {
      if (found)
        break;
      if (dvdoverlay.overlay_dvd && dvdoverlay.overlay_dvd->m_textureid == it->first)
        found = true;
    }
    if (!found)
    {
      it = m_textureCache.erase(it);
    }
    else
      ++it;
  }
}

void CRenderer::Render(int idx, float depth)
{
  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);
  ReleaseCacheOnRegimeChange();

  // during HDR composite the m_isHDROverlay overlays render via
  // RenderHDROverlays instead
  const bool hdrComposite = CServiceBroker::GetWinSystem()->IsHdrComposite();
  MAINCOUPLING("GC GetStereoView");
  const RenderStereoView stereoView =
      CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoView();

  // the presentation-time menu composition goes on top of the buffer's overlays
  // idx < 0: no picture presented yet (a disc screen with no playlist, or the
  // gap before a new video's first frame) - only the presentation-time
  // composition applies
  std::vector<SElement>* const buffer = BufferFor(idx);
  std::vector<SDraw> draws;
  for (std::vector<SElement>* list : {buffer, &m_presentLatest})
  {
    if (!list)
      continue;
    for (SElement& e : *list)
    {
      if (!e.overlay_dvd)
        continue;

      if (hdrComposite && (IsHDRImage(*e.overlay_dvd) || HasOwnWhite(*e.overlay_dvd)))
        continue;

      std::shared_ptr<COverlay> o = Convert(e);
      if (!o)
        continue;

      if (!KODI::VIDEO::SUBTITLES::ShouldRenderStereoOverlay(e.overlay_dvd->m_stereoView,
                                                             stereoView, m_stereomode))
        continue;

      draws.push_back(MakeDraw(e, std::move(o)));
    }
  }
  Render(draws);

  ReleaseUnused();
}

// drawn onto the back buffer right after the video, bypassing the GUI
// FBO's sRGB->HDR conversion
void CRenderer::RenderHDROverlays(int idx, bool imagesOnPlane)
{
  if (!CServiceBroker::GetWinSystem()->IsHdrComposite())
    return;

  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);
  ReleaseCacheOnRegimeChange();

  MAINCOUPLING("GC GetStereoView");
  const RenderStereoView stereoView =
      CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoView();

  // the back buffer depth is not cleared while the GUI composites
  CGraphicContext& gfxContext = CServiceBroker::GetWinSystem()->GetGfxContext();
  MAINCOUPLING("GC GetRenderOrder");
  const RENDER_ORDER renderOrder = gfxContext.GetRenderOrder();
  gfxContext.SetRenderOrder(RENDER_ORDER_ALL_BACK_TO_FRONT);

  // idx < 0: no picture presented yet (a disc screen with no playlist, or the
  // gap before a new video's first frame) - only the presentation-time
  // composition applies
  std::vector<SElement>* const buffer = BufferFor(idx);
  std::vector<SDraw> draws;
  for (std::vector<SElement>* list : {buffer, &m_presentLatest})
  {
    if (!list)
      continue;
    for (SElement& e : *list)
    {
      if (!e.overlay_dvd)
        continue;

      if (imagesOnPlane && IsHDRImage(*e.overlay_dvd))
        continue;

      std::shared_ptr<COverlay> o = Convert(e);
      if (!o || !o->m_isHDROverlay)
        continue;

      if (!KODI::VIDEO::SUBTITLES::ShouldRenderStereoOverlay(e.overlay_dvd->m_stereoView,
                                                             stereoView, m_stereomode))
        continue;

      draws.push_back(MakeDraw(e, std::move(o)));
    }
  }
  Render(draws);

  gfxContext.SetRenderOrder(renderOrder);

  ReleaseUnused();
}

bool CRenderer::IsHDRImage(const CDVDOverlay& o)
{
  return o.IsOverlayType(DVDOVERLAY_TYPE_IMAGE) &&
         static_cast<const CDVDOverlayImage&>(o).m_isHDROverlay;
}

bool CRenderer::SubtitlesHaveOwnWhite() const
{
  // the composite encodes all of the GUI with one white, the GUI's (0: a platform without one)
  const CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
  const float guiPeak = winSystem->GetGuiSdrPeakLuminance();
  return winSystem->IsHdrComposite() && guiPeak > 0.0f && m_pictureLook.peak != guiPeak;
}

bool CRenderer::HasOwnWhite(const CDVDOverlay& o) const
{
  return IsSubtitle(o) && !IsHDRImage(o) && SubtitlesHaveOwnWhite();
}

bool CRenderer::IsSubtitle(const CDVDOverlay& o)
{
  return o.m_isSubtitle || o.IsOverlayType(DVDOVERLAY_TYPE_TEXT) ||
         o.IsOverlayType(DVDOVERLAY_TYPE_SSA);
}

bool CRenderer::HasHDROverlays(int idx, bool imagesOnPlane) const
{
  if (!CServiceBroker::GetWinSystem()->IsHdrComposite())
    return false;

  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);
  const std::vector<SElement>* const buffer = BufferFor(idx);

  for (const std::vector<SElement>* list : {buffer, &m_presentLatest})
  {
    if (!list)
      continue;
    for (const auto& e : *list)
    {
      if (e.overlay_dvd && ((!imagesOnPlane && IsHDRImage(*e.overlay_dvd)) ||
                            HasOwnWhite(*e.overlay_dvd)))
        return true;
    }
  }
  return false;
}

bool CRenderer::CollectHDROverlays(int idx, std::vector<std::shared_ptr<CDVDOverlay>>& images) const
{
  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);
  const std::vector<SElement>* const buffer = BufferFor(idx);

  bool untimed = false;
  for (const std::vector<SElement>* list : {buffer, &m_presentLatest})
  {
    if (!list)
      continue;
    for (const auto& e : *list)
    {
      if (e.overlay_dvd && IsHDRImage(*e.overlay_dvd))
      {
        images.push_back(e.overlay_dvd);
        untimed |= list == &m_presentLatest;
      }
    }
  }
  return !untimed;
}

CRenderer::SDraw CRenderer::MakeDraw(const SElement& e, std::shared_ptr<COverlay> o) const
{
  SDraw draw;
  draw.overlay = std::move(o);
  draw.depth = e.overlay_dvd->IsOverlayType(DVDOVERLAY_TYPE_IMAGE) ? e.depth : 0;
  draw.subtitlePicture = e.overlay_dvd->m_isSubtitle && !e.overlay_dvd->m_isPackedEye;
  draw.overlay->m_sdrPeak = IsSubtitle(*e.overlay_dvd) ? m_pictureLook.peak : 0.0f;
  return draw;
}

void CRenderer::Render(const std::vector<SDraw>& draws)
{
  std::vector<SPictureScale> scales;
  if (m_pictureLook.Moves())
  {
    std::vector<CRect> visible;
    for (const SDraw& draw : draws)
      if (draw.subtitlePicture)
        visible.push_back(draw.overlay->VisiblePart(PlacePicture(*draw.overlay).Rect()));
    scales = AdjustSubtitlePictures(visible, m_rv, m_pictureLook);
  }

  auto scale = scales.cbegin();
  for (const SDraw& draw : draws)
    Render(draw.overlay.get(), draw.depth,
           draw.subtitlePicture && scale != scales.cend() ? &*scale++ : nullptr);
}

SPicturePlacement CRenderer::PlacePicture(const COverlay& o) const
{
  SPictureGeometry picture;
  picture.align =
      o.m_align == COverlay::ALIGN_VIDEO ? PictureAlign::VIDEO : PictureAlign::SCREEN_AR;
  picture.relative = o.m_pos == COverlay::POSITION_RELATIVE;
  picture.x = o.m_x;
  picture.y = o.m_y;
  picture.width = o.m_width;
  picture.height = o.m_height;
  picture.sourceWidth = o.m_source_width;
  picture.sourceHeight = o.m_source_height;
  return OVERLAY::PlacePicture(picture, m_rs, m_rd, m_rv);
}

void CRenderer::Render(COverlay* o, int subtitleDepth, const SPictureScale* scale)
{
  SRenderState state;
  state.x = o->m_x;
  state.y = o->m_y;
  state.width = o->m_width;
  state.height = o->m_height;

  float depthScale = 1.0f;

  if (o->m_align == COverlay::ALIGN_VIDEO || o->m_align == COverlay::ALIGN_SCREEN_AR)
  {
    SPicturePlacement placed = PlacePicture(*o);
    if (scale)
      placed = scale->Apply(placed);
    state.x = placed.x;
    state.y = placed.y;
    state.width = placed.width;
    state.height = placed.height;
    depthScale = placed.depthScale;
  }
  else
  {
    if (o->m_pos == COverlay::POSITION_RELATIVE)
    {
      state.x *= m_rv.Width();
      state.y *= m_rv.Height();
      state.width *= m_rv.Width();
      state.height *= m_rv.Height();
    }

    if (o->m_align == COverlay::ALIGN_SUBTITLE)
    {
      RESOLUTION_INFO resInfo = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();
      state.x += m_rv.x1 + m_rv.Width() * 0.5f;
      state.y += m_rv.y1 + (resInfo.iSubtitles - resInfo.Overscan.top);
    }
    else
    {
      state.x += m_rv.x1;
      state.y += m_rv.y1;
    }
  }

  state.x += GetStereoscopicDepth(static_cast<int>(std::lround(subtitleDepth * depthScale)));

  o->Render(state);
}

bool CRenderer::HasVisibleOverlay(int idx) const
{
  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);

  // A presentation-time menu composition is on screen whenever it holds
  // anything - including a BD-J screen with no playlist, where there is no
  // presented video buffer (idx < 0). Checked first for that reason.
  if (!m_presentLatest.empty())
    return true;

  const std::vector<SElement>* const buffer = BufferFor(idx);
  if (!buffer)
    return false;

  for (const auto& e : *buffer)
  {
    if (!e.overlay_dvd)
      continue;

    const CDVDOverlay& o = *e.overlay_dvd;
    // PGS/DVB and DVD SPU: ProcessOverlays inserts these into m_buffers
    // only at PTS values where the bitmap is on screen, so finding one
    // here means it is visible.
    if (o.IsOverlayType(DVDOVERLAY_TYPE_IMAGE) || o.IsOverlayType(DVDOVERLAY_TYPE_SPU))
      return true;

    // libass (TEXT/SSA): the container stays in m_buffers for the whole
    // video (iPTSStopTime=DVD_NOPTS_VALUE). Visibility means
    // ass_render_frame returned images for the current PTS, cached by
    // PrepareOverlays in e.renderedQuads.
    if (o.IsOverlayType(DVDOVERLAY_TYPE_TEXT) || o.IsOverlayType(DVDOVERLAY_TYPE_SSA))
    {
      if (e.renderedQuads != nullptr)
        return true;
    }
  }
  return false;
}

void CRenderer::SetVideoRect(CRect &source, CRect &dest, CRect &view)
{
  if (m_rv != view) // Screen resolution is changed
  {
    m_rv = view;
    OnViewChange();
  }
  m_rs = source;
  m_rd = dest;
}

void CRenderer::OnViewChange()
{
  m_isSettingsChanged = true;
}

void CRenderer::SetStereoMode(const std::string &stereomode)
{
  m_stereomode = stereomode;
}

void CRenderer::SetSubtitleVerticalPosition(const int value, bool save)
{
  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);
  m_subtitlePosition = value;

  if (save && m_subtitleAlign == SUBTITLES::Align::MANUAL)
  {
    m_subtitlePosResInfo = POSRESINFO_SAVE_CHANGES;
    // We save the value to XML file settings when playback is stopped
    // to avoid saving to disk too many times
    m_saveSubtitlePosition = true;
  }
}

void CRenderer::ResetSubtitlePosition(bool updatePlayer /* = true */)
{
  // In the 'pos' var the vertical margin has been substracted because
  // we need to know the actual text baseline position on screen
  int pos{0};
  m_saveSubtitlePosition = false;
  RESOLUTION_INFO resInfo = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();

  if (m_subtitleAlign == SUBTITLES::Align::MANUAL)
  {
    // The position must be fixed to match the subtitle calibration bar
    m_subtitleVerticalMargin = static_cast<int>(
        static_cast<float>(resInfo.iHeight) / 100 *
        CServiceBroker::GetSettingsComponent()->GetSubtitlesSettings()->GetVerticalMarginPerc());

    m_subtitlePosResInfo = resInfo.iSubtitles;
    pos = resInfo.iSubtitles - m_subtitleVerticalMargin;
  }
  else
  {
    // The position must be relative to the screen frame
    m_subtitleVerticalMargin = static_cast<int>(
        static_cast<float>(m_rv.Height()) / 100 *
        CServiceBroker::GetSettingsComponent()->GetSubtitlesSettings()->GetVerticalMarginPerc());

    m_subtitlePosResInfo = static_cast<int>(m_rv.Height());
    pos = static_cast<int>(m_rv.Height()) - m_subtitleVerticalMargin + resInfo.Overscan.top;
  }

  if (!updatePlayer)
  {
    m_subtitlePosition = pos;
    return;
  }

  // Update player value (and callback to CRenderer::SetSubtitleVerticalPosition)
  auto& components = CServiceBroker::GetAppComponents();
  const auto appPlayer = components.GetComponent<CApplicationPlayer>();
  appPlayer->SetSubtitleVerticalPosition(pos, false);
}

void CRenderer::CreateSubtitlesStyle()
{
  m_overlayStyle = std::make_shared<SUBTITLES::STYLE::style>();
  const auto settings{CServiceBroker::GetSettingsComponent()->GetSubtitlesSettings()};

  m_overlayStyle->fontName = settings->GetFontName();
  m_overlayStyle->fontSize = static_cast<double>(settings->GetFontSize());

  SUBTITLES::FontStyle fontStyle = settings->GetFontStyle();
  if (fontStyle == SUBTITLES::FontStyle::BOLD_ITALIC)
    m_overlayStyle->fontStyle = SUBTITLES::STYLE::FontStyle::BOLD_ITALIC;
  else if (fontStyle == SUBTITLES::FontStyle::BOLD)
    m_overlayStyle->fontStyle = SUBTITLES::STYLE::FontStyle::BOLD;
  else if (fontStyle == SUBTITLES::FontStyle::ITALIC)
    m_overlayStyle->fontStyle = SUBTITLES::STYLE::FontStyle::ITALIC;

  m_overlayStyle->fontColor = settings->GetFontColor();
  m_overlayStyle->fontBorderSize = settings->GetBorderSize();
  m_overlayStyle->fontBorderColor = settings->GetBorderColor();
  m_overlayStyle->fontOpacity = settings->GetFontOpacity();

  SUBTITLES::BackgroundType backgroundType = settings->GetBackgroundType();
  if (backgroundType == SUBTITLES::BackgroundType::NONE)
    m_overlayStyle->borderStyle = SUBTITLES::STYLE::BorderType::OUTLINE_NO_SHADOW;
  else if (backgroundType == SUBTITLES::BackgroundType::SHADOW)
    m_overlayStyle->borderStyle = SUBTITLES::STYLE::BorderType::OUTLINE;
  else if (backgroundType == SUBTITLES::BackgroundType::BOX)
    m_overlayStyle->borderStyle = SUBTITLES::STYLE::BorderType::BOX;
  else if (backgroundType == SUBTITLES::BackgroundType::SQUAREBOX)
    m_overlayStyle->borderStyle = SUBTITLES::STYLE::BorderType::SQUARE_BOX;

  m_overlayStyle->backgroundColor = settings->GetBackgroundColor();
  m_overlayStyle->backgroundOpacity = settings->GetBackgroundOpacity();

  m_overlayStyle->shadowColor = settings->GetShadowColor();
  m_overlayStyle->shadowOpacity = settings->GetShadowOpacity();
  m_overlayStyle->shadowSize = settings->GetShadowSize();

  SUBTITLES::Align subAlign = settings->GetAlignment();
  if (subAlign == SUBTITLES::Align::TOP_INSIDE || subAlign == SUBTITLES::Align::TOP_OUTSIDE)
    m_overlayStyle->alignment = SUBTITLES::STYLE::FontAlign::TOP_CENTER;
  else
    m_overlayStyle->alignment = SUBTITLES::STYLE::FontAlign::SUB_CENTER;

  m_overlayStyle->assOverrideFont = settings->IsOverrideFonts();

  SUBTITLES::OverrideStyles overrideStyles = settings->GetOverrideStyles();
  if (overrideStyles == SUBTITLES::OverrideStyles::POSITIONS)
    m_overlayStyle->assOverrideStyles = SUBTITLES::STYLE::OverrideStyles::POSITIONS;
  else if (overrideStyles == SUBTITLES::OverrideStyles::STYLES)
    m_overlayStyle->assOverrideStyles = SUBTITLES::STYLE::OverrideStyles::STYLES;
  else if (overrideStyles == SUBTITLES::OverrideStyles::STYLES_POSITIONS)
    m_overlayStyle->assOverrideStyles = SUBTITLES::STYLE::OverrideStyles::STYLES_POSITIONS;
  else
    m_overlayStyle->assOverrideStyles = SUBTITLES::STYLE::OverrideStyles::DISABLED;

  // Changing vertical margin while in playback causes side effects when you
  // rewind the video, displaying the previous text position (test Libass 15.2)
  // for now vertical margin setting will be disabled during playback
  m_overlayStyle->marginVertical =
      static_cast<int>(SUBTITLES::STYLE::VIEWPORT_HEIGHT / 100 *
                       static_cast<double>(settings->GetVerticalMarginPerc()));

  m_overlayStyle->blur = settings->GetBlurSize();
  m_overlayStyle->lineSpacing = settings->GetLineSpacing();
}

namespace
{
std::mutex s_layoutMutex;
SSubtitleLayout s_layout;
} // namespace

void OVERLAY::ResetPublishedSubtitleLayout()
{
  // known without main: the file's first picture subtitle is not drawn otherwise first
  const auto& mirror = OUTPUT::CSettingsMirror::Get();
  SPictureLook look;
  look.scale = mirror.GetInt(CSettings::SETTING_SUBTITLES_PICTURESIZE) / 100.0f;
  look.up = mirror.GetInt(CSettings::SETTING_SUBTITLES_PICTUREPOSITION) / 100.0f;
  look.light = mirror.GetInt(CSettings::SETTING_SUBTITLES_PICTUREBRIGHTNESS) / 100.0f;
  look.peak = SUBTITLES::CSubtitlesSettings::PeakLuminanceCode(
      mirror.GetInt(CSettings::SETTING_SUBTITLES_PEAKLUMINANCE));
  std::unique_lock lock(s_layoutMutex);
  const uint64_t gen = s_layout.gen;
  s_layout = SSubtitleLayout();
  s_layout.pictureLook = look;
  s_layout.gen = gen + 1;
}

SSubtitleLayout OVERLAY::PublishedSubtitleLayout()
{
  // GT-D14: main's layout, read by G for libass (the named I1 exception: a file's first libass
  // line waits for main's first publish, one main pass); the lock is the publish's alone
  MAINCOUPLING_ACCESSOR("subtitle layout (main's publish, I1 exception)");
  std::unique_lock lock(s_layoutMutex);
  return s_layout;
}

SUBTITLES::STYLE::renderOpts OVERLAY::LibassRenderOpts(const SSubtitleLayout& layout,
                                                       CDVDOverlayLibass& ovAss,
                                                       const CRect& rs,
                                                       const CRect& rd,
                                                       const CRect& rv)
{
  // rOpts setup moved from CRenderer::ConvertLibass; duplicated in CDebugRenderer::CRenderer::Render.
  SUBTITLES::STYLE::renderOpts rOpts;

  // Three rects: source (subtitle canvas), video (playing size), frame
  // (render target; may exceed video to include letterbox bars so libass
  // can place subtitles in them).
  rOpts.sourceWidth = rs.Width();
  rOpts.sourceHeight = rs.Height();
  rOpts.videoWidth = rd.Width();
  rOpts.videoHeight = rd.Height();
  rOpts.frameWidth = rv.Width();
  rOpts.frameHeight = rv.Height();

  rOpts.m_par = layout.pixelRatio;

  // rOpts.position and margins (set to style) can invalidate the text
  // positions to subtitles type that make use of margins to position text on
  // the screen (e.g. ASS/WebVTT) then we allow to set them when position
  // override setting is enabled only
  if (ovAss.IsForcedMargins())
  {
    rOpts.marginsMode = SUBTITLES::STYLE::MarginsMode::DISABLED;
  }
  else if (layout.align == SUBTITLES::Align::MANUAL)
  {
    // When vertical margins are used Libass apply a displacement in percentage
    // of the height available to line position, this displacement causes
    // problems with subtitle calibration bar on Video Calibration window,
    // so when you moving the subtitle bar of the GUI the text will no longer
    // match the bar, this calculation compensates for the displacement.
    // Note also that the displacement compensation will cause a different
    // default position of the text, different from the other alignment positions
    double posPx = static_cast<double>(layout.position - layout.overscanTop);

    double frameHeight = static_cast<double>(rOpts.frameHeight);

    if (layout.stereomode == "top_bottom" || layout.stereomode == "bottom_top")
    {
      // only half-ou video, ou video don't need to correct frame height
      if (rOpts.sourceWidth / rOpts.sourceHeight > 1.2f)
        frameHeight *= 2.0;
    }

    int assPlayResY = ovAss.GetLibassHandler()->GetPlayResY();
    double assVertMargin = static_cast<double>(layout.style->marginVertical) *
                           (static_cast<double>(assPlayResY) / 720);
    double vertMarginScaled = assVertMargin / assPlayResY * frameHeight;
    double pos = posPx / (frameHeight - vertMarginScaled);
    rOpts.position = 100 - pos * 100;
  }
  else if (layout.align == SUBTITLES::Align::BOTTOM_OUTSIDE)
  {
    // To keep consistent the position of text as other alignment positions
    // we avoid apply the displacement compensation
    double posPx =
        static_cast<double>(layout.position + layout.verticalMargin - layout.overscanTop);
    rOpts.position = 100 - posPx / static_cast<double>(rOpts.frameHeight) * 100;
  }
  else if (layout.align == SUBTITLES::Align::BOTTOM_INSIDE ||
           layout.align == SUBTITLES::Align::TOP_INSIDE)
  {
    rOpts.marginsMode = SUBTITLES::STYLE::MarginsMode::INSIDE_VIDEO;
  }

  // Set the horizontal text alignment (currently used to improve readability on CC subtitles only)
  // This setting influence style->alignment property
  if (ovAss.IsTextAlignEnabled())
  {
    if (layout.horizontalAlign == SUBTITLES::HorizontalAlign::LEFT)
      rOpts.horizontalAlignment = SUBTITLES::STYLE::HorizontalAlign::LEFT;
    else if (layout.horizontalAlign == SUBTITLES::HorizontalAlign::RIGHT)
      rOpts.horizontalAlignment = SUBTITLES::STYLE::HorizontalAlign::RIGHT;
    else
      rOpts.horizontalAlignment = SUBTITLES::STYLE::HorizontalAlign::CENTER;
  }
  return rOpts;
}

SSubtitleLayout CRenderer::Layout(const SubtitleResolution& resolution) const
{
  SSubtitleLayout layout;
  layout.style = m_overlayStyle;
  layout.align = m_subtitleAlign;
  layout.horizontalAlign = m_subtitleHorizontalAlign;
  layout.position = m_subtitlePosition;
  layout.verticalMargin = m_subtitleVerticalMargin;
  layout.pixelRatio = resolution.pixelRatio;
  layout.overscanTop = resolution.overscanTop;
  layout.stereomode = m_stereomode;
  layout.pictureLook = m_pictureLook;
  return layout;
}

void CRenderer::PublishLayout(const SubtitleResolution& resolution)
{
  SSubtitleLayout layout = Layout(resolution);
  std::unique_lock lock(s_layoutMutex);
  const SSubtitleLayout& last = s_layout;
  if (last.gen != 0 && layout.style == last.style && layout.align == last.align &&
      layout.horizontalAlign == last.horizontalAlign && layout.position == last.position &&
      layout.verticalMargin == last.verticalMargin && layout.pixelRatio == last.pixelRatio &&
      layout.overscanTop == last.overscanTop && layout.stereomode == last.stereomode &&
      layout.pictureLook == last.pictureLook)
    return;
  layout.gen = last.gen + 1;
  s_layout = std::move(layout);
}

void CRenderer::SetTimedOnPlane(bool onPlane)
{
  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);
  if (onPlane == m_timedOnPlane)
    return;
  m_timedOnPlane = onPlane;
  // whichever side draws next starts from the frame's own list; libass reports its changes
  // against the last render, which G may have made
  Release(m_frameList);
  m_frameSerial = 0;
  m_prevImageSpuCount = 0;
  m_prevHadLibassImages = false;
  ReleaseCache();
  // review rA M3: a subtitle main drew leaves the GUI plane, or one main takes back is drawn
  MarkDirty();
}

bool CRenderer::AllOnPlane() const
{
  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);
  return m_timedOnPlane && m_untimedOnPlane;
}

void CRenderer::PrepareOverlays(int idx,
                                unsigned int segmentGen,
                                const FrameOverlays* frame,
                                uint64_t serial)
{
  // Query the container BEFORE taking m_section. This ordering is LOAD-BEARING:
  // ProcessOverlays holds the container lock then takes m_section (via AddOverlay),
  // so taking them in the reverse order here would deadlock (ABBA). We take the
  // container lock (inside HasDrawableOverlay), release it, and only then take
  // m_section - the two are never co-held on this thread. Do NOT move this query
  // below the m_section lock.
  const bool containerEmpty = m_pOverlayContainer && !m_pOverlayContainer->HasDrawableOverlay();

  // 5.G2 GT-5: while G holds the container's hook, the untimed composition, its page gate (G
  // calls NotePresentedSegment at C's Released) and its keep-alive are G's; read here, on main,
  // in every path (also with no picture), so main takes them back at G's route end
  bool untimedOnPlane = false;
#if defined(HAS_LIBAMCODEC)
  untimedOnPlane = GRAPHICSTICK::UntimedHook();
#endif

  // A menu page waiting for its segment's first picture (6.1) becomes current
  // on this picture if it is of that segment. Same ordering rule.
  if (m_pOverlayContainer && segmentGen != 0 && !untimedOnPlane)
    m_pOverlayContainer->NotePresentedSegment(segmentGen);

  // Same ordering rule: the presentation-time menu composition is fetched from
  // the container before m_section is taken.
  std::shared_ptr<CDVDOverlay> presentLatest =
      m_pOverlayContainer && !untimedOnPlane ? m_pOverlayContainer->GetPresentLatestOverlay()
                                             : nullptr;

  // Keep-alive expiry, as CVideoPlayerVideo::ProcessOverlays applies it to
  // overlays on the video timeline: a composition the Xlet kept alive by
  // continuous re-posts is dropped ~1s after the re-posts stop (BD-J sends no
  // clear event). Suspended while paused, when the repaint loop may pause too.
  if (presentLatest && presentLatest->m_keepAliveTick != 0 &&
      !CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>()->IsPausedPlayback())
  {
    constexpr int64_t KEEPALIVE_TTL_MS = 1000;
    if (CurrentHostCounter() - presentLatest->m_keepAliveTick >
        CurrentHostFrequency() * KEEPALIVE_TTL_MS / 1000)
      presentLatest.reset();
  }

  MAINCOUPLING_ACCESSOR("overlay m_section");
  std::unique_lock lock(m_section);
  if (m_testStallMs.load(std::memory_order_relaxed) > 0)
    std::this_thread::sleep_for(std::chrono::milliseconds(m_testStallMs.exchange(0)));
  if (untimedOnPlane != m_untimedOnPlane)
  {
    m_untimedOnPlane = untimedOnPlane;
    // the change test below repaints: main's copy leaves the GUI plane, or main draws it again
    m_presentLatestGroup.reset();
    Release(m_presentLatest);
    // with both on the plane main's Render (which prunes the cache) no longer runs: menu pages
    // converted before this pass would hold their textures for the route session
    if (m_untimedOnPlane && m_timedOnPlane)
      ReleaseCache();
    MarkDirty();
  }
  // GT-4: the timed lists are G's; main keeps the untimed composition and the layout
  const bool hasBuffer = idx >= 0 && idx < NUM_BUFFERS && !m_timedOnPlane;

  const bool framed = hasBuffer && frame;
  if (framed != m_framed && !m_timedOnPlane)
  {
    m_framed = framed;
    CLog::Log(LOGINFO, "VCONFIGURE overlays travel with the frame: {}", framed ? "on" : "off");
  }
  if (!framed)
  {
    Release(m_frameList);
    m_frameSerial = 0;
  }
  else if (serial != m_frameSerial)
  {
    m_frameSerial = serial;
    Release(m_frameList);
    for (const SFrameOverlay& o : *frame)
    {
      SElement e;
      e.pts = o.pts;
      e.depth = o.depth;
      e.overlay_dvd = o.overlay;
      m_frameList.push_back(e);
    }
  }

  // The container holds no drawable overlay (menu closed / all subtitles ended),
  // but this buffer was never refreshed because no new picture arrived (a stall:
  // menu->playback black gap, or stop). Drop the now-stale image/SPU entries so
  // the count-change check below repaints the emptied plane. Only fires on a
  // genuinely empty container - navigation always leaves a non-empty composition,
  // so it can never clear a live menu. Only image/SPU are removed, so a libass
  // (TEXT/SSA) overlay is left untouched.
  if (containerEmpty && hasBuffer)
  {
    std::vector<SElement>& buf = *BufferFor(idx);
    buf.erase(std::remove_if(buf.begin(), buf.end(),
                             [](const SElement& e) {
                               return e.overlay_dvd &&
                                      (e.overlay_dvd->IsOverlayType(DVDOVERLAY_TYPE_IMAGE) ||
                                       e.overlay_dvd->IsOverlayType(DVDOVERLAY_TYPE_SPU));
                             }),
              buf.end());
  }

  bool doMarkDirty = false;

  // a new composition was posted (or the menu went away): show it this frame
  if (presentLatest != m_presentLatestGroup)
  {
    m_presentLatestGroup = presentLatest;
    Release(m_presentLatest);
    if (presentLatest && presentLatest->IsOverlayType(DVDOVERLAY_TYPE_GROUP))
    {
      for (const auto& o : static_cast<CDVDOverlayGroup&>(*presentLatest).m_overlays)
      {
        SElement e;
        e.overlay_dvd = o;
        m_presentLatest.push_back(e);
      }
    }
    doMarkDirty = true;
  }

  if (m_timedOnPlane)
  {
    if (doMarkDirty)
      MarkDirty();
    SubtitleResolution resolution;
    UpdateSubtitleStyleAndPosition(resolution);
    PublishLayout(resolution);
    return;
  }

  // no picture presented yet: the presentation-time composition is all there is
  if (!hasBuffer)
  {
    if (doMarkDirty)
      MarkDirty();
    return;
  }

  SubtitleResolution resolution;
  UpdateSubtitleStyleAndPosition(resolution);
  const SSubtitleLayout layout = Layout(resolution);

  // never drawn by the GUI there, so m_textureid stays 0
  const bool hdrImagesOnPlane = CServiceBroker::GetWinSystem()->HdrGraphicsOnPlane();

  int nImageSpu = 0;
  bool hasLibassImages = false;
  for (auto& e : *BufferFor(idx))
  {
    // Clear last frame's cached output; libass may have invalidated the
    // pointer on its next ass_render_frame call.
    // (assDetectChange is consumed by ConvertLibass, not here.)
    e.renderedQuads.reset();

    if (!e.overlay_dvd)
      continue;

    CDVDOverlay& o = *e.overlay_dvd;

    // PGS/DVB and DVD SPU: only added to m_buffers at their visible PTS,
    // so finding one means it is on screen now. m_textureid == 0 is the
    // "new arrival" signal (also true every frame for animated PGS where
    // each frame is a fresh CDVDOverlay). Disappearance is caught after
    // the loop by the image/SPU count-change check.
    if (o.IsOverlayType(DVDOVERLAY_TYPE_IMAGE) || o.IsOverlayType(DVDOVERLAY_TYPE_SPU))
    {
      nImageSpu++;
      if (o.m_textureid == 0 && !(hdrImagesOnPlane && IsHDRImage(o)))
        doMarkDirty = true;
      continue;
    }

    if (!o.IsOverlayType(DVDOVERLAY_TYPE_TEXT) && !o.IsOverlayType(DVDOVERLAY_TYPE_SSA))
      continue;

    CDVDOverlayLibass& ovAss = static_cast<CDVDOverlayLibass&>(o);
    if (!ovAss.GetLibassHandler())
      continue;

    const SUBTITLES::STYLE::renderOpts rOpts = LibassRenderOpts(layout, ovAss, m_rs, m_rd, m_rv);

    e.renderedFrameWidth = rOpts.frameWidth;
    e.renderedFrameHeight = rOpts.frameHeight;

    // Pull the libass output for this PTS. Cached on the SElement until
    // ConvertLibass consumes it later in this frame's GUI walk. libass frees the images at its
    // next render on any thread (5.G2 GT-4: the graphics plane's too), so they are copied under
    // its lock, here and never across the GUI walk; converted again only on a change
    int currentChange = 0;
    {
      const std::shared_ptr<CDVDSubtitlesLibass> handler = ovAss.GetLibassHandler();
      std::unique_lock assLock(handler->RenderSection());
      ASS_Image* images = handler->RenderImage(e.pts, rOpts, m_overlayStyle, &currentChange);
      std::shared_ptr<const SQuads>& last = m_assLast[handler.get()];
      if (!images)
        last.reset();
      else if (currentChange > 0 || !last)
        last = std::make_shared<const SQuads>(QuadsOf(images, static_cast<int>(rOpts.frameWidth)));
      e.renderedQuads = last;
      if (last)
        hasLibassImages = true;
    }
    if (currentChange > 0)
    {
      // Persist on the overlay so a skipped GUI render does not drop the change.
      ovAss.m_pendingChange = currentChange;
      doMarkDirty = true;
    }
  }

  // PGS/DVB/SPU disappearance: arrival is caught by m_textureid==0 in the loop
  // above. Track the COUNT of image/SPU overlays, not merely "any present": in
  // full-menu mode a persistent non-flushable BD menu composition is rendered
  // every frame, so a boolean "has image" was pinned true and a PGS subtitle
  // ending never registered as a disappearance - its bitmap lingered on the GUI
  // plane until the next subtitle arrived ("stuck until the next caption"). Any
  // change in the count means an overlay came or went, so repaint - a subtitle
  // leaving is caught even while the menu overlay stays up.
  // Likewise libass output once its overlay is no longer added, e.g. once subtitles are hidden.
  if (nImageSpu != m_prevImageSpuCount || hasLibassImages != m_prevHadLibassImages)
    doMarkDirty = true;
  m_prevImageSpuCount = nImageSpu;
  m_prevHadLibassImages = hasLibassImages;

  if (doMarkDirty)
    MarkDirty();
}

std::shared_ptr<COverlay> CRenderer::ConvertLibass(SElement& e)
{
  // If no images not execute the renderer
  if (!e.renderedQuads)
    return nullptr;

  CDVDOverlayLibass& o = static_cast<CDVDOverlayLibass&>(*e.overlay_dvd);

  if (o.m_textureid)
  {
    if (o.m_pendingChange == 0)
    {
      std::map<unsigned int, std::shared_ptr<COverlay>>::iterator it =
          m_textureCache.find(o.m_textureid);
      if (it != m_textureCache.end())
        return it->second;
    }
  }

  std::shared_ptr<COverlay> overlay;
  if (HasOwnWhite(o))
  {
    CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
    SQuads quads = *e.renderedQuads;
    ConvertQuadsToHDR(quads, m_pictureLook.peak, winSystem->GuiCompositeIsHlg(),
                      !winSystem->HdrOverlaysComposited() && winSystem->UseLimitedColor());
    overlay = COverlay::Create(quads, e.renderedFrameWidth, e.renderedFrameHeight);
    overlay->m_isHDROverlay = true;
  }
  else
    overlay = COverlay::Create(*e.renderedQuads, e.renderedFrameWidth, e.renderedFrameHeight);

  m_textureCache[m_textureid] = overlay;
  o.m_textureid = m_textureid;
  m_textureid++;
  o.m_pendingChange = 0; // consume
  return overlay;
}

std::shared_ptr<COverlay> CRenderer::Convert(SElement& e)
{
  if (!e.overlay_dvd)
    return nullptr;

  CDVDOverlay& o = *e.overlay_dvd;
  std::shared_ptr<COverlay> r = NULL;

  if (o.IsOverlayType(DVDOVERLAY_TYPE_TEXT) || o.IsOverlayType(DVDOVERLAY_TYPE_SSA))
  {
    CDVDOverlayLibass& ovAss = static_cast<CDVDOverlayLibass&>(o);
    if (!ovAss.GetLibassHandler())
      return nullptr;

    // Build the COverlay from libass output PrepareOverlays cached on e
    // earlier this frame; avoids re-entering libass during render.
    r = ConvertLibass(e);

    if (!r)
      return nullptr;
  }
  else if (o.m_textureid)
  {
    std::map<unsigned int, std::shared_ptr<COverlay>>::iterator it =
        m_textureCache.find(o.m_textureid);
    if (it != m_textureCache.end())
      r = it->second;
  }

  if (r)
  {
    return r;
  }

  const float light = o.m_isSubtitle ? m_pictureLook.light : 1.0f;
  if (HasOwnWhite(o))
    r = ConvertOwnWhite(o, light);
  else if (o.IsOverlayType(DVDOVERLAY_TYPE_IMAGE))
    r = COverlay::Create(static_cast<CDVDOverlayImage&>(o), m_rs, light);
  else if (o.IsOverlayType(DVDOVERLAY_TYPE_SPU))
    r = COverlay::Create(static_cast<CDVDOverlaySpu&>(o), light);

  m_textureCache[m_textureid] = r;
  o.m_textureid = m_textureid;
  m_textureid++;

  return r;
}

// as a picture made for HDR, with white at the subtitles' peak
std::shared_ptr<COverlay> CRenderer::ConvertOwnWhite(const CDVDOverlay& o, float light)
{
  if (o.IsOverlayType(DVDOVERLAY_TYPE_IMAGE))
  {
    CDVDOverlayImage image(static_cast<const CDVDOverlayImage&>(o));
    image.palette = PicturePalette(image, light, false, false);
    ConvertImageToPQ(image, m_pictureLook.peak);
    return COverlay::Create(image, m_rs, 1.0f);
  }

  const auto& spu = static_cast<const CDVDOverlaySpu&>(o);
  int x1, x2, y1, y2;
  std::vector<uint32_t> rgba(spu.width * spu.height);
  convert_rgba(spu, false, x1, x2, y1, y2, rgba, light);
  CDVDOverlayImage image;
  image.width = x2 - x1;
  image.height = y2 - y1;
  image.linesize = image.width * 4;
  image.pixels.resize(static_cast<size_t>(image.linesize) * image.height);
  for (int y = 0; y < image.height; y++)
    std::memcpy(image.pixels.data() + y * image.linesize,
                rgba.data() + (y1 + y) * spu.width + x1, image.linesize);
  ConvertImageToPQ(image, m_pictureLook.peak);
  std::shared_ptr<COverlay> overlay = COverlay::Create(image, m_rs, 1.0f);
  overlay->m_align = COverlay::ALIGN_VIDEO;
  overlay->m_pos = COverlay::POSITION_ABSOLUTE;
  overlay->m_x = static_cast<float>(x1 + spu.x);
  overlay->m_y = static_cast<float>(y1 + spu.y);
  overlay->m_width = static_cast<float>(image.width);
  overlay->m_height = static_cast<float>(image.height);
  return overlay;
}

void CRenderer::Notify(const Observable& obs, const ObservableMessage msg)
{
  switch (msg)
  {
    case ObservableMessageSettingsChanged:
    {
      m_isSettingsChanged = true;
      break;
    }
    case ObservableMessagePositionChanged:
    {
      MAINCOUPLING_ACCESSOR("overlay m_section");
      std::unique_lock lock(m_section);
      m_subtitlePosResInfo = POSRESINFO_UNSET;
      break;
    }
    default:
      break;
  }
}

void CRenderer::LoadSettings()
{
  const auto settings{CServiceBroker::GetSettingsComponent()->GetSubtitlesSettings()};
  m_subtitleHorizontalAlign = settings->GetHorizontalAlignment();
  // a position set with the shift keys stays when another setting changes
  const auto align = settings->GetAlignment();
  const float margin = settings->GetVerticalMarginPerc();
  const bool moved = !m_overlayStyle || align != m_subtitleAlign || margin != m_loadedMargin;
  m_subtitleAlign = align;
  m_loadedMargin = margin;
  SPictureLook look;
  look.scale = settings->GetPictureSize() / 100.0f;
  look.up = settings->GetPicturePosition() / 100.0f;
  look.light = settings->GetPictureBrightness() / 100.0f;
  look.peak = settings->GetPeakLuminance();
  if (look != m_pictureLook)
  {
    m_pictureLook = look;
    MarkDirty();
  }
  if (moved)
    ResetSubtitlePosition();
}

void CRenderer::UpdateSubtitleStyleAndPosition(SubtitleResolution& resolution)
{
  if (!m_overlayStyle || m_isSettingsChanged)
  {
    m_isSettingsChanged = false;
    LoadSettings();
    CreateSubtitlesStyle();
  }

  RESOLUTION_INFO resInfo = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();
  resolution.pixelRatio = resInfo.fPixelRatio;
  resolution.overscanTop = resInfo.Overscan.top;

  // m_rv is set after this runs on the first frame of a playback.
  if (m_subtitleAlign != SUBTITLES::Align::MANUAL && m_rv.IsEmpty())
    return;

  // Keep track of subtitle position value change,
  // can be changed by GUI Calibration or by window mode/resolution change or
  // by user manual change (e.g. keyboard shortcut).
  // ResetSubtitlePosition() records the calibration line for MANUAL, the frame height
  // otherwise.
  const int posResInfo = m_subtitleAlign == SUBTITLES::Align::MANUAL
                             ? resInfo.iSubtitles
                             : static_cast<int>(m_rv.Height());
  if (m_subtitlePosResInfo != posResInfo)
  {
    if (m_subtitlePosResInfo == POSRESINFO_SAVE_CHANGES)
    {
      // m_subtitlePosition has been changed
      // and has been requested to save the value to resInfo
      resInfo.iSubtitles = m_subtitlePosition + m_subtitleVerticalMargin;
      CServiceBroker::GetWinSystem()->GetGfxContext().SetResInfo(
          CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution(), resInfo);
      m_subtitlePosResInfo = m_subtitlePosition + m_subtitleVerticalMargin;
    }
    else
      ResetSubtitlePosition();
  }
}
