/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "rendering/gles/ScreenshotSurfaceGLES.h"

#include <memory>

/*!
 * \brief The GUI's framebuffer over the graphics plane, which carries the subtitles and disc
 * menus during playback. The video itself is on the hardware's own layer and is not captured.
 */
class CScreenshotSurfaceAML : public CScreenshotSurfaceGLES
{
public:
  static void Register();
  static std::unique_ptr<IScreenshotSurface> CreateSurface();

  bool Read(const ScreenshotContext& ctx) override;
};
