/*
 *  Copyright (C) 2007-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "RendererAML.h"

#include "cores/VideoPlayer/DVDCodecs/Video/AMLCodec.h"
#include "cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecAmlogic.h"
#include "cores/VideoPlayer/VideoRenderers/RenderFactory.h"
#include "cores/VideoPlayer/VideoRenderers/RenderFlags.h"
#include "cores/VideoPlayer/VideoRenderers/RenderManager.h"
#include "cores/VideoPlayer/VideoRenderers/VideoGeometry.h"
#include "platform/linux/SysfsPath.h"
#include "ServiceBroker.h"
#include "settings/AdvancedSettings.h"
#include "settings/DisplaySettings.h"
#include "settings/MediaSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/AMLUtils.h"
#include "utils/ScreenshotAML.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/amlogic/DisplayState.h"
#include "windowing/amlogic/GraphicsTick.h"
#include "windowing/amlogic/SettingsMirror.h"
#include "windowing/amlogic/WinSystemAmlogic.h"
#include "windowing/WinSystem.h"
#include "windowing/amlogic/LockWait.h"

#include <chrono>
#include <iterator>

CRendererAML::CRendererAML()
 : m_prevVPts(DVD_NOPTS_VALUE)
 , m_bConfigured(false)
{
  CLog::Log(LOGINFO, "Constructing CRendererAML");
}

namespace
{
// RenderStereoMode's names, for 5.V3-1's counter
constexpr const char* STEREO_MODE_NAMES[] = {"OFF",
                                             "SPLIT_HORIZONTAL",
                                             "SPLIT_VERTICAL",
                                             "ANAGLYPH_RED_CYAN",
                                             "ANAGLYPH_GREEN_MAGENTA",
                                             "ANAGLYPH_YELLOW_BLUE",
                                             "INTERLACED",
                                             "CHECKERBOARD",
                                             "HARDWAREBASED",
                                             "MONO"};
static_assert(std::size(STEREO_MODE_NAMES) == static_cast<size_t>(RenderStereoMode::COUNT));

// the picture's metadata becomes the label's: one atomic store, nothing else
void MarkMetadataShown(const CAMLVideoBuffer* amli, const char* via)
{
  CAMLFrameMetadataStore::GetInstance().MarkShown(amli->m_metadataToken, amli->m_frameSeq);
  if (amli->m_metaLog)
    GRAPHICSTICK::GTLogF(LOGINFO, "FRAMEMETA shown via {} token {} seq {} pts {:.3f}", via,
                         amli->m_metadataToken, amli->m_frameSeq,
                         static_cast<double>(amli->m_omxPts) / DVD_TIME_BASE);
}
} // namespace

CRendererAML::~CRendererAML()
{
  Reset();
  // 5.V3-1 (Q4's plan gate): 0 not-OFF calls in every mode tried
  for (int mode = 0; mode < STEREO_MODES; mode++)
  {
    if (const uint32_t calls = m_stereoCalls[mode].load(std::memory_order_relaxed))
      CLog::Log(LOGINFO, "GEOMDIAG stereo view in RenderUpdate: mode {} calls {} not off {}",
                STEREO_MODE_NAMES[mode], calls,
                m_stereoNotOff[mode].load(std::memory_order_relaxed));
  }
  if (m_shadowB.evals)
    CLog::Log(LOGINFO,
              "GEOMDIAG shadowB renderer: evals {} match {} PENDING {} GIVEN_UP {} windowed {} "
              "unexplained {} no snapshot {} stereo string {}",
              m_shadowB.evals, m_shadowB.match, m_shadowB.pending, m_shadowB.givenUp,
              m_shadowB.windowed, m_shadowB.unexplained, m_shadowB.noSnapshot,
              m_shadowB.stereoString);
}

void CRendererAML::EndRenderSession()
{
  // GUI returns to sRGB - tear down the HDR FBO composite (if any), clear the
  // per-primitive PQ flag, and restore the matching core2 graphics declaration.
  //
  // Only when playback ends, never in the destructor: CRenderManager::Configure
  // deletes and recreates the renderer for every new video segment, and doing
  // this there flipped graphic_fmt to SDR and OSD passthrough off mid-session,
  // freed both GUI FBOs and recompiled the composite, with the last PQ menu or
  // subtitle frame still on the OSD plane - dimmed on DV, re-encoded on HDR10
  // until the next Configure put it back. The next segment's Configure sets
  // the regime it needs; a change of regime is written there.
  CServiceBroker::GetWinSystem()->SetGuiCompositing(0);
  CServiceBroker::GetWinSystem()->GetGfxContext().SetTransferPQ(false);
  // GT-6: on a route session C writes the stop regime's knobs on its own tick
  const DISPLAYSTATE::SKnobs knobs;
  if (DISPLAYSTATE::MainWritesKnobs(knobs))
  {
    CSysfsPath("/sys/class/amdolby_vision/graphic_fmt", 2 /* FORMAT_SDR */);
    CSysfsPath(OSD_PQ_PASSTHROUGH, 0);
    if (OsdHlgPassthroughAvailable())
      CSysfsPath(OSD_HLG_PASSTHROUGH, 0);
    DISPLAYSTATE::NoteKnobsWritten(knobs);
  }
  else
    CLog::Log(LOGINFO, "REGIME main skips the knobs at stop (C writes them)");
  DISPLAYSTATE::PublishMainApplied(GuiEncoding::Srgb,
                                   CServiceBroker::GetWinSystem()->UseLimitedColor(), knobs);
  DISPLAYSTATE::RegimeStop();
}

CBaseRenderer* CRendererAML::Create(CVideoBuffer *buffer)
{
  if (buffer && dynamic_cast<CAMLVideoBuffer*>(buffer))
    return new CRendererAML();
  return nullptr;
}

bool CRendererAML::Register()
{
  VIDEOPLAYER::CRendererFactory::RegisterRenderer("amlogic", CRendererAML::Create);
  return true;
}

// Kernel switch (common_drivers patch 0016): with it set, the VPP leaves the OSD
// planes' transfer alone on native PQ output and applies only the BT.2020
// RGB->YUV matrix, so Kodi can hand it an already PQ-encoded GUI.
const char* const CRendererAML::OSD_PQ_PASSTHROUGH =
    "/sys/module/aml_media/parameters/osd_pq_passthrough";

bool CRendererAML::OsdPqPassthroughAvailable()
{
  static const bool available = CSysfsPath(OSD_PQ_PASSTHROUGH).Exists();
  return available;
}

// Kernel switch (common_drivers patch 0044): the same pass-through for native HLG output, so
// Kodi can hand the VPP a GUI it composited to BT.2020 HLG. The kernel acts on it on G12B and
// S6 only, so it counts only there (an opted-in other SoC would get the HLG plane encoded twice)
const char* const CRendererAML::OSD_HLG_PASSTHROUGH =
    "/sys/module/aml_media/parameters/osd_hlg_passthrough";

bool CRendererAML::OsdHlgPassthroughAvailable()
{
  static const bool available = []
  {
    const int id = aml_get_cpufamily_id();
    return (id == AML_S6 || id == AML_G12B) && aml_presentation_validated() &&
           CSysfsPath(OSD_HLG_PASSTHROUGH).Exists();
  }();
  return available;
}

// Single source of truth for the GUI/OSD encoding decision, shared by Configure
// (which applies it) and ConfigChanged (which detects that it has gone stale).
// Deliberately side-effect free: it reports the encoding the output REQUIRES,
// never whether the composite could actually be built.
CRendererAML::GuiEncoding CRendererAML::ResolveGuiEncoding(const VideoPicture& picture,
                                                          unsigned int dvOutputMode,
                                                          bool isHdrDisplay)
{
  return ResolveGuiEncoding(picture.hdrType, picture.color_transfer, dvOutputMode, isHdrDisplay);
}

CRendererAML::GuiEncoding CRendererAML::ResolveGuiEncoding(StreamHdrType hdrType,
                                                          AVColorTransferCharacteristic transfer,
                                                          unsigned int dvOutputMode,
                                                          bool isHdrDisplay)
{
  const bool core_is_pq(dvOutputMode == DOLBY_VISION_OUTPUT_MODE_IPT ||
                        dvOutputMode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL ||
                        dvOutputMode == DOLBY_VISION_OUTPUT_MODE_HDR10);
  if (core_is_pq)
    return GuiEncoding::Composite;

  // BYPASS = no DV-core forcing: native path, PQ only when the stream itself is
  // HDR PQ/HLG on an HDR display.
  const bool native_is_pq(dvOutputMode == DOLBY_VISION_OUTPUT_MODE_BYPASS &&
    (hdrType == StreamHdrType::HDR_TYPE_HLG || transfer == AVCOL_TRC_SMPTE2084) &&
    isHdrDisplay);
  if (!native_is_pq)
    return GuiEncoding::Srgb;

  // Native PQ output composites like the DV core does when the kernel can be
  // told to pass the OSD through (see Configure). Native HLG output does the
  // same with osd_hlg_passthrough (CompositeIsHlg), but only when the output
  // really is HLG: 0044 bypasses only an OSD SDR_HLG process, which amvecm
  // runs for an HLG source when the sink takes HLG and hdr_mode is not
  // HDR->SDR. An HLG title on an HDR10-only sink goes out as PQ (OSD SDR_HDR),
  // with hdr2sdr as SDR: an HLG-coded GUI would be encoded again there. A DV
  // or VS10 conversion of HLG is a non-BYPASS mode, the core branch above.
  // Elsewhere HLG keeps the VPP's own encode and the scalar trim.
  const bool native_hlg(hdrType == StreamHdrType::HDR_TYPE_HLG &&
                        transfer != AVCOL_TRC_SMPTE2084);
  if (native_hlg)
    return OsdHlgPassthroughAvailable() && DISPLAYSTATE::PublishedHlgSink() &&
                   !aml_hdr_mode_to_sdr()
               ? GuiEncoding::Composite
               : GuiEncoding::Scalar;
  return OsdPqPassthroughAvailable() ? GuiEncoding::Composite : GuiEncoding::Scalar;
}

bool CRendererAML::CompositeIsHlg(StreamHdrType hdrType,
                                  AVColorTransferCharacteristic transfer,
                                  unsigned int dvOutputMode,
                                  bool isHdrDisplay)
{
  // ResolveGuiEncoding's native HLG branch: BYPASS output (the DV core idle), an HLG stream
  return dvOutputMode == DOLBY_VISION_OUTPUT_MODE_BYPASS &&
         hdrType == StreamHdrType::HDR_TYPE_HLG && transfer != AVCOL_TRC_SMPTE2084 &&
         ResolveGuiEncoding(hdrType, transfer, dvOutputMode, isHdrDisplay) ==
             GuiEncoding::Composite;
}

bool CRendererAML::ConfigChanged(const VideoPicture& picture)
{
  // A decoder swap can change the resolved DV output mode while every picture
  // parameter stays identical (BD menu-domain segments are force-mapped to DV,
  // feature titles are not). IsSameParams cannot see that, so ask for the
  // reconfigure here - otherwise the GUI keeps the previous segment's encoding
  // for the rest of playback. Only a change of ENCODING CLASS reconfigures: a
  // benign mode reshuffle within the same class (IPT <-> IPT_TUNNEL) does not,
  // so this adds no renderer churn during steady playback, where the mode is
  // constant anyway.
  if (!m_bConfigured)
    return false;

  const unsigned int dv_output_mode(aml_dv_get_output_mode());

  // A DV disc session holds the wire in DV across the no-source gaps of every
  // decoder swap (the kernel VSIF hold), and CloseDecoder parks the published
  // mode at BYPASS for the whole of each gap. A BYPASS reading during a session
  // is therefore the volatile teardown value, not a real output change: acting
  // on it would recreate the renderer twice per decoder swap - and briefly run a
  // DV menu through the scalar path, where its PQ graphics are tone-mapped to
  // sRGB instead of drawn as authored. Wait for the session's next real
  // Configure instead.
  if (dv_output_mode == DOLBY_VISION_OUTPUT_MODE_BYPASS && aml_dv_disc_session())
    return false;

  const SGuiState state = m_guiState;
  return ResolveGuiEncoding(picture, dv_output_mode, state.isHdrDisplay) != state.encoding ||
         CompositeIsHlg(picture.hdrType, picture.color_transfer, dv_output_mode,
                        state.isHdrDisplay) != state.hlg;
}

bool CRendererAML::Configure(const VideoPicture &picture, float fps, unsigned int orientation)
{
  // one read of the DV mode and the sink for both halves
  const unsigned int dv_output_mode(aml_dv_get_output_mode());
  const bool isHdrDisplay =
      DISPLAYSTATE::HdrDisplay(CServiceBroker::GetWinSystem()->IsHDRDisplay());
  ConfigureVideo(picture, fps, orientation, isHdrDisplay, dv_output_mode);
  ApplyGeometry();
  ApplyGuiEncoding(picture, dv_output_mode, isHdrDisplay, "configure");
  return true;
}

void CRendererAML::ConfigureVideo(const VideoPicture& picture,
                                  float fps,
                                  unsigned int orientation,
                                  bool isHdrDisplay,
                                  unsigned int dvOutputMode)
{
  m_sourceWidth = picture.iWidth;
  m_sourceHeight = picture.iHeight;
  m_renderOrientation = orientation;

  m_iFlags = GetFlagsChromaPosition(picture.chroma_position) |
             GetFlagsColorMatrix(picture.color_space, picture.iWidth, picture.iHeight) |
             GetFlagsColorPrimaries(picture.color_primaries) |
             GetFlagsStereoMode(picture.stereoMode);

  // Calculate the input frame aspect ratio.
  CalculateFrameAspectRatio(picture.iDisplayWidth, picture.iDisplayHeight);
  if (aml_geometrytick_inputs_on())
    m_videoStereoMode = picture.stereoMode;
  StoreGuiEncoding(picture, dvOutputMode, isHdrDisplay);
  m_bConfigured = true;
}

void CRendererAML::GetConfigureFacts(SGeometryIn& in) const
{
  in.sourceWidth = m_sourceWidth;
  in.sourceHeight = m_sourceHeight;
  in.flags = m_iFlags;
  in.orientation = m_renderOrientation;
  in.aspectRatio = GetAspectRatio();
  in.alwaysClip = AlwaysClip();
  in.videoStereoMode = m_videoStereoMode;
}

void CRendererAML::ApplyGeometry()
{
  SetViewMode(m_videoSettings.m_ViewMode);
  ManageRenderArea();
  m_geometryApplied = true;
}

void CRendererAML::StoreGuiEncoding(const VideoPicture& picture,
                                    unsigned int dvOutputMode,
                                    bool isHdrDisplay)
{
  m_guiState = SGuiState{
      ResolveGuiEncoding(picture, dvOutputMode, isHdrDisplay), isHdrDisplay,
      CompositeIsHlg(picture.hdrType, picture.color_transfer, dvOutputMode, isHdrDisplay)};
}

const char* CRendererAML::GuiEncodingName() const
{
  switch (m_guiState.load().encoding)
  {
    case GuiEncoding::Srgb:
      return "srgb";
    case GuiEncoding::Scalar:
      return "scalar";
    case GuiEncoding::Composite:
      return "composite";
    case GuiEncoding::ScalarPq:
      return "scalarpq";
  }
  return "unknown";
}

void CRendererAML::ApplyGuiEncoding(const VideoPicture& picture,
                                    unsigned int dv_output_mode,
                                    bool isHdrDisplay,
                                    const char* site)
{
  // Configure the GUI/OSD encoding to match the ACTUAL video-plane output the
  // sink receives this stream, not the source hdrType. CAMLCodec::OpenDecoder
  // resolved and published the output mode (after VS10 tunnel resolution and
  // non-DV-display coercion): PQ for a DV tunnel (IPT/IPT_TUNNEL) or a
  // VS10/DV-converted HDR10 output, SDR for SDR10/SDR8, BYPASS for native
  // passthrough. Keying on the resolved output fixes the two mismatches VS10
  // could otherwise produce - HDR10 output on a non-DV display whose source
  // wasn't tagged PQ (OSD left sRGB, dim/desaturated), and a DV source forced to
  // SDR on an HDR display (OSD PQ-encoded then tone-mapped a second time).
  const GuiEncoding encoding = ResolveGuiEncoding(picture, dv_output_mode, isHdrDisplay);
  const bool core_is_pq(encoding == GuiEncoding::Composite);
  // native HLG output with osd_hlg_passthrough: the composite encodes to BT.2020 HLG
  const bool hlg_plane(
      CompositeIsHlg(picture.hdrType, picture.color_transfer, dv_output_mode, isHdrDisplay));
  const bool gui_is_pq(encoding != GuiEncoding::Srgb);
  const bool native_output(dv_output_mode == DOLBY_VISION_OUTPUT_MODE_BYPASS);

  // WHO OWNS the OSD plane's sRGB -> BT.2020 PQ encode decides what Kodi may do,
  // and the two output classes differ:
  //
  //  - DV core engaged (core_is_pq): the kernel's vpp_matrix_update() returns
  //    early while is_amdv_on() on VD1 (amvecm/amcsc.c), so the VPP never
  //    programs its OSD transfer stage; DV core2 consumes the OSD plane as
  //    declared by graphic_fmt below. Nothing else converts the GUI, so Kodi
  //    must do the full transform itself - the FBO composite.
  //
  //  - DV core idle (native_is_pq, i.e. BYPASS native HDR10/HLG passthrough):
  //    the VPP encodes the OSD plane itself. On G12A+ (all our SoCs bar TL1)
  //    amvecm/amcsc_pip.c video_post_process() programs OSD1_HDR with SDR_HDR
  //    for an HDR10 source at PROC_BYPASS, and SDR_HLG for HLG - a real EOTF ->
  //    BT.709->BT.2020 -> ST2084 encode in hardware. A Kodi-side transform on
  //    top of it encodes TWICE: gamut compressed twice (desaturated) and
  //    midtones lifted several stops with white unchanged, i.e. a washed,
  //    over-bright GUI. So on this path Kodi must NOT transform; it keeps
  //    upstream CoreELEC's behaviour of only trimming GUI brightness with the
  //    m_sdrPeak scalar (guipeakluminance), which is what that setting exists
  //    for on a kernel-encoded OSD plane.
  //    HDR10, HDR10+ and HLG at PROC_BYPASS all take that OSD encode. The one
  //    exception is hdr_policy==2 with target_format BT_BYPASS, where the VPP
  //    leaves OSD1_HDR at HDR_BYPASS and the GUI would be left under-encoded
  //    (dim) instead. That corner needs the DV core forced to a non-bypass
  //    target, which makes is_amdv_on() true and lands us in the core_is_pq
  //    branch above instead, so it is not reachable from here in practice.
  //    The VPP encode cannot carry PQ-authored graphics (Blu-ray PGS): its
  //    input is sRGB, so nothing outside BT.709 or above SDR white survives.
  //    So when the kernel has osd_pq_passthrough (patch 0016), native PQ output
  //    resolves to Composite as well, and the switch below turns the VPP's OSD
  //    SDR->HDR encode into a pass-through with the BT.2020 matrix. HLG does the
  //    same with osd_hlg_passthrough (patch 0044, G12B and S6): the composite
  //    encodes to BT.2020 HLG and PQ-authored graphics are converted PQ -> HLG
  //    once. HLG without it, and a kernel without the PQ switch, stay on the
  //    scalar path described here.
  //
  // Hence the composite is gated on core_is_pq (Kodi owns the transform), NOT
  // on gui_is_pq. If its shader/LUTs fail to build, fall back to the
  // per-primitive encode so a DV GUI stays visible rather than black.
  CWinSystemBase* const winSystem = CServiceBroker::GetWinSystem();
  const bool composite(core_is_pq && winSystem->SetGuiCompositing(hlg_plane ? AVCOL_TRC_ARIB_STD_B67
                                                                            : AVCOL_TRC_SMPTE2084));
  if (!core_is_pq)
    winSystem->SetGuiCompositing(0);

  // A failed composite keeps the plane PQ (ScalarPq, validated SoCs): the DV
  // core reads it as FORMAT_HDR8 either way, and on native output the VPP
  // still passes it through. The GUI takes the per-primitive scalar trim
  // (the validated FORMAT_HDR8 pairing below), and PQ-authored disc graphics
  // are drawn raw (ShouldConvertPQPaletteToSRGB, G's EncodeFor) instead of
  // PQ -> sRGB and the VPP's SDR -> PQ again. Elsewhere a failed composite
  // falls back to the VPP's own encode, as before; so does a failed HLG
  // composite, which has no PQ plane to keep (the plane is sRGB, the VPP's
  // SDR->HLG encodes it).
  const bool scalar_pq(core_is_pq && !hlg_plane && !composite && aml_presentation_validated());

  // Only a native PQ or HLG plane goes to the VPP as a pass-through; with the
  // DV core engaged the VPP OSD stage is not programmed at all.
  const bool osd_pq_passthrough((composite || scalar_pq) && native_output && !hlg_plane);
  const bool osd_hlg_passthrough(composite && hlg_plane);
  // GT-6: on a route session C writes the knobs, one tick before the first OSD buffer drawn
  // for them
  const DISPLAYSTATE::SKnobs knobs{osd_pq_passthrough, gui_is_pq, osd_hlg_passthrough};
  const bool mainWrites = DISPLAYSTATE::MainWritesKnobs(knobs);
  if (mainWrites)
  {
    CSysfsPath(OSD_PQ_PASSTHROUGH, osd_pq_passthrough ? 1 : 0);
    if (OsdHlgPassthroughAvailable())
      CSysfsPath(OSD_HLG_PASSTHROUGH, osd_hlg_passthrough ? 1 : 0);
  }

  // Per-primitive m_sdrPeak encode: the intended path for native BYPASS output
  // (scalar trim only, the VPP does the transform), and the fallback when a DV
  // composite could not be built. Never alongside an active composite - that
  // would encode twice, once per primitive into the FBO and once in the pass.
  const bool per_primitive_pq(gui_is_pq && !composite);
  if (core_is_pq && !composite)
    CLog::Log(LOGWARNING, "CRendererAML::Configure - GUI composite unavailable, "
                          "falling back to the m_sdrPeak scalar encode ({})",
              scalar_pq ? "PQ plane kept, PQ graphics raw" : "the VPP encodes the plane");
  winSystem->GetGfxContext().SetTransferPQ(per_primitive_pq);

  // Report the GUI transform and the graphic_fmt actually written below, so an
  // OSD-brightness complaint can be triaged from the log alone.
  CLog::Log(LOGDEBUG, "CRendererAML::Configure - resolved DV output mode {}, GUI transform {} ({})",
    dv_output_mode,
    !gui_is_pq ? "none, plain sRGB"
      : osd_hlg_passthrough ? "sRGB->BT.2020 HLG, FBO composite, VPP OSD passthrough"
      : composite && osd_pq_passthrough ? "sRGB->BT.2020 PQ, FBO composite, VPP OSD passthrough"
      : composite ? "sRGB->BT.2020 PQ, FBO composite"
      : scalar_pq ? "m_sdrPeak scalar on the PQ plane, composite unavailable"
      : core_is_pq ? "m_sdrPeak scalar, composite unavailable"
                   : "m_sdrPeak scalar only, the VPP encodes the OSD plane",
    gui_is_pq ? "graphic_fmt=9 FORMAT_HDR8" : "graphic_fmt=2 FORMAT_SDR");

  // The DV core2 graphics-input declaration must match the GUI encoding set
  // above. When the GUI plane is PQ-encoded and the DV core composites it
  // (DV output, or VS10 conversions), core2 has to read it as FORMAT_HDR8
  // (PQ 8-bit) - its FORMAT_SDR default assumes sRGB and applies a second
  // SDR->DV mapping on top of the PQ encode, rendering menus/subtitles/OSD
  // dim (~29% white) and desaturated. When the GUI stays sRGB (SDR output,
  // e.g. VS10 to an SDR display) core2 must keep the sRGB assumption. With
  // the DV core inactive the value is unread, so pairing it unconditionally
  // with the transfer flag is always safe.
  //
  // This stays keyed on gui_is_pq, NOT on composite: the m_sdrPeak scalar path
  // must also be declared FORMAT_HDR8. That looks wrong - a scalar is not a PQ
  // encode - but it is the validated pairing, and deliberately so: the default
  // peak maps to (0.7*40+30)/100 = 0.58, which is the ST2084 code for ~203 nits,
  // so core2 reading the scalar output AS PQ lands GUI white on BT.2408
  // reference white. Declaring FORMAT_SDR here instead makes core2 apply its
  // sRGB EOTF to that same 0.58, i.e. 0.58^2.4-ish = ~29% white - exactly the
  // dim, desaturated OSD that commit 27bb0c4791 fixed and had confirmed on-box
  // against a UB820. So the scalar path is only ever safe under FORMAT_HDR8.
  if (mainWrites)
  {
    CSysfsPath("/sys/class/amdolby_vision/graphic_fmt",
               gui_is_pq ? 9 /* FORMAT_HDR8 */ : 2 /* FORMAT_SDR */);
    DISPLAYSTATE::NoteKnobsWritten(knobs);
  }
  else
    CLog::Log(LOGINFO,
              "REGIME main skips the knobs at {} osd_pq={} gfmt={} (C writes them) osd_hlg={}",
              site, osd_pq_passthrough ? 1 : 0, gui_is_pq ? 9 : 2, osd_hlg_passthrough ? 1 : 0);

  // GT-4 (M3): what G draws in, the encoding these knobs were just written for
  DISPLAYSTATE::PublishMainApplied(composite      ? GuiEncoding::Composite
                                   : scalar_pq    ? GuiEncoding::ScalarPq
                                   : gui_is_pq    ? GuiEncoding::Scalar
                                                  : GuiEncoding::Srgb,
                                   winSystem->UseLimitedColor(), knobs);
  DISPLAYSTATE::ShadowMainRegime(site, encoding, composite, winSystem->UseLimitedColor(),
                                 dv_output_mode, isHdrDisplay);
}

DEBUG_INFO_VIDEO CRendererAML::GetDebugInfo(int idx)
{
  const AMLPlayerInfoLines lines = aml_player_info_get();
  DEBUG_INFO_VIDEO info;
  info.videoSource = lines.source;
  info.metaPrim = lines.hdr;
  info.metaLight = lines.mastering;
  info.shader = lines.processing;
  info.render = lines.dvMeta;
  return info;
}

CRenderInfo CRendererAML::GetRenderInfo()
{
  CRenderInfo info;
  info.max_buffer_size = m_numRenderBuffers;
  info.opaque_pointer = (void *)this;
  return info;
}

void CRendererAML::AddVideoPicture(const VideoPicture &picture, int index)
{
  ReleaseBuffer(index);

  BUFFER &buf(m_buffers[index]);
  if (picture.videoBuffer)
  {
    buf.videoBuffer = picture.videoBuffer;
    buf.videoBuffer->Acquire();
  }
}

void CRendererAML::ReleaseBuffer(int idx)
{
  BUFFER &buf(m_buffers[idx]);
  if (buf.videoBuffer)
  {
    CAMLVideoBuffer *amli(dynamic_cast<CAMLVideoBuffer*>(buf.videoBuffer));
    if (amli)
    {
      if (amli->m_amlCodec)
      {
        amli->m_amlCodec->ReleaseFrame(amli->m_bufferIndex, true, amli->m_sessionGen);
        amli->m_amlCodec = nullptr; // Released
      }
      amli->Release();
    }
    buf.videoBuffer = nullptr;
  }
}

bool CRendererAML::Supports(ERENDERFEATURE feature) const
{
  if (feature == RENDERFEATURE_ZOOM ||
      feature == RENDERFEATURE_CONTRAST ||
      feature == RENDERFEATURE_BRIGHTNESS ||
      feature == RENDERFEATURE_NONLINSTRETCH ||
      feature == RENDERFEATURE_VERTICAL_SHIFT ||
      feature == RENDERFEATURE_STRETCH ||
      feature == RENDERFEATURE_PIXEL_RATIO ||
      feature == RENDERFEATURE_ROTATION)
    return true;

  return false;
}

void CRendererAML::Reset()
{
  std::array<int, 2> reset_arr[m_numRenderBuffers];
  m_prevVPts = DVD_NOPTS_VALUE;
  m_prevCodec.reset();

  for (int i = 0 ; i < m_numRenderBuffers ; ++i)
  {
    reset_arr[i][0] = i;

    if (m_buffers[i].videoBuffer)
      reset_arr[i][1] = dynamic_cast<CAMLVideoBuffer *>(m_buffers[i].videoBuffer)->m_bufferIndex;
    else
      reset_arr[i][1] = 0;
  }

  std::sort(std::begin(reset_arr), std::end(reset_arr),
    [](const std::array<int, 2>& u, const std::array<int, 2>& v)
    {
      return u[1] < v[1];
    });

  for (int i = 0; i < m_numRenderBuffers; ++i)
  {
    if (m_buffers[reset_arr[i][0]].videoBuffer)
    {
      m_buffers[reset_arr[i][0]].videoBuffer->Release();
      m_buffers[reset_arr[i][0]].videoBuffer = nullptr;
    }
  }
}

bool CRendererAML::Flush(bool saveBuffers)
{
  if (!saveBuffers)
    Reset();
  return saveBuffers;
};

void CRendererAML::RenderUpdate(int index, int index2, bool clear, unsigned int flags, unsigned int alpha)
{
  // 5.V2-4: main must apply a swapped-in renderer's geometry before it draws it
  if (!m_geometryApplied && !m_geometryErrorLogged)
  {
    m_geometryErrorLogged = true;
    CLog::Log(LOGERROR, "VCONFIGURE drawn before its duties: SetVideoRect before SetViewMode");
  }
  // 5.V3-1 (log only): the GUI stereo view main's geometry evaluation runs under, per mode
  {
    CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
    const int mode = static_cast<int>(gfx.GetStereoMode());
    if (mode >= 0 && mode < STEREO_MODES)
    {
      m_stereoCalls[mode].fetch_add(1, std::memory_order_relaxed);
      const RenderStereoView view = gfx.GetStereoView();
      if (view != RenderStereoView::OFF &&
          m_stereoNotOff[mode].fetch_add(1, std::memory_order_relaxed) == 0)
        CLog::Log(LOGWARNING, "GEOMDIAG stereo view {} in RenderUpdate, mode {}",
                  view == RenderStereoView::LEFT ? "LEFT" : "RIGHT", STEREO_MODE_NAMES[mode]);
    }
  }
  // 5.V3-4: C writes VD1 (D6); main copies C's view mode result for its latest request (D5)
  if (m_mainOnC)
  {
    VIDEOGEOMETRY::SViewModeOut vm;
    if (m_mainViewModeCopied != m_mainViewModeGen && ViewModeFromC(m_mainViewModeGen, vm))
    {
      m_mainViewModeCopied = m_mainViewModeGen;
      CDisplaySettings& ds = CDisplaySettings::GetInstance();
      if (ds.GetVerticalShift() != vm.verticalShift)
        ds.SetVerticalShift(vm.verticalShift);
      if (ds.IsNonLinearStretched() != vm.nonLinearStretched)
        ds.SetNonLinearStretched(vm.nonLinearStretched);
      if (ds.GetZoomAmount() != vm.zoomAmount)
        ds.SetZoomAmount(vm.zoomAmount);
      if (ds.GetPixelRatio() != vm.pixelRatio)
        ds.SetPixelRatio(vm.pixelRatio);
    }
    return;
  }

  ManageRenderArea();

  if (m_offThreadPresent)
  {
    std::shared_ptr<CAMLCodec> codec;
    {
      std::unique_lock lock = LOCKWAIT::Take(m_rectMutex, LOCKWAIT::RECT);
      codec = std::move(m_rectCodec);
    }
    if (codec)
    {
      codec->SetVideoRect(m_sourceRect, m_destRect);
      m_geometryCodec = codec;
    }
    // paused, or between frames: a zoom, view mode or window change shows now
    else if (const auto shown = m_geometryCodec.lock();
             shown && shown->IsOpened() && aml_presentation_validated())
      shown->ApplyVideoGeometry(m_sourceRect, m_destRect, false);
    return;
  }

  CAMLVideoBuffer *amli = dynamic_cast<CAMLVideoBuffer *>(m_buffers[index].videoBuffer);
  if(amli && amli->m_amlCodec)
  {
    uint64_t pts = amli->m_omxPts;
    if (!IsRepeat(pts, amli->m_amlCodec))
    {
      bool shown = false;
      amli->m_amlCodec->ReleaseFrame(amli->m_bufferIndex, m_prevVPts == DVD_NOPTS_VALUE,
                                     amli->m_sessionGen, &shown);
      if (shown)
        MarkMetadataShown(amli, "RenderUpdate");
      amli->m_amlCodec->SetVideoRect(m_sourceRect, m_destRect);
      m_prevCodec = amli->m_amlCodec;
      amli->m_amlCodec = nullptr; //Mark frame as processed
      m_prevVPts = pts;
    }
  }
  CAMLCodec::PollFrame();
}

void CRendererAML::ShadowB(uint64_t request)
{
  using namespace VIDEOGEOMETRY;
  m_shadowB.evals++;
  GUISNAPSHOT::SSnapshot read;
  if (GUISNAPSHOT::Read(read))
    m_shadowSnap = read;
  if (!m_shadowSnap.valid)
  {
    m_shadowB.noSnapshot++;
    return;
  }
  const GUISNAPSHOT::SSnapshot& snap = m_shadowSnap;
  const auto state = DISPLAYSTATE::Get();
  if (!state)
  {
    m_shadowB.noSnapshot++;
    return;
  }

  SGeometryIn facts;
  GetConfigureFacts(facts);
  facts.request = request;
  SViewModeOut mainViewMode;
  mainViewMode.pixelRatio = CDisplaySettings::GetInstance().GetPixelRatio();
  mainViewMode.zoomAmount = CDisplaySettings::GetInstance().GetZoomAmount();
  mainViewMode.verticalShift = CDisplaySettings::GetInstance().GetVerticalShift();
  const auto shown = m_geometryCodec.lock();
  const bool mvHevcPair = shown && shown->HevcMvPair();
  const SOnC onC = ComputeOnC(facts, snap, *state, mainViewMode, mvHevcPair);
  using Mode = SOnC::Mode;
  const Mode mode = onC.mode;
  const bool fullScreen = onC.fullScreen;
  const uint64_t n = state->modeSeq;
  const SRenderAreaOut& c = onC.area;

  // main's VD1 axis inputs, as ApplyVideoGeometry reads them
  CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  const int rotation = static_cast<int>(m_renderOrientation / 90) % 4;
  const std::string liveStereo = shown ? shown->VideoStereoMode() : m_videoStereoMode;
  if (liveStereo != m_videoStereoMode)
    m_shadowB.stereoString++;
  const RESOLUTION_INFO& videoRow =
      CDisplaySettings::GetInstance().GetResolutionInfo(gfx.GetVideoResolution());
  SAmlAxisIn mainAxisIn;
  mainAxisIn.dest = AmlRotatedDest(m_destRect, rotation);
  mainAxisIn.screen = CRect(0, 0, videoRow.iScreenWidth, videoRow.iScreenHeight);
  mainAxisIn.guiWidth = videoRow.iWidth;
  mainAxisIn.guiHeight = videoRow.iHeight;
  mainAxisIn.overscanLeft = videoRow.Overscan.left;
  mainAxisIn.overscanTop = videoRow.Overscan.top;
  mainAxisIn.overscanRight = videoRow.Overscan.right;
  mainAxisIn.overscanBottom = videoRow.Overscan.bottom;
  mainAxisIn.stereoMode = gfx.GetStereoMode();
  mainAxisIn.videoStereoMode = liveStereo;
  mainAxisIn.mvHevcPair = mvHevcPair;
  const RESOLUTION_INFO resInfo = gfx.GetResInfo();
  mainAxisIn.hwHeight = resInfo.iHeight;
  mainAxisIn.hwBlanking = resInfo.iBlanking;
  const SAmlAxisOut mainAxis = ComputeAmlAxis(mainAxisIn);
  const SAmlAxisOut& cAxis = onC.axis;

  const bool same = c.sourceRect == m_sourceRect && c.destRect == m_destRect &&
                    std::equal(std::begin(cAxis.axis), std::end(cAxis.axis),
                               std::begin(mainAxis.axis));
  if (same)
  {
    m_shadowB.match++;
    return;
  }
  const char* kind;
  if (mode == Mode::PENDING)
  {
    m_shadowB.pending++;
    kind = "PENDING";
  }
  else if (mode == Mode::GIVEN_UP && fullScreen)
  {
    m_shadowB.givenUp++;
    kind = "GIVEN_UP";
  }
  else if (!fullScreen && !snap.calibrating && gfx.GetVideoRect() != snap.videoRect)
  {
    m_shadowB.windowed++;
    kind = "windowed";
  }
  else
    kind = m_shadowB.unexplained++ < 10 ? "unexplained" : nullptr;
  if (kind)
    CLog::Log(kind[0] == 'u' ? LOGWARNING : LOGINFO,
              "GEOMDIAG shadowB DIFF {}: main dst {:.0f},{:.0f},{:.0f},{:.0f} axis {} {} {} {} "
              "fs {}; C dst {:.0f},{:.0f},{:.0f},{:.0f} axis {} {} {} {} fs {} (request {} "
              "notice done {}) modeSeq {} seen {} rowMoved {} calibrating {} stereo {}",
              kind, m_destRect.x1, m_destRect.y1, m_destRect.x2, m_destRect.y2,
              mainAxis.axis[0], mainAxis.axis[1], mainAxis.axis[2], mainAxis.axis[3],
              gfx.IsFullScreenVideo(), c.destRect.x1, c.destRect.y1, c.destRect.x2,
              c.destRect.y2, cAxis.axis[0], cAxis.axis[1], cAxis.axis[2], cAxis.axis[3],
              fullScreen, request >> 1, snap.noticeSeqDone, n, snap.modeSeqSeen, snap.rowMoved,
              snap.calibrating, snap.stereoMode);
}

CRendererAML::SOnC CRendererAML::ComputeOnC(const SGeometryIn& in,
                                            const GUISNAPSHOT::SSnapshot& snap,
                                            const DISPLAYSTATE::DisplayState& state,
                                            const VIDEOGEOMETRY::SViewModeOut& viewMode,
                                            bool mvHevcPair)
{
  using namespace VIDEOGEOMETRY;
  SOnC out;
  // the latest mode publish n against main's echo (plan §1.1: PENDING, TAKEN, GIVEN_UP)
  const uint64_t n = state.modeSeq;
  out.mode = n == 0                    ? SOnC::Mode::TAKEN
             : snap.modeSeqSeen < n    ? SOnC::Mode::PENDING
             : snap.rowMoved           ? SOnC::Mode::TAKEN
                                       : SOnC::Mode::GIVEN_UP;
  // a request is honoured until main finished its notice
  const bool requested = (in.request & 1) && (in.request >> 1) > snap.noticeSeqDone;
  out.fullScreen = requested || snap.fullScreenVideo;
  const RenderStereoMode stereo = static_cast<RenderStereoMode>(snap.stereoMode);
  GUISNAPSHOT::SRow rawRow = snap.rawRow;
  GUISNAPSHOT::SRow row = snap.row;
  if (out.fullScreen && out.mode != SOnC::Mode::TAKEN)
  {
    rawRow = GUISNAPSHOT::WRowOf(state);
    row = GUISNAPSHOT::StereoRow(rawRow, stereo);
  }
  out.row = row;

  // the render area
  SRenderAreaIn area;
  area.viewRect = out.fullScreen || snap.calibrating
                      ? CRect(row.overscanLeft, row.overscanTop, row.overscanRight,
                              row.overscanBottom)
                      : snap.videoRect;
  out.viewRect = area.viewRect;
  area.sourceWidth = in.sourceWidth;
  area.sourceHeight = in.sourceHeight;
  area.flags = in.flags;
  area.aspectRatio = in.aspectRatio;
  area.pixelRatio = viewMode.pixelRatio;
  area.zoomAmount = viewMode.zoomAmount;
  area.verticalShift = viewMode.verticalShift;
  area.guiPixelRatio = row.pixelRatio;
  area.errorInAspect =
      OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_VIDEOPLAYER_ERRORINASPECT);
  area.orientation = in.orientation;
  area.clip = in.alwaysClip || !(out.fullScreen || snap.calibrating);
  out.area = ComputeRenderArea(area);

  // the VD1 axis
  const int rotation = static_cast<int>(in.orientation / 90) % 4;
  out.axisIn.dest = AmlRotatedDest(out.area.destRect, rotation);
  out.axisIn.screen = CRect(0, 0, state.screenWidth, state.screenHeight);
  out.axisIn.guiWidth = rawRow.width;
  out.axisIn.guiHeight = rawRow.height;
  out.axisIn.overscanLeft = rawRow.overscanLeft;
  out.axisIn.overscanTop = rawRow.overscanTop;
  out.axisIn.overscanRight = rawRow.overscanRight;
  out.axisIn.overscanBottom = rawRow.overscanBottom;
  out.axisIn.stereoMode = stereo;
  out.axisIn.videoStereoMode = in.videoStereoMode;
  out.axisIn.mvHevcPair = mvHevcPair;
  out.axisIn.hwHeight = row.height;
  out.axisIn.hwBlanking = row.blanking;
  out.axis = ComputeAmlAxis(out.axisIn);
  return out;
}

void CRendererAML::PresentFrameOnC(int index,
                                   std::shared_ptr<CAMLCodec>& codec,
                                   bool& shown,
                                   bool startPicture,
                                   int64_t* qbuf,
                                   bool* repeat)
{
  shown = false;
  CAMLVideoBuffer* amli = dynamic_cast<CAMLVideoBuffer*>(m_buffers[index].videoBuffer);
  if (!amli)
    return;

  uint64_t pts = amli->m_omxPts;
  if (!amli->m_amlCodec || IsRepeat(pts, amli->m_amlCodec))
  {
    if (repeat)
      *repeat = pts == m_prevVPts;
    return;
  }

  // 5.E3: the first-frame drop is off for the engaged open's first release (RM's
  // m_txFirstRelease); kept for legacy and a mid-play renderer rebuild
  amli->m_amlCodec->ReleaseFrame(amli->m_bufferIndex, m_prevVPts == DVD_NOPTS_VALUE && !startPicture,
                                 amli->m_sessionGen, &shown);
  if (shown)
    MarkMetadataShown(amli, "PresentFrameOnC");
  if (qbuf)
    *qbuf = amli->m_bufferIndex;
  m_prevCodec = amli->m_amlCodec;
  codec = std::move(amli->m_amlCodec); // also marks the frame processed
  m_prevVPts = pts;
}

namespace
{
int64_t CStampNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
} // namespace

bool CRendererAML::GeometryOnC(const SGeometryIn* in, std::shared_ptr<CAMLCodec>& codec, bool shown)
{
  using namespace VIDEOGEOMETRY;
  m_cStamps = SCStamps();
  m_cStamps.enter = CStampNs();
  if (in)
  {
    if (!m_cIn)
      m_cIn = std::make_unique<SGeometryIn>();
    *m_cIn = *in;
    m_cIn->renderer.reset(); // C's reference is the caller's: not a cycle through this
    m_c.in = m_cIn.get();
  }
  const bool qbuf = codec != nullptr;
  // 5.V3-7: a frame's file is its decoder's: a decoder first seen here takes the current file
  // (a late frame of the old decoder keeps the old file)
  if (qbuf && m_c.in &&
      (m_c.fileCodec.owner_before(codec) || codec.owner_before(m_c.fileCodec)))
  {
    m_c.fileCodec = codec;
    m_c.shownFileGen = m_c.in->fileGen;
  }
  if (!qbuf)
  {
    codec = m_c.codec.lock();
    if (!codec || !codec->IsOpened())
      return false;
  }
  // a new session: another decoder object (each open makes one, its gen from 1), or a reopen
  // on the same one (AMLC:2203)
  const bool sameDecoder = !m_c.codec.owner_before(codec) && !codec.owner_before(m_c.codec);
  const uint32_t sessionGen = codec->SessionGen();
  if (!sameDecoder || sessionGen != m_c.sessionGen)
  {
    m_c.sessionGen = sessionGen;
    m_c.shownOnce = false;
    m_c.applied = false;
  }
  if (qbuf)
  {
    m_c.codec = codec;
    if (shown)
      m_c.shownOnce = true;
  }
  m_cStamps.apply = CStampNs();
  const bool wrote = ApplyGeometryOnC(*codec);
  m_cStamps.end = CStampNs();
  // the shown frame's layer-on, FEL step and kept clear, as SetVideoRect's tail, whatever the
  // geometry's state
  if (qbuf && shown)
    codec->ShowFrameOnC();
  return wrote;
}

bool CRendererAML::ApplyGeometryOnC(CAMLCodec& codec)
{
  using namespace VIDEOGEOMETRY;
  if (!m_c.in)
    return false;

  GUISNAPSHOT::SSnapshot read;
  if (GUISNAPSHOT::Read(read))
    m_c.snap = read;
  m_cStamps.snapshot = CStampNs();
  // C only (the tick and wake tails): lock-free, valid until C's next GetRT
  const DISPLAYSTATE::DisplayState* state = DISPLAYSTATE::GetRT(DISPLAYSTATE::RT_C);
  m_cStamps.state = CStampNs();
  // nothing is applied from a not-connected, zero-size or uncommitted link (plan §1.1)
  if (!m_c.snap.valid || !state || !state->connected || state->linkUncommitted ||
      state->screenWidth <= 0 || state->screenHeight <= 0)
    return false;

  const SGeometryIn& facts = *m_c.in;
  SOnC onC = ComputeOnC(facts, m_c.snap, *state, m_c.viewMode, codec.HevcMvPair());
  // the view mode at main's SetViewMode moments (its request gen), with C's row
  // 5.V3-7: a newer file's request waits for that file's first frame (the screen still shows
  // the previous file's)
  const bool held = facts.v37 && m_c.haveViewMode && m_c.shownFileGen != 0 &&
                    facts.viewMode.fileGen > m_c.shownFileGen;
  if (held && m_c.heldGen != facts.viewMode.gen)
  {
    m_c.heldGen = facts.viewMode.gen;
    CLog::Log(LOGINFO, "VIEWMODE hold file {} gen {} shown file {}", facts.viewMode.fileGen,
              facts.viewMode.gen, m_c.shownFileGen);
  }
  if (!held && (!m_c.haveViewMode || facts.viewMode.gen != m_c.viewModeGen))
  {
    if (facts.v37)
      CLog::Log(LOGINFO, "VIEWMODE apply file {} gen {} shown file {}", facts.viewMode.fileGen,
                facts.viewMode.gen, m_c.shownFileGen);
    SViewModeIn vm;
    vm.viewMode = facts.viewMode.viewMode;
    vm.overscanLeft = onC.row.overscanLeft;
    vm.overscanTop = onC.row.overscanTop;
    vm.overscanRight = onC.row.overscanRight;
    vm.overscanBottom = onC.row.overscanBottom;
    vm.width = onC.row.width;
    vm.height = onC.row.height;
    vm.screenWidth = onC.row.screenWidth;
    vm.screenHeight = onC.row.screenHeight;
    vm.guiPixelRatio = onC.row.pixelRatio;
    vm.sourceFrameRatio = facts.aspectRatio;
    vm.sourceHeight = facts.sourceHeight;
    vm.customZoomAmount = facts.viewMode.customZoomAmount;
    vm.customPixelRatio = facts.viewMode.customPixelRatio;
    vm.customVerticalShift = facts.viewMode.customVerticalShift;
    vm.customNonLinStretch = facts.viewMode.customNonLinStretch;
    if (ViewModeIs43(ClampViewMode(vm.viewMode), vm.sourceFrameRatio))
      vm.stretch43 =
          OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_VIDEOPLAYER_STRETCH43);
    m_c.viewMode = ComputeViewMode(vm);
    m_c.viewModeGen = facts.viewMode.gen;
    m_c.haveViewMode = true;
    onC = ComputeOnC(facts, m_c.snap, *state, m_c.viewMode, codec.HevcMvPair());
    std::unique_lock lock = LOCKWAIT::Take(m_rectMutex, LOCKWAIT::RECT);
    m_cViewModeValid = true;
    m_cViewModeGen = m_c.viewModeGen;
    m_cViewModeOut = m_c.viewMode;
  }
  {
    std::unique_lock lock = LOCKWAIT::Take(m_rectMutex, LOCKWAIT::RECT);
    m_cGeometryValid = true;
    m_cSource = onC.area.sourceRect;
    m_cDest = onC.area.destRect;
    m_cView = onC.viewRect;
    m_cRgen = facts.rgen;
  }
  m_cStamps.rects = CStampNs();

  if (!m_c.shownOnce)
    return false;

  CAMLCodec::SFrameLockedIn frameLocked;
  frameLocked.stereoMode = onC.axisIn.stereoMode;
  frameLocked.fullStereoFp = codec.FullStereoFramePacking(
      onC.axisIn.stereoMode, onC.row.flags, onC.row.screenHeight, facts.videoStereoMode);
  frameLocked.mvHevcPair = codec.HevcMvPair();
  frameLocked.mvHevcSwap = codec.HevcMvPairSwap();
  frameLocked.support3d = state->support3d;
  frameLocked.nonLinear = m_c.viewMode.nonLinearStretched;
  const bool same = m_c.applied && std::equal(std::begin(onC.axis.axis), std::end(onC.axis.axis),
                                               std::begin(m_c.axis)) &&
                    frameLocked == m_c.frameLocked;
  bool wrote = false;
  if (!same)
  {
    codec.ApplyFrameLockedOnC(onC.axis, frameLocked);
    std::copy(std::begin(onC.axis.axis), std::end(onC.axis.axis), std::begin(m_c.axis));
    m_c.frameLocked = frameLocked;
    m_c.applied = true;
    wrote = true;
  }
  return wrote;
}

bool CRendererAML::ViewModeFromC(uint64_t gen, VIDEOGEOMETRY::SViewModeOut& out) const
{
  std::unique_lock lock = LOCKWAIT::Take(m_rectMutex, LOCKWAIT::RECT);
  if (!m_cViewModeValid || m_cViewModeGen != gen)
    return false;
  out = m_cViewModeOut;
  return true;
}

bool CRendererAML::VideoGeometryFromC(CRect& source,
                                      CRect& dest,
                                      CRect& view,
                                      unsigned int& rgen) const
{
  std::unique_lock lock = LOCKWAIT::Take(m_rectMutex, LOCKWAIT::RECT);
  if (!m_cGeometryValid)
    return false;
  source = m_cSource;
  dest = m_cDest;
  view = m_cView;
  rgen = m_cRgen;
  return true;
}

void CRendererAML::PresentFrame(int index)
{
  CAMLVideoBuffer* amli = dynamic_cast<CAMLVideoBuffer*>(m_buffers[index].videoBuffer);
  if (!amli || !amli->m_amlCodec)
    return;

  uint64_t pts = amli->m_omxPts;
  if (IsRepeat(pts, amli->m_amlCodec))
    return;

  bool shown = false;
  amli->m_amlCodec->ReleaseFrame(amli->m_bufferIndex, m_prevVPts == DVD_NOPTS_VALUE,
                                 amli->m_sessionGen, &shown);
  if (shown)
    MarkMetadataShown(amli, "PresentFrame");
  m_prevCodec = amli->m_amlCodec;
  {
    std::unique_lock lock = LOCKWAIT::Take(m_rectMutex, LOCKWAIT::RECT);
    m_rectCodec = std::move(amli->m_amlCodec); // also marks the frame processed
  }
  m_prevVPts = pts;
}
