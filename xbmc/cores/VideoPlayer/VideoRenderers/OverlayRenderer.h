/*
 *      Initial code sponsored by: Voddler Inc (voddler.com)
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "BaseRenderer.h"
#include "OverlayPlacement.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlay.h"
#include "cores/VideoPlayer/DVDSubtitles/SubtitlesStyle.h"
#include "settings/SubtitlesSettings.h"
#include "threads/CriticalSection.h"
#include "utils/Observer.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

typedef struct ass_image ASS_Image;

class CDVDOverlay;
class CDVDOverlayContainer;
class CDVDOverlayLibass;
class CDVDOverlayImage;
class CDVDOverlaySpu;
class CDVDOverlaySSA;
class CDVDOverlayText;
class CDVDSubtitlesLibass;

namespace OVERLAY {

  struct SQuads;

  struct SRenderState
  {
    float x;
    float y;
    float width;
    float height;
  };

  /*!
   * \brief Mark the entire GUI dirty so the next render pass runs
   *  (not skipped). Overlays (subtitles, debug OSD) are not CGUIControls
   *  and do not set m_controlDirtyState automatically; callers invoke
   *  this at overlay state transitions and on per-frame updates where
   *  needed (debug OSD).
   */
  void MarkDirty();

  //! an overlay of a queued frame (5.V2-7, MC-41: it travels with the frame)
  struct SFrameOverlay
  {
    std::shared_ptr<CDVDOverlay> overlay;
    double pts;
    int depth{0}; //!< the picture's subtitle depth (MVC offset metadata)
  };
  using FrameOverlays = std::vector<SFrameOverlay>;

  //! 5.G2 GT-4: what places libass output, as main last established it (UpdateSubtitleStyle-
  //! AndPosition); G renders the timed libass overlays with it
  struct SSubtitleLayout
  {
    std::shared_ptr<KODI::SUBTITLES::STYLE::style> style;
    KODI::SUBTITLES::Align align{KODI::SUBTITLES::Align::BOTTOM_OUTSIDE};
    KODI::SUBTITLES::HorizontalAlign horizontalAlign{KODI::SUBTITLES::HorizontalAlign::CENTER};
    int position{0};
    int verticalMargin{0};
    float pixelRatio{1.0f};
    int overscanTop{0};
    std::string stereomode;
    SPictureLook pictureLook; //!< of subtitle pictures (PGS, DVB, VobSub)
    uint64_t gen{0}; //!< moves with every change; 0: never published
  };
  //! any thread
  SSubtitleLayout PublishedSubtitleLayout();
  //! RM, at a file's start: no style until main publishes this file's (G renders no libass)
  void ResetPublishedSubtitleLayout();
  //! the options libass renders an overlay with in this layout, over these video rects
  KODI::SUBTITLES::STYLE::renderOpts LibassRenderOpts(const SSubtitleLayout& layout,
                                                      CDVDOverlayLibass& overlay,
                                                      const CRect& source,
                                                      const CRect& dest,
                                                      const CRect& view);

  class COverlay
  {
  public:
    //! light: the user's brightness of a subtitle picture, 1 as authored
    static std::shared_ptr<COverlay> Create(const CDVDOverlayImage& o, CRect& rSource, float light);
    static std::shared_ptr<COverlay> Create(const CDVDOverlaySpu& o, float light);
    static std::shared_ptr<COverlay> Create(ASS_Image* images, float width, float height);
    //! libass output already converted (convert_quad) under the handler's lock
    static std::shared_ptr<COverlay> Create(const SQuads& quads, float width, float height);

    COverlay();
    virtual ~COverlay();

    virtual void Render(SRenderState& state) = 0;

    //! the part of the overlay, drawn over rect, that shows something
    virtual CRect VisiblePart(const CRect& rect) const { return rect; }

    enum EType
    {
      TYPE_NONE,
      TYPE_TEXTURE
    } m_type;

    enum EAlign
    {
      ALIGN_SCREEN,
      ALIGN_SCREEN_AR,
      ALIGN_VIDEO,
      ALIGN_SUBTITLE
    } m_align;

    enum EPosition
    {
      POSITION_ABSOLUTE,
      POSITION_ABSOLUTE_SCREEN,
      POSITION_RELATIVE
    } m_pos;

    float m_x{0};
    float m_y{0};
    float m_width{1.0f};
    float m_height{1.0f};
    float m_source_width{0}; // Video source width resolution used to calculate aspect ratio
    float m_source_height{0}; // Video source height resolution used to calculate aspect ratio

    // pixels are already HDR, matching video's colorimetry
    bool m_isHDROverlay{false};

    //! SPictureLook::peak of a subtitle, 0: the GUI's
    float m_sdrPeak{0.0f};

    // hold information if overlay is PGS format
    bool m_isPGS{false};
    bool m_isColoredPGS{false};
    bool m_pgsPaletteConvertedToSrgb{false};

  protected:
    /*!
     * \brief Given the resolution ratio determines if it is a 4/3 resolution
     * \param resRatio The resolution ratio (the results of width / height)
     * \return True if the ratio refer to a 4/3 resolution, otherwise false
     */
    bool IsSquareResolution(float resRatio) { return resRatio > 1.22f && resRatio < 1.34f; }
  };

  class CRenderer : public Observer
  {
  public:
    CRenderer();
    virtual ~CRenderer();

    // Implementation of Observer
    void Notify(const Observable& obs, const ObservableMessage msg) override;

    void AddOverlay(std::shared_ptr<CDVDOverlay> o, double pts, int index, int depth = 0);
    virtual void Render(int idx, float depth = 0.0f);

    // render overlays already in HDR (not sRGB)
    // imagesOnPlane: without the pictures made for HDR
    void RenderHDROverlays(int idx, bool imagesOnPlane);

    // True if RenderHDROverlays would draw anything for this buffer
    bool HasHDROverlays(int idx, bool imagesOnPlane) const;

    // the images RenderHDROverlays would draw, bottom first; false when any is
    // shown at once rather than with the buffer's frame
    bool CollectHDROverlays(int idx, std::vector<std::shared_ptr<CDVDOverlay>>& images) const;

    /*!
     * \brief Pre-walk hook: render libass output for the present slot.
     *  Called once per frame on the GUI/main thread before the GUI walk-skip
     *  decision. Caches the ASS_Image* and detect_change flag on each
     *  SElement so ConvertLibass can consume them during the walk without
     *  re-entering libass. Calls MarkDirty internally when libass reports
     *  a visible or changed subtitle.
     */
    //! segmentGen: disc segment generation of the picture at idx (0: none).
    //! frame (5.V2-7): the picture's own overlays, which every reader then uses for any idx >= 0
    //! in place of the indexed buffer; the list is rebuilt from it when serial changes
    void PrepareOverlays(int idx,
                         unsigned int segmentGen = 0,
                         const FrameOverlays* frame = nullptr,
                         uint64_t serial = 0);
    //! 5.G2 GT-4 (main): the timed overlays are drawn by the graphics plane's thread. Every
    //! reader skips the buffers' and the frame's lists, and PrepareOverlays keeps only the
    //! untimed composition and the subtitle layout G reads
    void SetTimedOnPlane(bool onPlane);
    //! 5.G2 GT-7 (main): G draws both the timed and the untimed graphics, so every list main
    //! draws from is empty and nothing of them is on the GUI plane (each switch repainted it)
    bool AllOnPlane() const;
    //! test (vconfigure_mainstall overlay): the next PrepareOverlays sleeps ms inside m_section
    void ArmTestStall(int ms) { m_testStallMs = ms; }
    bool TestStallArmed() const { return m_testStallMs.load(std::memory_order_relaxed) > 0; }

    /*!
     * \brief Release resources
     */
    void UnInit();

    void Flush();

    /*!
     * \brief Reset to default values
     */
    void Reset();

    void Release(int idx);

    /*!
     * \brief True if any overlay in m_buffers[idx] is visible this frame.
     *
     *  PGS/DVB and DVD SPU: ProcessOverlays only inserts at the visible PTS,
     *  so any entry in m_buffers means visible.
     *
     *  libass (TEXT/SSA): the container is added once with no stop PTS and
     *  stays in m_buffers for the whole video. Visibility means
     *  ass_render_frame returned images for the current PTS, cached on
     *  e.renderedQuads by PrepareOverlays.
     *
     *  Must be called after PrepareOverlays has run this frame; before that
     *  e.renderedQuads reflects the previous frame's state.
     */
    bool HasVisibleOverlay(int idx) const;
    void SetVideoRect(CRect &source, CRect &dest, CRect &view);
    void SetStereoMode(const std::string &stereomode);
    const SPictureLook& SubtitlePictureLook() const { return m_pictureLook; }

    /*!
     * \brief Set the subtitle vertical position,
     * it depends on current screen resolution
     * \param value The subtitle position in pixels
     * \param save If true, the value will be saved to resolution info
     */
    void SetSubtitleVerticalPosition(const int value, bool save);

    /*!
     * \brief Give the renderer the overlay container so PrepareOverlays can tell
     * "menu closed / subtitles ended" (container empty of drawables) from "still
     * present", and clear a stale buffer when no new picture arrives to refresh
     * it (menu->playback / stop stalls). Set once by the player; the container
     * outlives the render manager.
     */
    void SetOverlayContainer(CDVDOverlayContainer* container) { m_pOverlayContainer = container; }

  protected:
    static bool IsHDRImage(const CDVDOverlay& o);
    static bool IsSubtitle(const CDVDOverlay& o);
    //! SDR-authored subtitles are drawn as HDR overlays: the composite they would be in takes
    //! the GUI's white
    bool SubtitlesHaveOwnWhite() const;
    bool HasOwnWhite(const CDVDOverlay& o) const;
    std::shared_ptr<COverlay> ConvertOwnWhite(const CDVDOverlay& o, float light);
    /*!
     * \brief Reset the subtitle position to default value
     */
    //! \param updatePlayer false for an overlay of its own (the debug overlay): the position is
    //! kept here and the player's is left alone
    void ResetSubtitlePosition(bool updatePlayer = true);

    /*!
     * \brief Called when the screen resolution is changed
     */
    void OnViewChange();

    struct SElement
    {
      SElement() : overlay_dvd(NULL) { pts = 0.0; }
      double pts;
      int depth{0};
      std::shared_ptr<CDVDOverlay> overlay_dvd;
      // libass output cached by PrepareOverlays, converted under the handler's lock; read by
      // ConvertLibass during render. Null: nothing on screen
      std::shared_ptr<const SQuads> renderedQuads;
      float renderedFrameWidth{0.0f};
      float renderedFrameHeight{0.0f};
    };

    struct SDraw
    {
      std::shared_ptr<COverlay> overlay;
      int depth{0};
      bool subtitlePicture{false};
    };
    SDraw MakeDraw(const SElement& e, std::shared_ptr<COverlay> o) const;
    //! one frame's overlays, bottom first
    void Render(const std::vector<SDraw>& draws);
    void Render(COverlay* o, int subtitleDepth = 0, const SPictureScale* scale = nullptr);
    SPicturePlacement PlacePicture(const COverlay& o) const;
    std::shared_ptr<COverlay> Convert(SElement& e);
    // Build a COverlay (cached or freshly created) from the libass output
    // already produced by PrepareOverlays. Does not call ass_render_frame.
    std::shared_ptr<COverlay> ConvertLibass(SElement& e);

    void CreateSubtitlesStyle();

    void Release(std::vector<SElement>& list);
    std::vector<SElement>* BufferFor(int idx);
    const std::vector<SElement>* BufferFor(int idx) const;
    void ReleaseCache();
    // drop converted textures when their destination regime changes
    void ReleaseCacheOnRegimeChange();
    void ReleaseUnused();

    /*!
     * \brief Load and store settings locally
     */
    void LoadSettings();

    //! \brief The display values the overlays need
    struct SubtitleResolution
    {
      float pixelRatio{1.0f};
      int overscanTop{0};
    };

    /*!
     * \brief Establish the subtitle style and position for the current frame.
     * \param[out] resolution the display values read while doing so
     */
    void UpdateSubtitleStyleAndPosition(SubtitleResolution& resolution);
    SSubtitleLayout Layout(const SubtitleResolution& resolution) const;
    //! GT-4: for G, when it changed
    void PublishLayout(const SubtitleResolution& resolution);

    enum PositonResInfoState
    {
      POSRESINFO_UNSET = -1,
      POSRESINFO_SAVE_CHANGES = -2,
    };

    mutable CCriticalSection m_section;
    std::atomic<int> m_testStallMs{0};
    std::vector<SElement> m_buffers[NUM_BUFFERS];
    //! 5.V2-7: the presented frame's overlays, main only (m_framed: in use)
    std::vector<SElement> m_frameList;
    uint64_t m_frameSerial{0};
    bool m_framed{false};
    bool m_timedOnPlane{false};
    //! 5.G2 GT-5 (main only): G takes the untimed composition from the container (its hook is
    //! on), so main neither selects, gates, keeps alive nor draws it
    bool m_untimedOnPlane{false};
    //! each libass handler's output at main's last render: a render reporting no change shows it
    std::map<const CDVDSubtitlesLibass*, std::shared_ptr<const SQuads>> m_assLast;
    std::map<unsigned int, std::shared_ptr<COverlay>> m_textureCache;
    static unsigned int m_textureid;
    // PQ destination (HDR composite / PQ GUI) the cached textures were
    // converted for: -1 unknown, 0 SDR, 1 PQ
    int m_cachePqDestination = -1;
    float m_cacheLight{1.0f};
    bool m_cacheOwnWhite{false};
    float m_cachePeak{0.0f};
    CRect m_rv; // Frame size
    CRect m_rs; // Source size
    CRect m_rd; // Video size, may be influenced by video settings (e.g. zoom)
    std::string m_stereomode;
    // Current subtitle position
    int m_subtitlePosition{0};
    // The calibration line for MANUAL alignment and the frame height otherwise,
    // or a PositonResInfoState value for deferred processing
    int m_subtitlePosResInfo{POSRESINFO_UNSET};
    int m_subtitleVerticalMargin{0};
    float m_loadedMargin{0.0f}; //!< the margin setting the position was last set from
    SPictureLook m_pictureLook;
    bool m_saveSubtitlePosition{false}; // To save subtitle position permanently
    KODI::SUBTITLES::HorizontalAlign m_subtitleHorizontalAlign{
        KODI::SUBTITLES::HorizontalAlign::CENTER};
    KODI::SUBTITLES::Align m_subtitleAlign{KODI::SUBTITLES::Align::BOTTOM_OUTSIDE};

    std::shared_ptr<struct KODI::SUBTITLES::STYLE::style> m_overlayStyle;
    std::atomic<bool> m_isSettingsChanged{false};
    // Whether last frame had any image/SPU overlay. Used by PrepareOverlays
    // to detect arrival/disappearance transitions (image/SPU have no
    // per-frame change signal of their own, unlike libass detect_change).
    int m_prevImageSpuCount{0};
    bool m_prevHadLibassImages{false};
    // Overlay container (owned by the player), queried by PrepareOverlays to
    // detect an emptied container during a stall. Not owned; may be null.
    CDVDOverlayContainer* m_pOverlayContainer{nullptr};
    // The disc menu composition shown at presentation time (BD-J graphics, see
    // CDVDOverlay::m_presentLatest): refreshed from the container by
    // PrepareOverlays on every displayed frame and drawn over each buffer's own
    // overlays, instead of riding on whichever decoded frame it was attached to.
    std::shared_ptr<CDVDOverlay> m_presentLatestGroup;
    std::vector<SElement> m_presentLatest;
  };
}
