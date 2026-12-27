/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "OverlayRendererUtil.h"

#include "ServiceBroker.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayImage.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlaySSA.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlaySpu.h"
#include "cores/VideoPlayer/PQGraphicsTransform.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/DisplayInfo.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"
#if defined(HAS_LIBAMCODEC)
#include "windowing/amlogic/ThreadRole.h"
#else
#define MAINCOUPLING(what) static_cast<void>(0)
#endif

#include <algorithm>
#include <cmath>
#include <cstring>

namespace OVERLAY
{

static uint32_t build_rgba(int a, int r, int g, int b, bool mergealpha)
{
  if(mergealpha)
    return      a        << PIXEL_ASHIFT
         | (r * a / 255) << PIXEL_RSHIFT
         | (g * a / 255) << PIXEL_GSHIFT
         | (b * a / 255) << PIXEL_BSHIFT;
  else
    return a << PIXEL_ASHIFT
         | r << PIXEL_RSHIFT
         | g << PIXEL_GSHIFT
         | b << PIXEL_BSHIFT;
}

#define clamp(x) (x) > 255.0 ? 255 : ((x) < 0.0 ? 0 : (int)(x + 0.5))
static uint32_t build_rgba(const int yuv[3], int alpha, bool mergealpha)
{
  int    a = alpha + ( (alpha << 4) & 0xff );
  double r = 1.164 * (yuv[0] - 16)                          + 1.596 * (yuv[2] - 128);
  double g = 1.164 * (yuv[0] - 16) - 0.391 * (yuv[1] - 128) - 0.813 * (yuv[2] - 128);
  double b = 1.164 * (yuv[0] - 16) + 2.018 * (yuv[1] - 128);
  return build_rgba(a, clamp(r), clamp(g), clamp(b), mergealpha);
}
#undef clamp

void BuildRGBALut(const std::vector<uint32_t>& palette, bool mergealpha, uint32_t lut[256])
{
  std::fill(lut, lut + 256, 0);
  for (size_t i = 0; i < palette.size() && i < 256; i++)
    lut[i] = build_rgba((palette[i] >> PIXEL_ASHIFT) & 0xff, (palette[i] >> PIXEL_RSHIFT) & 0xff,
                        (palette[i] >> PIXEL_GSHIFT) & 0xff, (palette[i] >> PIXEL_BSHIFT) & 0xff,
                        mergealpha);
}

void ConvertIndices(
    const uint8_t* src, int stride, int width, int height, const uint32_t lut[256], uint32_t* dst)
{
  for (int y = 0; y < height; y++, src += stride)
    for (int x = 0; x < width; x++)
      *dst++ = lut[src[x]];
}

void FindVisibleBox(const uint8_t* src,
                    int stride,
                    int width,
                    int height,
                    const uint32_t lut[256],
                    int& x0,
                    int& y0,
                    int& x1,
                    int& y1)
{
  bool clear[256];
  for (int i = 0; i < 256; i++)
    clear[i] = lut[i] == 0;

  x0 = width;
  y0 = height;
  x1 = 0;
  y1 = 0;
  for (int y = 0; y < height; y++, src += stride)
  {
    int left = 0;
    if (clear[0])
    {
      // skip runs of transparent index 0 a word at a time
      for (uint64_t word = 0; left + 8 <= width; left += 8)
      {
        std::memcpy(&word, src + left, 8);
        if (word)
          break;
      }
    }
    while (left < width && clear[src[left]])
      left++;
    if (left == width)
      continue;

    int right = width - 1;
    while (clear[src[right]])
      right--;

    x0 = std::min(x0, left);
    x1 = std::max(x1, right + 1);
    y0 = std::min(y0, y);
    y1 = y + 1;
  }

  if (x1 == 0)
  {
    x0 = y0 = 0;
    x1 = y1 = 1;
    return;
  }

  x0 = std::max(x0 - 1, 0);
  y0 = std::max(y0 - 1, 0);
  x1 = std::min(x1 + 1, width);
  y1 = std::min(y1 + 1, height);
}

void convert_rgba(const CDVDOverlayImage& o,
                  bool mergealpha,
                  std::vector<uint32_t>& rgba,
                  const std::vector<uint32_t>* paletteOverride)
{
  const std::vector<uint32_t>& srcPalette = paletteOverride ? *paletteOverride : o.palette;

  uint32_t palette[256] = {};
  for (size_t i = 0; i < srcPalette.size(); i++)
    palette[i] = build_rgba(
        (srcPalette[i] >> PIXEL_ASHIFT) & 0xff, (srcPalette[i] >> PIXEL_RSHIFT) & 0xff,
        (srcPalette[i] >> PIXEL_GSHIFT) & 0xff, (srcPalette[i] >> PIXEL_BSHIFT) & 0xff, mergealpha);

  for (int row = 0; row < o.height; row++)
    for (int col = 0; col < o.width; col++)
      rgba[row * o.width + col] = palette[o.pixels[row * o.linesize + col]];
}

void convert_rgba(const CDVDOverlaySpu& o,
                  bool mergealpha,
                  int& min_x,
                  int& max_x,
                  int& min_y,
                  int& max_y,
                  std::vector<uint32_t>& rgba,
                  float light)
{
  uint32_t palette[256] = {};
  if (light < 1.0f)
  {
    std::vector<uint32_t> dimmed(8);
    for (int i = 0; i < 4; i++)
    {
      dimmed[i] = build_rgba(o.color[i], o.alpha[i], false);
      dimmed[i + 4] = build_rgba(o.highlight_color[i], o.highlight_alpha[i], false);
    }
    DimPalette(dimmed, light, false);
    BuildRGBALut(dimmed, mergealpha, palette);
  }
  else
  {
    for (int i = 0; i < 4; i++)
    {
      palette[i] = build_rgba(o.color[i], o.alpha[i], mergealpha);
      palette[i + 4] = build_rgba(o.highlight_color[i], o.highlight_alpha[i], mergealpha);
    }
  }

  uint32_t  color;
  uint32_t* trg;
  uint16_t* src;

  int len, idx, draw;

  int btn_x_start = 0
    , btn_x_end   = 0
    , btn_y_start = 0
    , btn_y_end   = 0;

  if (o.bForced)
  {
    btn_x_start = o.crop_i_x_start - o.x;
    btn_x_end = o.crop_i_x_end - o.x;
    btn_y_start = o.crop_i_y_start - o.y;
    btn_y_end = o.crop_i_y_end - o.y;
  }

  min_x = o.width;
  max_x = 0;
  min_y = o.height;
  max_y = 0;

  trg = rgba.data();
  src = (uint16_t*)o.result;

  for (int y = 0; y < o.height; y++)
  {
    for (int x = 0; x < o.width; x += len)
    {
      /* Get the RLE part, then draw the line */
      idx = *src & 0x3;
      len = *src++ >> 2;

      while( len > 0 )
      {
        draw  = len;
        color = palette[idx];

        if (y >= btn_y_start && y <= btn_y_end)
        {
          if     ( x <  btn_x_start && x + len >= btn_x_start) // starts outside
            draw = btn_x_start - x;
          else if( x >= btn_x_start && x       <= btn_x_end)   // starts inside
          {
            color = palette[idx + 4];
            draw  = btn_x_end - x + 1;
          }
        }
        /* make sure we are not requested to draw to far */
        /* that part will be taken care of in next pass */
        if( draw > len )
          draw = len;

        /* calculate cropping */
        if(color & 0xff000000)
        {
          if(x < min_x)
            min_x = x;
          if(y < min_y)
            min_y = y;
          if(x + draw > max_x)
            max_x = x + draw;
          if(y + 1    > max_y)
            max_y = y + 1;
        }

        for(int i = 0; i < draw; i++)
          trg[x + i] = color;

        len -= draw;
        x   += draw;
      }
    }
    trg += o.width;
  }

  /* if nothing visible, just output a dummy pixel */
  if(max_x <= min_x
  || max_y <= min_y)
  {
    max_y = max_x = 1;
    min_y = min_x = 0;
  }
}

SQuads QuadsOf(ASS_Image* images, int max_x)
{
  SQuads quads;
  if (!convert_quad(images, quads, max_x))
    return SQuads();
  return quads;
}

bool convert_quad(ASS_Image* images, SQuads& quads, int max_x)
{
  ASS_Image* img;
  int count = 0;

  if (!images)
    return false;

  // first calculate how many glyph we have and the total x length

  for(img = images; img; img = img->next)
  {
    // fully transparent or width or height is 0 -> not displayed
    if((img->color & 0xff) == 0xff || img->w == 0 || img->h == 0)
      continue;

    quads.size_x += img->w + 1;
    count++;
  }

  if (count == 0)
    return false;

  if (quads.size_x > max_x)
    quads.size_x = max_x;

  int curr_x = 0;
  int curr_y = 0;

  // calculate the y size of the texture

  for(img = images; img; img = img->next)
  {
    if((img->color & 0xff) == 0xff || img->w == 0 || img->h == 0)
      continue;

    // check if we need to split to new line
    if (curr_x + img->w >= quads.size_x)
    {
      quads.size_y += curr_y + 1;
      curr_x = 0;
      curr_y = 0;
    }

    curr_x += img->w + 1;

    if (img->h > curr_y)
      curr_y = img->h;
  }

  quads.size_y += curr_y + 1;

  // allocate space for the glyph positions and texturedata
  quads.quad.resize(count);
  quads.texture.resize(quads.size_x * quads.size_y);

  SQuad* v = quads.quad.data();
  uint8_t* data = quads.texture.data();

  int y = 0;

  curr_x = 0;
  curr_y = 0;

  for (img = images; img; img = img->next)
  {
    if ((img->color & 0xff) == 0xff || img->w == 0 || img->h == 0)
      continue;

    unsigned int color = img->color;
    unsigned int alpha = (color & 0xff);

    if (curr_x + img->w >= quads.size_x)
    {
      curr_y += y + 1;
      curr_x = 0;
      y = 0;
      data = quads.texture.data() + curr_y * quads.size_x;
    }

    unsigned int r = ((color >> 24) & 0xff);
    unsigned int g = ((color >> 16) & 0xff);
    unsigned int b = ((color >> 8 ) & 0xff);

    v->a = 255 - alpha;
    v->r = r;
    v->g = g;
    v->b = b;

    v->u = curr_x;
    v->v = curr_y;

    v->x = img->dst_x;
    v->y = img->dst_y;

    v->w = img->w;
    v->h = img->h;

    v++;

    for (int i = 0; i < img->h; i++)
      memcpy(data + quads.size_x * i, img->bitmap + img->stride * i, img->w);

    if (img->h > y)
      y = img->h;

    curr_x += img->w + 1;
    data   += img->w + 1;
  }
  return true;
}

bool ShouldConvertPQPaletteToSRGB(bool isHDROverlay)
{
  if (!isHDROverlay)
    return false;

  // Convert to sRGB unless the overlay is going to a PQ destination: the HDR
  // composite, a GUI plane read as PQ without it (GuiPlaneIsPQ), or a GUI
  // layer that is output as an HDR signal. PQ-authored graphics are never
  // taken PQ -> SDR -> PQ.
  //
  // On Amlogic GetEotf() is always SDR, so this converts exactly when the GUI
  // plane is sRGB, where the one conversion into it is the only one:
  //  - HLG output without the kernel's HLG OSD pass-through (osd_hlg_passthrough,
  //    G12B and S6 only): the scalar path; the VPP encodes the sRGB plane to
  //    HLG. Raw PQ cannot be carried in an HLG signal.
  //  - native PQ output on a kernel without osd_pq_passthrough: the VPP's
  //    SDR->PQ encode cannot be turned off there.
  //  - a composite that failed on an unvalidated SoC: today's VPP encode.
  //    (On validated SoCs the plane stays PQ: GuiPlaneIsPQ.)
  //  - a menu-only disc screen at disc start (no renderer): the display is in
  //    the GUI's SDR mode, the DV engage released (CheckMenuOnlyStart).
  // A no-playlist screen in the middle of a session keeps the configured
  // renderer and its composite (the regime is released only when playback
  // ends, CRendererAML::EndRenderSession), so it takes the raw route.
  // An HLG composite is an HDR destination too: the overlay is not taken to
  // sRGB but PQ -> HLG once (ShouldConvertPQPaletteToHLG).
  const CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
  const bool destinationIsPQ = winSystem->IsHdrComposite() || winSystem->GuiPlaneIsPQ() ||
                               winSystem->GetEotf() != KODI::UTILS::Eotf::TRADITIONAL_SDR;
  return !destinationIsPQ;
}

bool ShouldConvertPQPaletteToHLG(bool isHDROverlay)
{
  const CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
  return isHDROverlay && winSystem->IsHdrComposite() && winSystem->GuiCompositeIsHlg();
}

namespace
{
constexpr float ST2084_m1 = 2610.0f / (4096.0f * 4.0f);
constexpr float ST2084_m2 = (2523.0f / 4096.0f) * 128.0f;
constexpr float ST2084_c1 = 3424.0f / 4096.0f;
constexpr float ST2084_c2 = (2413.0f / 4096.0f) * 32.0f;
constexpr float ST2084_c3 = (2392.0f / 4096.0f) * 32.0f;
} // namespace

float DecodePQ(float x)
{
  x = std::clamp(x, 0.0f, 1.0f);
  const float p = std::pow(x, 1.0f / ST2084_m2);
  const float num = std::max(p - ST2084_c1, 0.0f);
  const float den = std::max(ST2084_c2 - ST2084_c3 * p, 1e-6f);
  return std::pow(num / den, 1.0f / ST2084_m1);
}

namespace
{
float LinearToSrgbComponent(float c)
{
  c = std::clamp(c, 0.0f, 1.0f);
  return (c <= 0.0031308f) ? (12.92f * c) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
}
} // namespace

void ConvertPQPaletteToSRGB(std::vector<uint32_t>& palette)
{
  // Linear BT.2020 -> linear BT.709/sRGB primaries, D65 both ends;
  // numerically confirmed to map (1,1,1) to (1,1,1).
  static constexpr float BT2020_TO_709[3][3] = {
      {1.660491002f, -0.587641139f, -0.072849863f},
      {-0.124550474f, 1.132899897f, -0.008349423f},
      {-0.018150763f, -0.100578897f, 1.118729660f},
  };

  constexpr float whiteScale = 10000.0f / 203.0f; // ITU-R BT.2408 reference white

  for (uint32_t& entry : palette)
  {
    const int a = (entry >> PIXEL_ASHIFT) & 0xff;
    const float linearPQ[3] = {
        DecodePQ(((entry >> PIXEL_RSHIFT) & 0xff) / 255.0f) * whiteScale,
        DecodePQ(((entry >> PIXEL_GSHIFT) & 0xff) / 255.0f) * whiteScale,
        DecodePQ(((entry >> PIXEL_BSHIFT) & 0xff) / 255.0f) * whiteScale,
    };

    float linear709[3];
    for (int i = 0; i < 3; i++)
      linear709[i] =
          std::max(BT2020_TO_709[i][0] * linearPQ[0] + BT2020_TO_709[i][1] * linearPQ[1] +
                       BT2020_TO_709[i][2] * linearPQ[2],
                   0.0f);

    // A colour brighter than reference white is scaled down until its
    // brightest channel is white, so its hue is kept.
    const float maxChannel = std::max({linear709[0], linear709[1], linear709[2]});
    if (maxChannel > 1.0f)
      for (float& c : linear709)
        c /= maxChannel;

    const int r = static_cast<int>(LinearToSrgbComponent(linear709[0]) * 255.0f + 0.5f);
    const int g = static_cast<int>(LinearToSrgbComponent(linear709[1]) * 255.0f + 0.5f);
    const int b = static_cast<int>(LinearToSrgbComponent(linear709[2]) * 255.0f + 0.5f);

    entry = (a << PIXEL_ASHIFT) | (r << PIXEL_RSHIFT) | (g << PIXEL_GSHIFT) | (b << PIXEL_BSHIFT);
  }
}

namespace
{
//! ARIB STD-B67 OETF of normalised scene light (0..1)
float HlgOetf(float e)
{
  constexpr float a = 0.17883277f;
  constexpr float b = 0.28466892f;
  constexpr float c = 0.55991073f;
  e = std::clamp(e, 0.0f, 1.0f);
  return e <= 1.0f / 12.0f ? std::sqrt(3.0f * e) : a * std::log(12.0f * e - b) + c;
}
} // namespace

void ConvertPQPaletteToHLG(std::vector<uint32_t>& palette)
{
  // the HLG reference display: 1000 cd/m2 nominal peak, system gamma 1.2 (BT.2100), as
  // CGuiCompositeShaderGLES::CreateLUTs's HLG branch
  constexpr float peakScale = 10000.0f / 1000.0f;
  constexpr float gamma = 1.2f;

  for (uint32_t& entry : palette)
  {
    const int a = (entry >> PIXEL_ASHIFT) & 0xff;
    float display[3] = {
        DecodePQ(((entry >> PIXEL_RSHIFT) & 0xff) / 255.0f) * peakScale,
        DecodePQ(((entry >> PIXEL_GSHIFT) & 0xff) / 255.0f) * peakScale,
        DecodePQ(((entry >> PIXEL_BSHIFT) & 0xff) / 255.0f) * peakScale,
    };

    // brighter than the reference peak: scaled down to it, hue kept
    const float maxDisplay = std::max({display[0], display[1], display[2]});
    if (maxDisplay > 1.0f)
      for (float& d : display)
        d /= maxDisplay;

    // inverse OOTF (BT.2100): scene light = display light * Yd^((1 - gamma) / gamma)
    const float y = 0.2627f * display[0] + 0.6780f * display[1] + 0.0593f * display[2];
    const float k = y > 0.0f ? std::pow(y, (1.0f - gamma) / gamma) : 0.0f;
    float scene[3] = {display[0] * k, display[1] * k, display[2] * k};

    // a saturated colour near the peak can leave the scene range: scaled down, hue kept
    const float maxScene = std::max({scene[0], scene[1], scene[2]});
    if (maxScene > 1.0f)
      for (float& s : scene)
        s /= maxScene;

    const int r = static_cast<int>(HlgOetf(scene[0]) * 255.0f + 0.5f);
    const int g = static_cast<int>(HlgOetf(scene[1]) * 255.0f + 0.5f);
    const int b = static_cast<int>(HlgOetf(scene[2]) * 255.0f + 0.5f);

    entry = (a << PIXEL_ASHIFT) | (r << PIXEL_RSHIFT) | (g << PIXEL_GSHIFT) | (b << PIXEL_BSHIFT);
  }
}

namespace
{
float EncodePQ(float y)
{
  const float p = std::pow(std::clamp(y, 0.0f, 1.0f), ST2084_m1);
  return std::pow((ST2084_c1 + ST2084_c2 * p) / (1.0f + ST2084_c3 * p), ST2084_m2);
}

float SrgbToLinearComponent(float c)
{
  return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}
} // namespace

void DimPalette(std::vector<uint32_t>& palette, float light, bool pq)
{
  for (uint32_t& entry : palette)
  {
    uint32_t out = entry & (0xffu << PIXEL_ASHIFT);
    for (const int shift : {PIXEL_RSHIFT, PIXEL_GSHIFT, PIXEL_BSHIFT})
    {
      const uint32_t code = (entry >> shift) & 0xff;
      if (code == 0)
        continue; // PQ 0 encodes to just above 0
      const float c = code / 255.0f;
      const float dimmed = pq ? EncodePQ(DecodePQ(c) * light)
                              : LinearToSrgbComponent(SrgbToLinearComponent(c) * light);
      out |= static_cast<uint32_t>(dimmed * 255.0f + 0.5f) << shift;
    }
    entry = out;
  }
}

float SdrSubtitleLight(float subtitlePeak, float guiPeak)
{
  if (subtitlePeak >= guiPeak)
    return 1.0f;
  return static_cast<float>(PQGRAPHICS::PeakFromPQCode(subtitlePeak) /
                            PQGRAPHICS::PeakFromPQCode(guiPeak));
}

void ConvertSRGBToPQ(std::vector<uint32_t>& colours, float peak)
{
  static constexpr float BT709_TO_2020[3][3] = {
      {0.627403896f, 0.329283038f, 0.043313066f},
      {0.069097289f, 0.919540395f, 0.011362316f},
      {0.016391439f, 0.088013308f, 0.895595253f},
  };
  const float white = static_cast<float>(PQGRAPHICS::PeakFromPQCode(peak));

  // neighbours are mostly equal in a picture without a palette
  uint32_t lastIn = 0;
  uint32_t lastOut = 0;
  for (uint32_t& entry : colours)
  {
    if (entry == lastIn)
    {
      entry = lastOut;
      continue;
    }
    lastIn = entry;
    const float linear[3] = {SrgbToLinearComponent(((entry >> PIXEL_RSHIFT) & 0xff) / 255.0f),
                             SrgbToLinearComponent(((entry >> PIXEL_GSHIFT) & 0xff) / 255.0f),
                             SrgbToLinearComponent(((entry >> PIXEL_BSHIFT) & 0xff) / 255.0f)};
    uint32_t out = entry & (0xffu << PIXEL_ASHIFT);
    const int shifts[3] = {PIXEL_RSHIFT, PIXEL_GSHIFT, PIXEL_BSHIFT};
    for (int i = 0; i < 3; i++)
    {
      const float y = BT709_TO_2020[i][0] * linear[0] + BT709_TO_2020[i][1] * linear[1] +
                      BT709_TO_2020[i][2] * linear[2];
      out |= static_cast<uint32_t>(EncodePQ(y * white) * 255.0f + 0.5f) << shifts[i];
    }
    entry = lastOut = out;
  }
}

void ConvertImageToPQ(CDVDOverlayImage& o, float peak)
{
  if (!o.palette.empty())
    ConvertSRGBToPQ(o.palette, peak);
  else
  {
    std::vector<uint32_t> pixels(o.pixels.size() / 4);
    std::memcpy(pixels.data(), o.pixels.data(), pixels.size() * 4);
    ConvertSRGBToPQ(pixels, peak);
    std::memcpy(o.pixels.data(), pixels.data(), pixels.size() * 4);
  }
  o.m_isHDROverlay = true;
}

void ConvertQuadsToHDR(SQuads& quads, float peak, bool hlg, bool limited)
{
  std::vector<uint32_t> colours;
  colours.reserve(quads.quad.size());
  for (const SQuad& q : quads.quad)
    colours.push_back((static_cast<uint32_t>(q.r) << PIXEL_RSHIFT) |
                      (static_cast<uint32_t>(q.g) << PIXEL_GSHIFT) |
                      (static_cast<uint32_t>(q.b) << PIXEL_BSHIFT));
  ConvertSRGBToPQ(colours, peak);
  if (hlg)
    ConvertPQPaletteToHLG(colours);
  const auto range = [limited](uint32_t c)
  { return static_cast<unsigned char>(limited ? (c * 219 + 255 * 16 + 127) / 255 : c); };
  for (size_t i = 0; i < colours.size(); i++)
  {
    quads.quad[i].r = range((colours[i] >> PIXEL_RSHIFT) & 0xff);
    quads.quad[i].g = range((colours[i] >> PIXEL_GSHIFT) & 0xff);
    quads.quad[i].b = range((colours[i] >> PIXEL_BSHIFT) & 0xff);
  }
}

std::vector<uint32_t> PicturePalette(const CDVDOverlayImage& o,
                                     float light,
                                     bool toSrgb,
                                     bool toHlg)
{
  std::vector<uint32_t> palette = o.palette;
  // sRGB is dimmed after the conversion: that one takes everything above reference white down to
  // it, and with it the first part of the dimming
  const bool dimPq = o.m_isHDROverlay && !toSrgb;
  if (light < 1.0f && dimPq)
    DimPalette(palette, light, true);
  if (toSrgb)
    ConvertPQPaletteToSRGB(palette);
  else if (toHlg)
    ConvertPQPaletteToHLG(palette);
  if (light < 1.0f && !dimPq)
    DimPalette(palette, light, false);
  return palette;
}

int GetStereoscopicDepth(int subtitleDepth)
{
  MAINCOUPLING("GC GetStereoMode");
  auto stereo_mode = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();

  if (stereo_mode == RenderStereoMode::MONO ||
      stereo_mode == RenderStereoMode::OFF)
  {
    // 2D display, so there's no subtitle depth
    return 0;
  }

  // get configured depth
  int depth = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_SUBTITLES_STEREOSCOPICDEPTH);

  // the depth the stream gives the subtitle, in addition to the configured one
  if (stereo_mode == RenderStereoMode::HARDWAREBASED ||
      stereo_mode == RenderStereoMode::SPLIT_VERTICAL ||
      stereo_mode == RenderStereoMode::SPLIT_HORIZONTAL)
    depth += subtitleDepth;

  // correct depth according to the current left/right eye view
  MAINCOUPLING("GC GetStereoView");
  return depth * (CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoView() == RenderStereoView::LEFT
               ? 1
               : -1);
}

}
