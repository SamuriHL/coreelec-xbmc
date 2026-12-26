/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "OverlayPlacement.h"

#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayImage.h"

#include <algorithm>
#include <cmath>

namespace OVERLAY
{
CRect SPicturePlacement::Rect() const
{
  if (centred)
    return CRect(x - width * 0.5f, y - height * 0.5f, x + width * 0.5f, y + height * 0.5f);
  return CRect(x, y, x + width, y + height);
}

SPictureGeometry GetPictureGeometry(const CDVDOverlayImage& o, const CRect& source)
{
  SPictureGeometry g;
  g.width = static_cast<float>(o.width);
  g.height = static_cast<float>(o.height);
  if (o.source_width <= 0 || o.source_height <= 0)
  {
    g.x = static_cast<float>(o.x);
    g.y = static_cast<float>(o.y);
    return g;
  }

  g.relative = true;
  g.x = (0.5f * o.width + o.x) / o.source_width;
  g.y = (0.5f * o.height + o.y) / o.source_height;

  // We always consider aligning 4/3 subtitles to the video,
  // for example SD DVB subtitles (4/3) must be stretched on fullhd video
  const float subRatio = static_cast<float>(o.source_width) / o.source_height;
  const float vidRatio = source.Width() / source.Height();
  const bool square = subRatio > 1.22f && subRatio < 1.34f;
  if (std::fabs(subRatio - vidRatio) < 0.001f || square)
  {
    g.width /= o.source_width;
    g.height /= o.source_height;
  }
  else
  {
    // We should have a re-encoded/cropped (removed black bars) video source.
    // Then we cannot align to video otherwise the subtitles will be deformed
    // better align to screen by keeping the aspect-ratio.
    g.align = PictureAlign::SCREEN_AR;
    g.sourceWidth = static_cast<float>(o.source_width);
    g.sourceHeight = static_cast<float>(o.source_height);
  }
  return g;
}

SPicturePlacement PlacePicture(const SPictureGeometry& picture,
                               const CRect& source,
                               const CRect& dest,
                               const CRect& view)
{
  SPicturePlacement p;
  p.centred = picture.relative;
  p.x = picture.x;
  p.y = picture.y;
  p.width = picture.width;
  p.height = picture.height;

  if (picture.align == PictureAlign::SCREEN_AR)
  {
    if (picture.relative)
    {
      const float sourceWidth = picture.sourceWidth > 0 ? picture.sourceWidth : source.Width();
      const float sourceHeight = picture.sourceHeight > 0 ? picture.sourceHeight : source.Height();
      const float ratio = std::min(view.Width() / sourceWidth, view.Height() / sourceHeight);
      p.x *= view.Width();
      p.y *= view.Height();
      p.width *= ratio;
      p.height *= ratio;
      p.depthScale = ratio;
    }
    p.x += view.x1;
    p.y += view.y1;
    return p;
  }

  if (picture.relative)
  {
    p.x *= source.Width();
    p.y *= source.Height();
    p.width *= source.Width();
    p.height *= source.Height();
  }
  const float scaleX = dest.Width() / source.Width();
  const float scaleY = dest.Height() / source.Height();
  p.x = p.x * scaleX + dest.x1;
  p.y = p.y * scaleY + dest.y1;
  p.width *= scaleX;
  p.height *= scaleY;
  p.depthScale = scaleX;
  return p;
}
} // namespace OVERLAY
