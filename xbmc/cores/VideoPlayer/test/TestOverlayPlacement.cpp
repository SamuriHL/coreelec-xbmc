/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayImage.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlaySpu.h"
#include "cores/VideoPlayer/VideoRenderers/OverlayPlacement.h"

#include <gtest/gtest.h>

using namespace OVERLAY;

namespace
{
CDVDOverlayImage Image(int x, int y, int width, int height, int canvasWidth, int canvasHeight)
{
  CDVDOverlayImage o;
  o.x = x;
  o.y = y;
  o.width = width;
  o.height = height;
  o.source_width = canvasWidth;
  o.source_height = canvasHeight;
  return o;
}

void ExpectRect(const CDVDOverlayImage& o,
                const CRect& source,
                const CRect& dest,
                const CRect& view,
                const CRect& expected)
{
  const CRect r = PlacePicture(GetPictureGeometry(o, source), source, dest, view).Rect();
  EXPECT_NEAR(r.x1, expected.x1, 0.01f);
  EXPECT_NEAR(r.y1, expected.y1, 0.01f);
  EXPECT_NEAR(r.x2, expected.x2, 0.01f);
  EXPECT_NEAR(r.y2, expected.y2, 0.01f);
}

const CRect SCREEN(0, 0, 1920, 1080);
} // namespace

TEST(TestOverlayPlacement, FullFrameVideoKeepsAuthoredPosition)
{
  ExpectRect(Image(500, 900, 920, 100, 1920, 1080), CRect(0, 0, 3840, 2160), SCREEN, SCREEN,
             CRect(500, 900, 1420, 1000));
}

TEST(TestOverlayPlacement, CroppedVideoUsesTheScreen)
{
  ExpectRect(Image(500, 900, 920, 100, 1920, 1080), CRect(0, 0, 3840, 1600),
             CRect(0, 140, 1920, 940), SCREEN, CRect(500, 900, 1420, 1000));
}

TEST(TestOverlayPlacement, SquareCanvasIsStretchedWithTheVideo)
{
  ExpectRect(Image(72, 480, 576, 48, 720, 576), CRect(0, 0, 1920, 1080), SCREEN, SCREEN,
             CRect(192, 900, 1728, 990));
}

TEST(TestOverlayPlacement, NoCanvasIsInVideoPixels)
{
  ExpectRect(Image(100, 400, 520, 40, 0, 0), CRect(0, 0, 720, 480), CRect(240, 0, 1680, 1080),
             SCREEN, CRect(440, 900, 1480, 990));
}

TEST(TestOverlayPlacement, SubtitleMarkerSurvivesCopies)
{
  CDVDOverlayImage menu = Image(0, 0, 0, 0, 1920, 1080);
  menu.bForced = true;
  EXPECT_FALSE(menu.m_isSubtitle);

  CDVDOverlayImage subtitle = Image(0, 0, 0, 0, 1920, 1080);
  subtitle.m_isSubtitle = true;
  EXPECT_TRUE(subtitle.Clone()->m_isSubtitle);
  EXPECT_TRUE(CDVDOverlayImage(subtitle, 0, 0, 0, 0).m_isSubtitle);

  CDVDOverlaySpu spu;
  EXPECT_FALSE(spu.m_isSubtitle);
  spu.m_isSubtitle = true;
  EXPECT_TRUE(CDVDOverlaySpu(spu).m_isSubtitle);
}
