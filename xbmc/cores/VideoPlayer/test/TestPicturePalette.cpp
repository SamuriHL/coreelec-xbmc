/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayImage.h"
#include "cores/VideoPlayer/VideoRenderers/OverlayRendererUtil.h"

#include <cmath>

#include <gtest/gtest.h>

using namespace OVERLAY;

namespace
{
uint32_t Pack(uint32_t a, uint32_t r, uint32_t g, uint32_t b)
{
  return (a << PIXEL_ASHIFT) | (r << PIXEL_RSHIFT) | (g << PIXEL_GSHIFT) | (b << PIXEL_BSHIFT);
}

uint32_t Red(uint32_t px)
{
  return (px >> PIXEL_RSHIFT) & 0xff;
}

CDVDOverlayImage Image(std::vector<uint32_t> palette, bool hdr)
{
  CDVDOverlayImage o;
  o.palette = std::move(palette);
  o.m_isHDROverlay = hdr;
  return o;
}
} // namespace

TEST(TestPicturePalette, HalfTheLightInSrgb)
{
  std::vector<uint32_t> palette{Pack(255, 255, 255, 255), Pack(128, 0, 0, 0)};
  DimPalette(palette, 0.5f, false);
  EXPECT_EQ(palette[0], Pack(255, 188, 188, 188));
  EXPECT_EQ(palette[1], Pack(128, 0, 0, 0));
}

TEST(TestPicturePalette, ScalesTheLightInPq)
{
  for (const float light : {0.1f, 0.5f, 0.95f})
    for (uint32_t code = 60; code < 256; code++)
    {
      std::vector<uint32_t> palette{Pack(255, code, code, code)};
      DimPalette(palette, light, true);
      const float wanted = DecodePQ(code / 255.0f) * light;
      const float out = static_cast<float>(Red(palette[0]));
      // to the nearest code
      EXPECT_LE(DecodePQ((out - 0.51f) / 255.0f), wanted) << code;
      EXPECT_GE(DecodePQ((out + 0.51f) / 255.0f), wanted) << code;
    }
}

TEST(TestPicturePalette, PqBlackStaysBlack)
{
  std::vector<uint32_t> palette{Pack(255, 0, 0, 0)};
  DimPalette(palette, 0.1f, true);
  EXPECT_EQ(palette[0], Pack(255, 0, 0, 0));
}

TEST(TestPicturePalette, AsAuthoredIsOnlyConverted)
{
  std::vector<uint32_t> source;
  for (uint32_t i = 0; i < 256; i++)
    source.push_back(Pack(i, i, 255 - i, (i * 7) & 0xff));
  EXPECT_EQ(PicturePalette(Image(source, false), 1.0f, false, false), source);
  EXPECT_EQ(PicturePalette(Image(source, true), 1.0f, false, false), source);

  std::vector<uint32_t> srgb = source;
  ConvertPQPaletteToSRGB(srgb);
  EXPECT_EQ(PicturePalette(Image(source, true), 1.0f, true, false), srgb);
  std::vector<uint32_t> hlg = source;
  ConvertPQPaletteToHLG(hlg);
  EXPECT_EQ(PicturePalette(Image(source, true), 1.0f, false, true), hlg);
}

TEST(TestPicturePalette, HdrOnSdrOutputDimsFromWhite)
{
  // 1000 cd/m2 is white in SDR; half its light must not still be white
  const CDVDOverlayImage o = Image({Pack(255, 192, 192, 192)}, true);
  EXPECT_EQ(Red(PicturePalette(o, 1.0f, true, false)[0]), 255u);
  EXPECT_EQ(Red(PicturePalette(o, 0.5f, true, false)[0]), 188u);
}

TEST(TestPicturePalette, EveryStepIsDarker)
{
  for (const bool hdr : {false, true})
    for (const bool toSrgb : {false, true})
      for (const bool toHlg : {false, true})
      {
        if (!hdr && (toSrgb || toHlg))
          continue;
        const CDVDOverlayImage o = Image({Pack(255, 150, 150, 150)}, hdr);
        uint32_t last = 256;
        for (int percent = 100; percent >= 10; percent -= 5)
        {
          const uint32_t red = Red(PicturePalette(o, percent / 100.0f, toSrgb, toHlg)[0]);
          EXPECT_LT(red, last) << hdr << toSrgb << toHlg << " " << percent;
          last = red;
        }
      }
}

TEST(TestPicturePalette, SubtitleWhiteUnderTheGuiWhite)
{
  // the encode takes sRGB white to the GUI's peak: dimmed by this, to the subtitles' own
  EXPECT_EQ(SdrSubtitleLight(0.58f, 0.58f), 1.0f);
  EXPECT_EQ(SdrSubtitleLight(0.70f, 0.58f), 1.0f);
  EXPECT_NEAR(SdrSubtitleLight(0.44f, 0.58f) * DecodePQ(0.58f), DecodePQ(0.44f), 1e-6f);

}

TEST(TestPicturePalette, SubtitleWithItsOwnWhiteInPQ)
{
  // white and grey stay neutral, white is the peak's code, transparent black stays black
  std::vector<uint32_t> colours{Pack(255, 255, 255, 255), Pack(255, 128, 128, 128),
                                Pack(0, 0, 0, 0), Pack(200, 255, 0, 0)};
  ConvertSRGBToPQ(colours, 0.58f);
  EXPECT_EQ(colours[0], Pack(255, 148, 148, 148));
  EXPECT_LT(Red(colours[1]), 148u);
  EXPECT_EQ(Red(colours[1]), (colours[1] >> PIXEL_BSHIFT) & 0xff);
  EXPECT_EQ(colours[2], 0u);
  // BT.709 red is inside BT.2020: some green in it
  EXPECT_LT(Red(colours[3]), 148u);
  EXPECT_GT((colours[3] >> PIXEL_GSHIFT) & 0xff, 0u);
  EXPECT_EQ((colours[3] >> PIXEL_ASHIFT) & 0xff, 200u);

  // black is the lowest code of PQ
  std::vector<uint32_t> black{Pack(255, 0, 0, 0)};
  ConvertSRGBToPQ(black, 0.58f);
  EXPECT_EQ(black[0], Pack(255, 0, 0, 0));

  SQuads quads;
  SQuad quad{};
  quad.r = quad.g = quad.b = 255;
  quad.a = 40;
  quads.quad.push_back(quad);
  ConvertQuadsToHDR(quads, 0.72f, false, true);
  EXPECT_EQ(quads.quad[0].r, 16 + (184 * 219 + 127) / 255);
  EXPECT_EQ(quads.quad[0].a, 40);
}
