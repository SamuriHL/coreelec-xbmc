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

CRect SPictureScale::Apply(const CRect& r) const
{
  return CRect(r.x1 * scale + dx, r.y1 * scale + dy, r.x2 * scale + dx, r.y2 * scale + dy);
}

SPicturePlacement SPictureScale::Apply(SPicturePlacement p) const
{
  p.x = p.x * scale + dx;
  p.y = p.y * scale + dy;
  p.width *= scale;
  p.height *= scale;
  return p;
}

namespace
{
struct SGroup
{
  std::vector<size_t> members;
  CRect box;
  SPictureScale scale;
};

bool Overlap(const CRect& a, const CRect& b)
{
  return a.x1 < b.x2 && b.x1 < a.x2 && a.y1 < b.y2 && b.y1 < a.y2;
}

//! two lines of one caption: above each other, no further apart than a line is high
bool SameCaption(const CRect& a, const CRect& b)
{
  const float gap = std::max(a.y1, b.y1) - std::min(a.y2, b.y2);
  return a.x1 < b.x2 && b.x1 < a.x2 && gap <= std::min(a.Height(), b.Height());
}

CRect Around(const CRect& a, const CRect& b)
{
  return CRect(std::min(a.x1, b.x1), std::min(a.y1, b.y1), std::max(a.x2, b.x2),
               std::max(a.y2, b.y2));
}

bool InLowerHalf(const CRect& box, const CRect& view)
{
  return box.y1 + box.y2 >= view.y1 + view.y2;
}

SPictureScale ScaleGroup(const CRect& box, const CRect& view, float scale)
{
  // authored partly outside: it may stay as far out as it was
  const CRect bounds = Around(view, box);
  SPictureScale s;
  s.scale = std::min({scale, bounds.Width() / box.Width(), bounds.Height() / box.Height()});
  s.dx = (box.x1 + box.x2) * 0.5f * (1.0f - s.scale);
  s.dy = (InLowerHalf(box, view) ? box.y2 : box.y1) * (1.0f - s.scale);
  const CRect r = s.Apply(box);
  s.dx += std::max(bounds.x1 - r.x1, 0.0f) - std::max(r.x2 - bounds.x2, 0.0f);
  s.dy += std::max(bounds.y1 - r.y1, 0.0f) - std::max(r.y2 - bounds.y2, 0.0f);
  return s;
}

//! as far as every picture of the lower half can go
float DialogueMove(const std::vector<SGroup>& groups, const CRect& view, float up)
{
  float dy = -up * view.Height();
  for (const SGroup& group : groups)
  {
    if (!InLowerHalf(group.box, view))
      continue;
    const CRect r = group.scale.Apply(group.box);
    if (dy > 0.0f)
    {
      dy = std::min(dy, std::max(view.y2 - r.y2, 0.0f));
      continue;
    }
    dy = std::max(dy, std::min(view.y1 - r.y1, 0.0f));
    for (const SGroup& other : groups)
    {
      const CRect o = other.scale.Apply(other.box);
      if (!InLowerHalf(other.box, view) && o.x1 < r.x2 && r.x1 < o.x2)
        dy = std::max(dy, std::min(o.y2 - r.y1, 0.0f));
    }
  }
  return dy;
}
} // namespace

std::vector<SPictureScale> AdjustSubtitlePictures(const std::vector<CRect>& visible,
                                                  const CRect& view,
                                                  const SPictureLook& look)
{
  std::vector<SPictureScale> scales(visible.size());
  std::vector<SGroup> groups;
  for (size_t i = 0; i < visible.size(); i++)
    if (!visible[i].IsEmpty())
      groups.push_back({{i}, visible[i], ScaleGroup(visible[i], view, look.scale)});

  // also joined: groups that only meet once scaled
  for (bool joined = true; joined;)
  {
    joined = false;
    for (size_t a = 0; a < groups.size() && !joined; a++)
      for (size_t b = a + 1; b < groups.size() && !joined; b++)
      {
        SGroup& to = groups[a];
        const SGroup& from = groups[b];
        if (!SameCaption(to.box, from.box) &&
            !Overlap(to.scale.Apply(to.box), from.scale.Apply(from.box)))
          continue;
        to.members.insert(to.members.end(), from.members.begin(), from.members.end());
        to.box = Around(to.box, from.box);
        to.scale = ScaleGroup(to.box, view, look.scale);
        groups.erase(groups.begin() + static_cast<long>(b));
        joined = true;
      }
  }

  const float dy = DialogueMove(groups, view, look.up);
  for (SGroup& group : groups)
    if (InLowerHalf(group.box, view))
      group.scale.dy += dy;

  for (const SGroup& group : groups)
    for (const size_t i : group.members)
      scales[i] = group.scale;
  return scales;
}
} // namespace OVERLAY
