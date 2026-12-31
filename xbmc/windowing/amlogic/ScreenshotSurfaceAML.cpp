/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "ScreenshotSurfaceAML.h"

#include "utils/Screenshot.h"
#include "windowing/amlogic/GraphicsPlaneAML.h"
#include "windowing/amlogic/WinSystemAmlogicGLESContext.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>

using namespace KODI::WINDOWING::AML;
using namespace std::chrono_literals;

void CScreenshotSurfaceAML::Register()
{
  CScreenShot::Register(CScreenshotSurfaceAML::CreateSurface);
}

std::unique_ptr<IScreenshotSurface> CScreenshotSurfaceAML::CreateSurface()
{
  return std::make_unique<CScreenshotSurfaceAML>();
}

bool CScreenshotSurfaceAML::Read(const ScreenshotContext& ctx)
{
  if (!CScreenshotSurfaceGLES::Read(ctx))
    return false;

  auto* winSystem = dynamic_cast<CWinSystemAmlogicGLESContext*>(&ctx.winSystem);
  CGraphicsPlaneAML* plane = winSystem ? winSystem->GetGraphicsPlane() : nullptr;
  CGraphicsPlaneAML::SCapture under;
  if (m_format != AV_PIX_FMT_RGBA || !plane || !plane->Capture(under, 250ms))
    return true;

  // as the hardware blends the two: both premultiplied, both in the output's coding
  const int rowBytes = std::abs(m_stride);
  for (int y = 0; y < m_height; ++y)
  {
    uint8_t* gui = m_buffer + static_cast<size_t>(m_stride < 0 ? m_height - 1 - y : y) * rowBytes;
    const uint8_t* row =
        under.pixels.data() +
        static_cast<size_t>(static_cast<int64_t>(y) * under.height / m_height) * under.width * 4;
    for (int x = 0; x < m_width; ++x, gui += 4)
    {
      const uint8_t* below = row + static_cast<int64_t>(x) * under.width / m_width * 4;
      const int through = 255 - gui[3];
      if (!through || !(below[0] | below[1] | below[2] | below[3]))
        continue;
      for (int c = 0; c < 4; ++c)
        gui[c] =
            static_cast<uint8_t>(std::min(255, gui[c] + (below[c] * through + 127) / 255));
    }
  }
  return true;
}
