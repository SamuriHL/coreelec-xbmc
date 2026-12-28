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
  EXPECT_FALSE(subtitle.Clone()->m_isPackedEye);
  subtitle.m_isPackedEye = true;
  EXPECT_TRUE(subtitle.Clone()->m_isPackedEye);
  EXPECT_TRUE(CDVDOverlayImage(subtitle, 0, 0, 0, 0).m_isSubtitle);

  CDVDOverlaySpu spu;
  EXPECT_FALSE(spu.m_isSubtitle);
  spu.m_isSubtitle = true;
  EXPECT_TRUE(CDVDOverlaySpu(spu).m_isSubtitle);
}

namespace
{
void ExpectScaled(const std::vector<CRect>& visible,
                  const CRect& view,
                  const SPictureLook& look,
                  const std::vector<CRect>& expected)
{
  const std::vector<SPictureScale> scales = AdjustSubtitlePictures(visible, view, look);
  ASSERT_EQ(scales.size(), expected.size());
  for (size_t i = 0; i < expected.size(); i++)
  {
    const CRect r = scales[i].Apply(visible[i]);
    EXPECT_NEAR(r.x1, expected[i].x1, 0.01f) << i;
    EXPECT_NEAR(r.y1, expected[i].y1, 0.01f) << i;
    EXPECT_NEAR(r.x2, expected[i].x2, 0.01f) << i;
    EXPECT_NEAR(r.y2, expected[i].y2, 0.01f) << i;
  }
}
} // namespace

TEST(TestOverlayPlacement, DialogueKeepsItsBottomEdge)
{
  ExpectScaled({CRect(480, 900, 1440, 1010)}, SCREEN, {0.5f}, {CRect(720, 955, 1200, 1010)});
  ExpectScaled({CRect(480, 900, 1440, 1010)}, SCREEN, {1.5f}, {CRect(240, 845, 1680, 1010)});
}

TEST(TestOverlayPlacement, SignKeepsItsTopEdge)
{
  ExpectScaled({CRect(800, 60, 1000, 100)}, SCREEN, {1.5f}, {CRect(750, 60, 1050, 120)});
}

TEST(TestOverlayPlacement, CaptionLinesScaleAsOne)
{
  ExpectScaled({CRect(600, 880, 1320, 930), CRect(700, 950, 1220, 1000)}, SCREEN, {0.5f},
               {CRect(780, 940, 1140, 965), CRect(830, 975, 1090, 1000)});
}

TEST(TestOverlayPlacement, SignAndDialogueScaleApart)
{
  ExpectScaled({CRect(800, 60, 1000, 100), CRect(), CRect(480, 900, 1440, 1010)}, SCREEN, {0.5f},
               {CRect(850, 60, 950, 80), CRect(), CRect(720, 955, 1200, 1010)});
}

TEST(TestOverlayPlacement, PicturesThatWouldMeetScaleAsOne)
{
  // side by side, 20 apart: at 150 % each would cover the other's edge
  const std::vector<CRect> speakers{CRect(400, 900, 900, 960), CRect(920, 900, 1420, 960)};
  const auto scales = AdjustSubtitlePictures(speakers, SCREEN, {1.5f});
  EXPECT_NEAR(scales[1].Apply(speakers[1]).x1 - scales[0].Apply(speakers[0]).x2, 30.0f, 0.01f);
}

TEST(TestOverlayPlacement, EnlargedPictureStaysOnTheScreen)
{
  // too wide for 150 %: as large as fits
  ExpectScaled({CRect(160, 900, 1760, 1000)}, SCREEN, {1.5f}, {CRect(0, 880, 1920, 1000)});
  // at the left edge: moved in
  ExpectScaled({CRect(20, 900, 420, 1000)}, SCREEN, {1.5f}, {CRect(0, 850, 600, 1000)});
}

TEST(TestOverlayPlacement, FullSizeChangesNothing)
{
  // also where the picture was authored partly outside the view
  for (const CRect& r : {CRect(480, 900, 1440, 1010), CRect(-40, 1000, 400, 1100)})
    ExpectScaled({r}, SCREEN, {1.0f}, {r});
}

TEST(TestOverlayPlacement, PlacementFollowsTheScaledRect)
{
  // the plane scales the visible box, the renderer the whole bitmap's placement
  const CDVDOverlayImage o = Image(480, 900, 960, 110, 1920, 1080);
  const CRect source(0, 0, 3840, 2160);
  const SPicturePlacement placed =
      PlacePicture(GetPictureGeometry(o, source), source, SCREEN, SCREEN);
  const CRect box(500, 910, 1400, 1000);
  const SPictureScale s = AdjustSubtitlePictures({box}, SCREEN, {0.7f})[0];
  const CRect all = s.Apply(placed).Rect();
  const CRect expected = s.Apply(placed.Rect());
  EXPECT_NEAR(all.x1, expected.x1, 0.01f);
  EXPECT_NEAR(all.y1, expected.y1, 0.01f);
  EXPECT_NEAR(all.x2, expected.x2, 0.01f);
  EXPECT_NEAR(all.y2, expected.y2, 0.01f);
}

TEST(TestOverlayPlacement, DialogueMovesAndSignsStay)
{
  const CRect sign(800, 60, 1000, 100);
  const CRect dialogue(480, 900, 1440, 1010);
  ExpectScaled({sign, dialogue}, SCREEN, {1.0f, 0.1f}, {sign, CRect(480, 792, 1440, 902)});
  ExpectScaled({sign, dialogue}, SCREEN, {1.0f, -0.05f}, {sign, CRect(480, 954, 1440, 1064)});
  // smaller and higher
  ExpectScaled({sign, dialogue}, SCREEN, {0.5f, 0.1f},
               {CRect(850, 60, 950, 80), CRect(720, 847, 1200, 902)});
}

TEST(TestOverlayPlacement, MovedDialogueStaysOnTheScreen)
{
  ExpectScaled({CRect(480, 900, 1440, 1010)}, SCREEN, {1.0f, -0.2f}, {CRect(480, 970, 1440, 1080)});
  // authored partly outside: not brought back, and no further out
  ExpectScaled({CRect(480, 1000, 1440, 1100)}, SCREEN, {1.0f, -0.2f},
               {CRect(480, 1000, 1440, 1100)});
}

TEST(TestOverlayPlacement, MovedDialogueStopsAtASign)
{
  const CRect sign(700, 440, 1200, 500);
  ExpectScaled({sign, CRect(480, 900, 1440, 1000)}, SCREEN, {1.0f, 0.5f},
               {sign, CRect(480, 500, 1440, 600)});
  // beside it: nothing in the way
  ExpectScaled({CRect(20, 440, 400, 500), CRect(480, 900, 1440, 1000)}, SCREEN, {1.0f, 0.5f},
               {CRect(20, 440, 400, 500), CRect(480, 360, 1440, 460)});
}

TEST(TestOverlayPlacement, PicturesOfTheLowerHalfMoveTogether)
{
  ExpectScaled({CRect(100, 600, 400, 640), CRect(480, 900, 1440, 1000)}, SCREEN, {1.0f, 0.1f},
               {CRect(100, 492, 400, 532), CRect(480, 792, 1440, 892)});
}
