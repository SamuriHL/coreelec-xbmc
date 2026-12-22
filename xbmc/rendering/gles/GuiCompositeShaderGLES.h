/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "guilib/Shader.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class CGuiCompositeShaderGLES : public Shaders::CGLSLShaderProgram
{
public:
  // lut3d: the whole colour conversion in one 3D LUT fetch (needs GLES 3) instead of six 1D
  // fetches, for GPUs where those dominate the pass at 4K
  explicit CGuiCompositeShaderGLES(const std::string& prefix, bool lut3d = false);
  ~CGuiCompositeShaderGLES() override;

  void SetProjection(const GLfloat* proj) { m_proj = proj; }

  // GUI reference white, in PQ-normalized units (nits / 10000). Takes effect on
  // the next CreateLUTs, which bakes it into the PQ LUT or the HLG white scale.
  void SetSdrPeak(float peak) { m_sdrPeak = peak; }

  // Convert a legacy PQ-signal-domain GUI peak (as CWinSystemAmlogic::
  // GetGuiSdrPeakLuminance returns) into the PQ-normalized luminance SetSdrPeak
  // expects. Lives here so the ST2084 constants are never duplicated.
  static float PeakFromPQCode(float code);

  bool CreateLUTs(int colorTransfer);

  // Texture of already-PQ HDR overlays (premultiplied), output as-is under the
  // transformed GUI; 0 when there are none. Takes effect on the next Enable.
  void SetHdrTexture(GLuint texId) { m_hdrTexId = texId; }

  GLint GetPosLoc() { return m_hPos; }
  GLint GetTexLoc() { return m_hTex; }

protected:
  void OnCompiledAndLinked() override;
  bool OnEnabled() override;

private:
  // One entry per RGBA8 input value; increase to match GUI bit depth.
  static constexpr int LUT_SIZE = 256;

  // sampled at sqrt(sRGB), so the steep dark end of PQ and HLG gets enough entries
  static constexpr int LUT3D_SIZE = 65;

  GLuint CreateLUTTexture(const std::vector<float>& data);
  bool Create3DLUT(int colorTransfer);
  static std::shared_ptr<const std::vector<uint32_t>> Bake3DLUT(bool hlg, float sdrPeak);
  static std::vector<float> GenerateDegammaLUT();
  static std::vector<float> GeneratePQLUT(float sdrPeak);

  const GLfloat* m_proj{nullptr};
  float m_sdrPeak{203.0f / 10000.0f};

  const bool m_lut3d;
  GLuint m_lut3dTexId{0};
  GLuint m_lutDegammaTexId{0};
  GLuint m_lutTFTexId{0};
  GLuint m_hdrTexId{0};
  float m_ootfGamma{0.0f};
  float m_hlgWhite{0.0f};

  GLint m_hPos{-1};
  GLint m_hTex{-1};
  GLint m_hSamp{-1};
  GLint m_hLutDegamma{-1};
  GLint m_hLutTF{-1};
  GLint m_hProj{-1};
  GLint m_hOotfGamma{-1};
  GLint m_hHlgWhite{-1};
  GLint m_hHdr{-1};
  GLint m_hHasHdr{-1};
  GLint m_hLut3d{-1};
};
