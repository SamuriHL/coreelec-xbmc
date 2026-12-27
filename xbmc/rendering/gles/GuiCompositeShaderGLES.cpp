/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "GuiCompositeShaderGLES.h"

#include "cores/VideoPlayer/PQGraphicsTransform.h"
#include "utils/log.h"

extern "C"
{
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

namespace
{
// ST2084 (PQ) constants
constexpr float ST2084_m1 = 0.1593017578125f; // 2610/16384
constexpr float ST2084_m2 = 78.84375f; // 2523/4096 * 128
constexpr float ST2084_c1 = 0.8359375f; // 3424/4096
constexpr float ST2084_c2 = 18.8515625f; // 2413/4096 * 32
constexpr float ST2084_c3 = 18.6875f; // 2392/4096 * 32

float ForwardPQ(float L)
{
  float Lm1 = std::pow(L, ST2084_m1);
  return std::pow((ST2084_c1 + ST2084_c2 * Lm1) / (1.0f + ST2084_c3 * Lm1), ST2084_m2);
}

// The PQ code -> luminance direction (ST2084 EOTF) now lives in
// PQGRAPHICS::PeakFromPQCode, so every consumer of the GUI peak resolves it
// through one implementation. PeakFromPQCode delegates.

// IEC 61966-2-1 sRGB EOTF.
float SRGBToLinear(float v)
{
  return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

} // namespace

CGuiCompositeShaderGLES::CGuiCompositeShaderGLES(const std::string& prefix, bool lut3d)
  : m_lut3d(lut3d)
{
  if (m_lut3d)
  {
    VertexShader()->LoadSource("gles_gui_composite_lut3d.vert");
    PixelShader()->LoadSource("gles_gui_composite_lut3d.frag",
                              prefix + "#define LUT3D_SIZE " + std::to_string(LUT3D_SIZE) +
                                  ".0\n");
    return;
  }
  VertexShader()->LoadSource("gles_gui_composite.vert", prefix);
  PixelShader()->LoadSource("gles_gui_composite.frag", prefix);
}

CGuiCompositeShaderGLES::~CGuiCompositeShaderGLES()
{
  if (m_lut3dTexId)
    glDeleteTextures(1, &m_lut3dTexId);
  if (m_lutDegammaTexId)
    glDeleteTextures(1, &m_lutDegammaTexId);
  if (m_lutTFTexId)
    glDeleteTextures(1, &m_lutTFTexId);
}

void CGuiCompositeShaderGLES::OnCompiledAndLinked()
{
  m_hPos = glGetAttribLocation(ProgramHandle(), "a_pos");
  m_hTex = glGetAttribLocation(ProgramHandle(), "a_tex");
  m_hSamp = glGetUniformLocation(ProgramHandle(), "u_samp");
  m_hLutDegamma = glGetUniformLocation(ProgramHandle(), "u_lutDegamma");
  m_hLutTF = glGetUniformLocation(ProgramHandle(), "u_lutTF");
  m_hProj = glGetUniformLocation(ProgramHandle(), "u_proj");
  m_hOotfGamma = glGetUniformLocation(ProgramHandle(), "u_ootfGamma");
  m_hHlgWhite = glGetUniformLocation(ProgramHandle(), "u_hlgWhite");
  m_hHdr = glGetUniformLocation(ProgramHandle(), "u_hdr");
  m_hHasHdr = glGetUniformLocation(ProgramHandle(), "u_hasHdr");
  m_hLut3d = glGetUniformLocation(ProgramHandle(), "u_lut3d");
  glUseProgram(ProgramHandle());
  glUniform1i(m_hSamp, 0);
  glUniform1i(m_hLutDegamma, 1);
  glUniform1i(m_hLutTF, 2);
  glUniform1i(m_hHdr, 3);
  glUniform1i(m_hLut3d, 1);
  glUseProgram(0);
}

bool CGuiCompositeShaderGLES::OnEnabled()
{
  if (m_proj)
    glUniformMatrix4fv(m_hProj, 1, GL_FALSE, m_proj);

  glUniform1f(m_hOotfGamma, m_ootfGamma);
  glUniform1f(m_hHlgWhite, m_hlgWhite);

  glActiveTexture(GL_TEXTURE1);
  if (m_lut3d)
  {
    glBindTexture(GL_TEXTURE_3D, m_lut3dTexId);
  }
  else
  {
    glBindTexture(GL_TEXTURE_2D, m_lutDegammaTexId);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_lutTFTexId);
  }
  glUniform1f(m_hHasHdr, m_hdrTexId ? 1.0f : 0.0f);
  if (m_hdrTexId)
  {
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, m_hdrTexId);
  }
  glActiveTexture(GL_TEXTURE0);

  return true;
}

GLuint CGuiCompositeShaderGLES::CreateLUTTexture(const std::vector<float>& data)
{
  while (glGetError() != GL_NO_ERROR)
  {
  }

  GLuint texId;
  glGenTextures(1, &texId);
  glBindTexture(GL_TEXTURE_2D, texId);

  // Prefer GL_R16F (GLES 3.0 core) over GL_LUMINANCE + GL_FLOAT (GLES 2.0).
  // The GLES 3.0 spec tightens format validation for unsized internal formats,
  // and some drivers (e.g. V3D on RPi5) silently reject GL_LUMINANCE + GL_FLOAT
  // despite advertising OES_texture_float. GL_R16F avoids this by using a sized
  // format with well-defined behavior. Half-float precision is sufficient for
  // a 1024-entry LUT.
  bool uploaded = false;
  glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, data.size(), 1, 0, GL_RED, GL_FLOAT, data.data());
  if (glGetError() == GL_NO_ERROR)
  {
    uploaded = true;
  }
  else
  {
    while (glGetError() != GL_NO_ERROR)
    {
    }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, data.size(), 1, 0, GL_LUMINANCE, GL_FLOAT,
                 data.data());
    if (glGetError() == GL_NO_ERROR)
      uploaded = true;
    else
      CLog::Log(LOGERROR,
                "CGuiCompositeShaderGLES::CreateLUTTexture - failed to create {} entry "
                "LUT texture (GL_R16F and GL_LUMINANCE+GL_FLOAT both failed)",
                data.size());
  }

  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glBindTexture(GL_TEXTURE_2D, 0);

  if (!uploaded)
  {
    glDeleteTextures(1, &texId);
    return 0;
  }
  return texId;
}

std::vector<float> CGuiCompositeShaderGLES::GenerateDegammaLUT()
{
  std::vector<float> lut(LUT_SIZE);
  for (int i = 0; i < LUT_SIZE; i++)
  {
    float x = static_cast<float>(i) / (LUT_SIZE - 1);
    lut[i] = SRGBToLinear(x);
  }
  return lut;
}

float CGuiCompositeShaderGLES::PeakFromPQCode(float code)
{
  // Delegates to PQGRAPHICS::PeakFromPQCode, the single decode of this
  // setting. (PQ-authored disc graphics are drawn as HDR overlays, outside
  // this composite.)
  //
  // Semantics are unchanged, and documented at the definition: the legacy
  // Amlogic GUI peak is a PQ CODE, not nits (the scalar-encoded OSD plane is
  // declared FORMAT_HDR8 so the DV core reads it as PQ), which is why the
  // default (0.7*40+30)/100 = 0.58 lands GUI white on ~199 nits, within 2% of
  // the 203-nit BT.2408 reference this composite used to hardcode. The 1000-nit
  // clamp engages around slider 64 (code 0.748), so the top third of the range
  // is deliberately flat; CreateLUTs logs the resolved nits so a log shows when
  // it is in effect. Above that point this intentionally stops tracking the
  // per-primitive path, which applies no clamp because it needs no LUT.
  return static_cast<float>(PQGRAPHICS::PeakFromPQCode(code));
}

std::vector<float> CGuiCompositeShaderGLES::GeneratePQLUT(float sdrPeak)
{
  // PQ is display-referred (absolute luminance). sdrPeak is in PQ-normalized
  // units (nits / 10000), e.g. 203 nits = 0.0203. The LUT maps the full [0,1]
  // texture coordinate range to ForwardPQ([0, sdrPeak]), giving full LUT
  // resolution across the actual SDR luminance range.
  std::vector<float> lut(LUT_SIZE);
  for (int i = 0; i < LUT_SIZE; i++)
  {
    float L = static_cast<float>(i) / (LUT_SIZE - 1) * sdrPeak;
    lut[i] = ForwardPQ(L);
  }
  return lut;
}

std::shared_ptr<const std::vector<uint32_t>> CGuiCompositeShaderGLES::Bake3DLUT(bool hlg,
                                                                               float sdrPeak)
{
  // The GUI and the subtitle raster use these from different threads, with the same white or
  // each its own. A bake takes 12-60 ms: the second user waits for or reuses the first one's.
  static std::mutex mutex;
  using Baked = std::pair<float, std::shared_ptr<const std::vector<uint32_t>>>;
  static std::array<std::array<Baked, 2>, 2> baked; // newest first
  std::lock_guard lock(mutex);
  auto& [newest, older] = baked[hlg ? 1 : 0];
  if (older.second && older.first == sdrPeak)
    std::swap(newest, older);
  if (newest.second && newest.first == sdrPeak)
    return newest.second;

  // the maths of gles_gui_composite.frag, but with the PQ table spaced by the square root of the
  // luminance: that shader's even spacing is too coarse near black and darkens the lowest greys
  const auto lookup = [](const std::vector<float>& lut, float x)
  {
    const float pos = std::clamp(x, 0.0f, 1.0f) * (LUT_SIZE - 1);
    const int i = std::min(static_cast<int>(pos), LUT_SIZE - 2);
    return lut[i] + (lut[i + 1] - lut[i]) * (pos - i);
  };
  const std::vector<float> degamma = GenerateDegammaLUT();
  std::vector<float> pq(LUT_SIZE);
  for (int i = 0; i < LUT_SIZE; i++)
  {
    const float x = static_cast<float>(i) / (LUT_SIZE - 1);
    pq[i] = ForwardPQ(x * x * sdrPeak);
  }
  std::array<float, LUT3D_SIZE> linear;
  for (int i = 0; i < LUT3D_SIZE; i++)
  {
    const float x = static_cast<float>(i) / (LUT3D_SIZE - 1);
    linear[i] = lookup(degamma, x * x);
  }

  const float hlgWhite = sdrPeak * 10000.0f / 1000.0f;
  const auto encode = [&](float r, float g, float b)
  {
    std::array<float, 3> c{0.6274f * r + 0.3293f * g + 0.0433f * b,
                           0.0691f * r + 0.9195f * g + 0.0114f * b,
                           0.0164f * r + 0.0880f * g + 0.8956f * b};
    if (hlg)
    {
      // inverse OOTF (gamma 1.2) and OETF, BT.2100
      const float y = hlgWhite * (0.2627f * c[0] + 0.6780f * c[1] + 0.0593f * c[2]);
      const float scale = hlgWhite * 12.0f * std::pow(std::max(1e-6f, y), -0.2f / 1.2f);
      for (float& v : c)
      {
        v *= scale;
        v = v < 1.0f ? 0.5f * std::sqrt(v)
                     : 0.17883277f * std::log(v - 0.28466892f) + 0.55991073f;
      }
    }
    else
    {
      for (float& v : c)
        v = lookup(pq, std::sqrt(v));
    }
    const auto pack = [](float v)
    { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 1023.0f)); };
    return 3u << 30 | pack(c[2]) << 20 | pack(c[1]) << 10 | pack(c[0]);
  };

  std::vector<uint32_t> data;
  data.reserve(LUT3D_SIZE * LUT3D_SIZE * LUT3D_SIZE);
  for (float b : linear)
    for (float g : linear)
      for (float r : linear)
        data.push_back(encode(r, g, b));

  older = std::move(newest);
  newest = {sdrPeak, std::make_shared<const std::vector<uint32_t>>(std::move(data))};
  return newest.second;
}

bool CGuiCompositeShaderGLES::Create3DLUT(int colorTransfer)
{
  const bool hlg = colorTransfer == AVCOL_TRC_ARIB_STD_B67;
  if (!hlg && colorTransfer != AVCOL_TRC_SMPTE2084)
  {
    CLog::Log(LOGERROR, "CGuiCompositeShaderGLES::{} - unsupported transfer function {}",
              __FUNCTION__, colorTransfer);
    return false;
  }

  const auto data = Bake3DLUT(hlg, m_sdrPeak);

  while (glGetError() != GL_NO_ERROR)
  {
  }
  GLuint texId;
  glGenTextures(1, &texId);
  glBindTexture(GL_TEXTURE_3D, texId);
  glTexImage3D(GL_TEXTURE_3D, 0, GL_RGB10_A2, LUT3D_SIZE, LUT3D_SIZE, LUT3D_SIZE, 0, GL_RGBA,
               GL_UNSIGNED_INT_2_10_10_10_REV, data->data());
  const GLenum error = glGetError();
  glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
  glBindTexture(GL_TEXTURE_3D, 0);
  if (error != GL_NO_ERROR)
  {
    CLog::Log(LOGERROR, "CGuiCompositeShaderGLES::{} - no {}^3 LUT texture: {:#x}", __FUNCTION__,
              LUT3D_SIZE, error);
    glDeleteTextures(1, &texId);
    return false;
  }

  if (m_lut3dTexId)
    glDeleteTextures(1, &m_lut3dTexId);
  m_lut3dTexId = texId;
  CLog::Log(LOGDEBUG, "CGuiCompositeShaderGLES::{} - {}^3 {} LUT, {:.0f} nits", __FUNCTION__,
            LUT3D_SIZE, hlg ? "HLG" : "PQ", m_sdrPeak * 10000.0f);
  return true;
}

bool CGuiCompositeShaderGLES::CreateLUTs(int colorTransfer)
{
  if (m_lut3d)
    return Create3DLUT(colorTransfer);

  // Build into locals and only commit on success. Deleting the live textures up
  // front would leave the shader sampling destroyed/zero texture names on any
  // failure - the GUI composites to solid black, and a caller that retries (a
  // live SetSdrPeak change) would thrash glDeleteTextures/glTexImage2D every
  // frame. Failure must be a no-op so the previous LUTs keep working.
  GLuint degamma = CreateLUTTexture(GenerateDegammaLUT());
  if (!degamma)
  {
    CLog::Log(LOGERROR, "CGuiCompositeShaderGLES::CreateLUTs - failed to create degamma LUT");
    return false;
  }

  GLuint tf = 0;
  float ootfGamma = 0.0f;
  float hlgWhite = 0.0f;

  if (colorTransfer == AVCOL_TRC_SMPTE2084)
  {
    tf = CreateLUTTexture(GeneratePQLUT(m_sdrPeak));
    if (!tf)
    {
      CLog::Log(LOGERROR, "CGuiCompositeShaderGLES::CreateLUTs - failed to create PQ LUT");
      glDeleteTextures(1, &degamma);
      return false;
    }
    CLog::Log(LOGDEBUG,
              "CGuiCompositeShaderGLES::CreateLUTs - created PQ LUT ({} entries, {:.0f} nits)",
              LUT_SIZE, m_sdrPeak * 10000.0f);
  }
  else if (colorTransfer == AVCOL_TRC_ARIB_STD_B67)
  {
    // HLG: no TF LUT needed, shader computes OETF + inverse OOTF directly.
    // BT.2100: gamma = 1.2 + 0.42 * log10(Lw/1000). For 1000-nit ref: 1.2.
    ootfGamma = 1.2f;
    hlgWhite = m_sdrPeak * 10000.0f / 1000.0f;
    CLog::Log(LOGDEBUG, "CGuiCompositeShaderGLES::CreateLUTs - HLG mode (gamma {}, {:.0f} nits)",
              ootfGamma, m_sdrPeak * 10000.0f);
  }
  else
  {
    CLog::Log(LOGERROR, "CGuiCompositeShaderGLES::CreateLUTs - unsupported transfer function {}",
              colorTransfer);
    glDeleteTextures(1, &degamma);
    return false;
  }

  if (m_lutDegammaTexId)
    glDeleteTextures(1, &m_lutDegammaTexId);
  if (m_lutTFTexId)
    glDeleteTextures(1, &m_lutTFTexId);

  m_lutDegammaTexId = degamma;
  m_lutTFTexId = tf;
  m_ootfGamma = ootfGamma;
  m_hlgWhite = hlgWhite;
  return true;
}
