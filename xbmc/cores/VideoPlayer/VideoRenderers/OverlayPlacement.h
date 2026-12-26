/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "utils/Geometry.h"

#include <vector>

class CDVDOverlayImage;

namespace OVERLAY
{
enum class PictureAlign
{
  VIDEO, //!< stretched with the video
  SCREEN_AR, //!< over the screen, keeping its own aspect ratio
};

//! Where a picture overlay (PGS, DVB, VobSub, disc menu) asks to be
struct SPictureGeometry
{
  PictureAlign align{PictureAlign::VIDEO};
  //! true: x and y are the picture's centre as a part of its canvas; false: its top left corner
  //! in pixels of the video
  bool relative{false};
  float x{0.0f};
  float y{0.0f};
  float width{0.0f};
  float height{0.0f};
  float sourceWidth{0.0f}; //!< SCREEN_AR: the canvas, the video's size when 0
  float sourceHeight{0.0f};
};

//! Where it is drawn, in pixels of the space the rects are in
struct SPicturePlacement
{
  bool centred{false}; //!< x and y are the centre, not the top left corner
  float x{0.0f};
  float y{0.0f};
  float width{0.0f};
  float height{0.0f};
  float depthScale{1.0f}; //!< from canvas pixels to drawn pixels, for the stream's 3D depth

  CRect Rect() const;
};

SPictureGeometry GetPictureGeometry(const CDVDOverlayImage& o, const CRect& source);

//! The one placement of picture overlays: the overlay renderer and the graphics plane both use it,
//! so a picture stays where it is when playback changes from one to the other
SPicturePlacement PlacePicture(const SPictureGeometry& picture,
                               const CRect& source,
                               const CRect& dest,
                               const CRect& view);

//! The user's size for a subtitle picture: scale, then move
struct SPictureScale
{
  float scale{1.0f};
  float dx{0.0f};
  float dy{0.0f};

  CRect Apply(const CRect& r) const;
  SPicturePlacement Apply(SPicturePlacement p) const;
};

//! One per rect of visible: the parts of one composition's subtitle pictures that show something,
//! where they are drawn at 100 %. Lines of a caption scale as one. In the lower half of view the
//! bottom edge stays where it was authored, in the upper half the top edge, and nothing that was
//! inside view leaves it.
std::vector<SPictureScale> ScaleSubtitlePictures(const std::vector<CRect>& visible,
                                                 const CRect& view,
                                                 float scale);
} // namespace OVERLAY
