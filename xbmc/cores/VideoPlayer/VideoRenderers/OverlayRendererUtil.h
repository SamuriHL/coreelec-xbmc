/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <stdint.h>
#include <stdlib.h>
#include <vector>

class CDVDOverlayImage;
class CDVDOverlaySpu;
class CDVDOverlaySSA;
typedef struct ass_image ASS_Image;

namespace OVERLAY
{

struct SQuad
{
  int u, v;
  unsigned char r, g, b, a;
  int x, y;
  int w, h;
};

struct SQuads
{
  int size_x{0};
  int size_y{0};
  std::vector<uint8_t> texture;
  std::vector<SQuad> quad;
};

//! True when a PQ overlay palette (isHDROverlay) must be converted to sRGB
//! for the surface it will be drawn into.
bool ShouldConvertPQPaletteToSRGB(bool isHDROverlay);

//! True when a PQ overlay (isHDROverlay) goes into an HDR composite that
//! encodes to HLG (CWinSystemBase::GuiCompositeIsHlg): converted PQ -> HLG
//! once, as the composite's "already in the output encoding" input needs.
bool ShouldConvertPQPaletteToHLG(bool isHDROverlay);

//! Converts a PGS palette (CDVDOverlayImage::palette - PIXEL_A/R/G/BSHIFT-
//! packed, see PlatformDefs.h) in place from BT.2020 ST.2084 (PQ) to
//! BT.709/sRGB, with reference white (203 nits, ITU-R BT.2408) mapped to
//! sRGB white and brighter colours scaled down to it, hue kept. Alpha is
//! untouched.
void ConvertPQPaletteToSRGB(std::vector<uint32_t>& palette);

//! Converts a PGS palette in place from BT.2020 ST.2084 (PQ) to BT.2020 HLG
//! (ARIB STD-B67): the ITU-R BT.2408 display-light transcode at the BT.2100
//! HLG reference display (1000 cd/m2, system gamma 1.2), the reference the
//! GUI composite's HLG encode uses. A colour above that peak, or one whose
//! scene light leaves the HLG range, is scaled down until its brightest
//! channel fits, hue kept. Alpha is untouched.
void ConvertPQPaletteToHLG(std::vector<uint32_t>& palette);

//! Scales the light of a straight-alpha palette (0 < light <= 1), as PQ or sRGB codes. Hue and
//! alpha are kept.
void DimPalette(std::vector<uint32_t>& palette, float light, bool pq);

//! What SDR-authored subtitles are dimmed by when they are encoded with the GUI's white, for
//! white at their own peak (both PQ codes). 1 at the most: nothing is brighter than that white.
float SdrSubtitleLight(float subtitlePeak, float guiPeak);

//! sRGB colours to BT.2020 PQ, as the GUI's composite encodes them; peak: the PQ code of white
void ConvertSRGBToPQ(std::vector<uint32_t>& colours, float peak);
//! an SDR-authored picture to one made for HDR
void ConvertImageToPQ(CDVDOverlayImage& o, float peak);
//! the colours of libass output, as they go to an HDR output
void ConvertQuadsToHDR(SQuads& quads, float peak, bool hlg, bool limited);

//! The palette of a picture as it goes to the output: the user's brightness, and the one
//! conversion of a PQ-authored palette (none, to sRGB or to HLG).
std::vector<uint32_t> PicturePalette(const CDVDOverlayImage& o,
                                     float light,
                                     bool toSrgb,
                                     bool toHlg);

//! PQ code value (0-1) to linear light (1.0 == 10000 nits): the decode
//! ConvertPQPaletteToSRGB runs per channel. Exported so that a GPU version of
//! that conversion (the Amlogic graphics plane's pass 1) builds its table from
//! these very float steps rather than a copy of them.
float DecodePQ(float x);

//! paletteOverride, when non-null, is used in place of o.palette - e.g.
//! a palette already converted by ConvertPQPaletteToSRGB() above. o.pixels
//! (the per-pixel palette indices) is always taken from o itself either way.
void convert_rgba(const CDVDOverlayImage& o,
                  bool mergealpha,
                  std::vector<uint32_t>& rgba,
                  const std::vector<uint32_t>* paletteOverride = nullptr);
void convert_rgba(const CDVDOverlaySpu& o,
                  bool mergealpha,
                  int& min_x,
                  int& max_x,
                  int& min_y,
                  int& max_y,
                  std::vector<uint32_t>& rgba,
                  float light = 1.0f);

//! Premultiplies (mergealpha) and packs up to 256 palette entries into lut;
//! entries past the palette are transparent.
void BuildRGBALut(const std::vector<uint32_t>& palette, bool mergealpha, uint32_t lut[256]);

//! Converts a rectangle of 8-bit palette indices through lut into dst,
//! which is width * height texels without row padding.
void ConvertIndices(
    const uint8_t* src, int stride, int width, int height, const uint32_t lut[256], uint32_t* dst);

//! Finds the box [x0, x1) x [y0, y1) around the indices whose lut entry is
//! not fully transparent (0), grown by one transparent texel so that linear
//! filtering at its edges is unchanged. A bitmap with nothing visible gives
//! a 1x1 box.
void FindVisibleBox(const uint8_t* src,
                    int stride,
                    int width,
                    int height,
                    const uint32_t lut[256],
                    int& x0,
                    int& y0,
                    int& x1,
                    int& y1);

bool convert_quad(ASS_Image* images, SQuads& quads, int max_x);
//! convert_quad's quads, empty when it gives none
SQuads QuadsOf(ASS_Image* images, int max_x);
int GetStereoscopicDepth(int subtitleDepth);

} // namespace OVERLAY
