/*
 *  Copyright (C) 2007-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "utils/AMLUtils.h"
#include "cores/VideoPlayer/DVDCodecs/Video/AMLCodec.h"
#include "cores/VideoPlayer/VideoRenderers/BaseRenderer.h"
#include "cores/VideoPlayer/VideoRenderers/VideoGeometry.h"
#include "windowing/amlogic/GraphicsRegime.h"
#include "windowing/amlogic/GuiSnapshot.h"
#include "rendering/RenderSystemTypes.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>

struct SGeometryIn;

class CRendererAML : public CBaseRenderer
{
public:
  CRendererAML();
  virtual ~CRendererAML();
  void EndRenderSession() override;
  //! the knob (main, and C from 5.G2 GT-6) and whether the kernel has it (patch 0016)
  static const char* const OSD_PQ_PASSTHROUGH;
  static bool OsdPqPassthroughAvailable();
  //! the HLG knob (common_drivers 0044): true only where the kernel has it and acts on it
  //! (G12B and S6, validated)
  static const char* const OSD_HLG_PASSTHROUGH;
  static bool OsdHlgPassthroughAvailable();

  // Registration
  static CBaseRenderer* Create(CVideoBuffer *buffer);
  static bool Register();

  virtual void AddVideoPicture(const VideoPicture &picture, int index) override;
  virtual void ReleaseBuffer(int idx) override;
  virtual bool Configure(const VideoPicture &picture, float fps, unsigned int orientation) override;
  virtual bool IsConfigured() override { return m_bConfigured; };
  bool ConfigChanged(const VideoPicture& picture) override;
  // 5.V2-3: Configure is these three, in this order
  //! the video half, safe off main: sizes, flags, frame ratio, the required GUI encoding
  void ConfigureVideo(const VideoPicture& picture,
                      float fps,
                      unsigned int orientation,
                      bool isHdrDisplay,
                      unsigned int dvOutputMode = aml_dv_get_output_mode());
  //! view mode and render area (main)
  void ApplyGeometry();
  //! the required class for these inputs, stored for ConfigChanged (pure: no sysfs, no GL)
  void StoreGuiEncoding(const VideoPicture& picture, unsigned int dvOutputMode, bool isHdrDisplay);
  //! the GUI encoding (main: GL, sysfs) for the inputs StoreGuiEncoding stored; site names the
  //! caller in the 5.G2 GT-2 shadow line
  void ApplyGuiEncoding(const VideoPicture& picture,
                        unsigned int dvOutputMode,
                        bool isHdrDisplay,
                        const char* site);
  //! 5.G2 GT-2: the class from the stream's facts alone, for W's published regime
  static DISPLAYSTATE::GuiEncoding ResolveGuiEncoding(StreamHdrType hdrType,
                                                      AVColorTransferCharacteristic transfer,
                                                      unsigned int dvOutputMode,
                                                      bool isHdrDisplay);
  //! the Composite class on native HLG output (osd_hlg_passthrough): the composite, its LUTs
  //! and the pass-through knob are HLG's. Pure, from the same inputs as ResolveGuiEncoding
  static bool CompositeIsHlg(StreamHdrType hdrType,
                             AVColorTransferCharacteristic transfer,
                             unsigned int dvOutputMode,
                             bool isHdrDisplay);
  const char* GuiEncodingName() const;
  virtual CRenderInfo GetRenderInfo() override;
  virtual void UnInit() override {};
  virtual void Update() override {};
  virtual void RenderUpdate(int index, int index2, bool clear, unsigned int flags, unsigned int alpha) override;
  bool SupportsOffThreadPresent() const override { return true; }
  int PresentVblanks() const override { return AML_VD1_PRESENT_VBLANKS; }
  void SetOffThreadPresent(bool enable) override { m_offThreadPresent = enable; }
  void PresentFrame(int index) override;
  virtual bool SupportsMultiPassRendering()override { return false; };
  virtual bool Flush(bool saveBuffers) override;
  // Player Information view (Alt+O / "PlayerDebugVideo"): cached source and
  // processing lines from aml_player_info_get() - no sysfs on this thread.
  DEBUG_INFO_VIDEO GetDebugInfo(int idx) override;

  // Player functions
  virtual bool IsGuiLayer() override { return false; };

  // Feature support
  virtual bool Supports(ESCALINGMETHOD method) const override { return false; };
  virtual bool Supports(ERENDERFEATURE feature) const override;

  //! 5.V3-3 shadow B (geometrytick_shadow, latch on; main, after this renderer's present): the
  //! geometry from C's inputs (the published snapshot, DisplayState, the configure facts, the
  //! mirrored settings) against main's, each DIFF named (PENDING, GIVEN_UP, windowed) or counted
  //! unexplained. request: the player's FullScreenRequest word
  void ShadowB(uint64_t request);

private:
  void Reset();

  // Which GUI/OSD encoding the resolved video output requires. Kept so
  // ConfigChanged() can force a reconfigure when a decoder swap changes the
  // output CLASS without changing any picture parameter - e.g. a BD menu-domain
  // segment force-mapped to DV followed by a feature title at the same
  // resolution, hdrType and color_transfer. VideoPicture::IsSameParams compares
  // only picture properties, so CRenderManager::Configure would otherwise skip
  // the reconfigure and leave the GUI encoded for the previous segment's output.
  using GuiEncoding = DISPLAYSTATE::GuiEncoding;
  static GuiEncoding ResolveGuiEncoding(const VideoPicture& picture,
                                        unsigned int dvOutputMode,
                                        bool isHdrDisplay);

  // Sink HDR capability, sampled in Configure. CWinSystemAmlogic::IsHDRDisplay()
  // is NOT a cached accessor - it stats and reads two amhdmitx sysfs nodes and
  // mutates m_hdr_caps - so it must never be called from ConfigChanged, which
  // runs once per output picture on the VideoPlayerVideo thread while holding
  // CRenderManager's state lock. Caching it also keeps ConfigChanged and
  // Configure deciding from identical inputs, which is what stops them
  // disagreeing and reconfiguring in a loop.
  // One atomic with the class (5.V2-3): main's re-encode writes both with no RM
  // lock, and ConfigChanged must never pair a class with the other sink state.
  struct SGuiState
  {
    GuiEncoding encoding{GuiEncoding::Srgb};
    bool isHdrDisplay{false};
    bool hlg{false}; //!< CompositeIsHlg: a change between HLG and PQ composite reconfigures
  };
  std::atomic<SGuiState> m_guiState{SGuiState{}};

  static const int m_numRenderBuffers = NUM_BUFFERS;

  struct BUFFER
  {
    BUFFER() : videoBuffer(nullptr) {};
    CVideoBuffer *videoBuffer;
    int duration;
  } m_buffers[m_numRenderBuffers];

  // a new decoder can start at the pts the previous one ended on
  bool IsRepeat(uint64_t pts, const std::shared_ptr<CAMLCodec>& codec) const
  {
    return pts == m_prevVPts && !m_prevCodec.owner_before(codec) &&
           !codec.owner_before(m_prevCodec);
  }

  uint64_t m_prevVPts;
  std::weak_ptr<CAMLCodec> m_prevCodec;
  bool m_bConfigured;

  bool m_offThreadPresent{false};
  bool m_geometryApplied{false}; //!< main: ApplyGeometry ran
  bool m_geometryErrorLogged{false};
  // the codec of the last frame the coordinator released, for the render
  // thread's SetVideoRect
  mutable std::mutex m_rectMutex;
  std::shared_ptr<CAMLCodec> m_rectCodec;
  //! the codec of the last frame on screen: geometry changes apply with no new frame
  std::weak_ptr<CAMLCodec> m_geometryCodec;
  //! 5.V3-1 (log only): RenderUpdate calls per GUI stereo mode, and those whose stereo view
  //! was not OFF (main counts; logged at the end)
  static constexpr int STEREO_MODES = static_cast<int>(RenderStereoMode::COUNT);
  std::atomic<uint32_t> m_stereoCalls[STEREO_MODES] = {};
  std::atomic<uint32_t> m_stereoNotOff[STEREO_MODES] = {};
  //! 5.V3-3: the video stereo string at the configure (V), for C
  std::string m_videoStereoMode;
public:
  //! 5.V3-4: the configure facts C computes from (under the RM state lock)
  void GetConfigureFacts(SGeometryIn& in) const;
  //! 5.V3-4: C's geometry from the published inputs (plan §1.1); shadow B compares it with
  //! main's. The view mode's outputs are passed in (C's own; shadow B's are main's)
  struct SOnC
  {
    enum class Mode
    {
      TAKEN,
      PENDING,
      GIVEN_UP,
    } mode = Mode::TAKEN;
    bool fullScreen = false;
    GUISNAPSHOT::SRow row; //!< the GUI row C sizes from (the stereo rule applied)
    CRect viewRect; //!< the render area's view (GetVideoRect's view)
    VIDEOGEOMETRY::SRenderAreaOut area;
    VIDEOGEOMETRY::SAmlAxisIn axisIn;
    VIDEOGEOMETRY::SAmlAxisOut axis;
  };
  static SOnC ComputeOnC(const SGeometryIn& in,
                         const GUISNAPSHOT::SSnapshot& snap,
                         const DISPLAYSTATE::DisplayState& state,
                         const VIDEOGEOMETRY::SViewModeOut& viewMode,
                         bool mvHevcPair);
  //! 5.V3-4 (C, under the RM locks): PresentFrame without the hand-off to main; the frame's
  //! decoder and whether it was queued to be shown
  //! startPicture (5.E2-6 D8): an engaged open's first release, not the after-Reset drop.
  //! qbuf (5.G2 GT-4): the v4l2 index queued (amlvideo's running one), untouched without a QBUF
  //! repeat: the picture is on screen already, nothing was queued
  void PresentFrameOnC(int index,
                       std::shared_ptr<CAMLCodec>& codec,
                       bool& shown,
                       bool startPicture = false,
                       int64_t* qbuf = nullptr,
                       bool* repeat = nullptr);
  //! 5.V3-4 (C, after the RM locks): the tail. With a QBUF's decoder: compute, and from the
  //! session's first shown frame the frame-locked writes and (shown) the layer-on, FEL step
  //! and kept clear. Without (in null: a wake): the last inputs with a new snapshot, the
  //! frame-locked writes only, on the decoder on screen if it is open. codec returns the
  //! decoder used, for the caller to release off C. True when it wrote
  bool GeometryOnC(const SGeometryIn* in, std::shared_ptr<CAMLCodec>& codec, bool shown);
  //! GeometryOnC's compute and frame-locked writes (C)
  bool ApplyGeometryOnC(CAMLCodec& codec);
  //! RC22 measurement (C only): steady-clock stamps of the last GeometryOnC's steps
  struct SCStamps
  {
    int64_t enter = 0; //!< GeometryOnC entered
    int64_t apply = 0; //!< ApplyGeometryOnC entered (decoder resolved)
    int64_t snapshot = 0; //!< GUI snapshot read
    int64_t state = 0; //!< display state read
    int64_t rects = 0; //!< the rects published (m_rectMutex)
    int64_t end = 0;
  };
  const SCStamps& CStamps() const { return m_cStamps; }
  SCStamps m_cStamps;
  //! main: C's view mode result for request gen (D5)
  bool ViewModeFromC(uint64_t gen, VIDEOGEOMETRY::SViewModeOut& out) const;
  //! main and RM: C's published render area (D7)
  bool VideoGeometryFromC(CRect& source, CRect& dest, CRect& view, unsigned int& rgen) const;
  //! main (RM's Render, under its state lock): the session is on the path, and the latest
  //! view mode request gen main's synchronous write made
  void SetGeometryOnCMain(bool on, uint64_t viewModeGen)
  {
    m_mainOnC = on;
    m_mainViewModeGen = viewModeGen;
  }
private:
  //! C only (the coordinator thread, under its video mutex)
  struct SOnCState
  {
    GUISNAPSHOT::SSnapshot snap; //!< the last good read
    SGeometryIn* in = nullptr; //!< the last tick's inputs (owned below)
    bool haveViewMode = false;
    uint64_t viewModeGen = 0;
    VIDEOGEOMETRY::SViewModeOut viewMode;
    std::weak_ptr<CAMLCodec> codec; //!< the decoder on screen
    //! 5.V3-7: the decoder whose frames C last took, and the file it was first seen in (each
    //! file opens a new decoder: Amlogic has no Reconfigure); compared with owner_before
    std::weak_ptr<CAMLCodec> fileCodec;
    unsigned int shownFileGen = 0;
    uint64_t heldGen = 0; //!< the held request already logged
    uint32_t sessionGen = UINT32_MAX;
    bool shownOnce = false; //!< this decoder session's first shown frame was queued
    bool applied = false;
    int axis[4] = {};
    CAMLCodec::SFrameLockedIn frameLocked;
  } m_c;
  std::unique_ptr<SGeometryIn> m_cIn;
  //! C's results for main (m_rectMutex)
  bool m_cViewModeValid = false;
  uint64_t m_cViewModeGen = 0;
  VIDEOGEOMETRY::SViewModeOut m_cViewModeOut;
  bool m_cGeometryValid = false;
  CRect m_cSource;
  CRect m_cDest;
  CRect m_cView;
  unsigned int m_cRgen = 0;
  //! main only
  bool m_mainOnC = false;
  uint64_t m_mainViewModeGen = 0;
  uint64_t m_mainViewModeCopied = 0;
private:
  // shadow B (main)
  GUISNAPSHOT::SSnapshot m_shadowSnap; //!< the last good read
  struct SShadowB
  {
    int evals = 0;
    int match = 0;
    int pending = 0;
    int givenUp = 0;
    int windowed = 0;
    int unexplained = 0;
    int noSnapshot = 0;
    int stereoString = 0;
  } m_shadowB;
};
