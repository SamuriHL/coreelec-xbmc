/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/VideoPlayer/DVDOverlayContainer.h"

#include <algorithm>
#include <memory>

#include <gtest/gtest.h>

namespace
{
std::shared_ptr<CDVDOverlay> Menu()
{
  auto menu = std::make_shared<CDVDOverlayGroup>();
  menu->bForced = true;
  menu->SetOverlayContainerFlushable(false);
  menu->m_isDiscMenu = true;
  return menu;
}

// a WebVTT file's overlay holds the whole file, so a seek must not flush it
std::shared_ptr<CDVDOverlay> FileSubtitle()
{
  auto subtitle = std::make_shared<CDVDOverlayGroup>();
  subtitle->SetOverlayContainerFlushable(false);
  return subtitle;
}

std::shared_ptr<CDVDOverlay> Subtitle(double start, double stop)
{
  auto subtitle = std::make_shared<CDVDOverlayGroup>();
  subtitle->iPTSStartTime = start;
  subtitle->iPTSStopTime = stop;
  return subtitle;
}

bool Holds(CDVDOverlayContainer& container, const std::shared_ptr<CDVDOverlay>& overlay)
{
  const VecOverlays& all = *container.GetOverlays();
  return std::find(all.begin(), all.end(), overlay) != all.end();
}
} // unnamed namespace

TEST(TestOverlayContainer, ClearSubtitlesKeepsTheMenu)
{
  CDVDOverlayContainer container;
  const auto menu = Menu();
  const auto file = FileSubtitle();
  const auto subtitle = Subtitle(1000.0, 2000.0);
  container.ProcessAndAddOverlayIfValid(file);
  container.ProcessAndAddOverlayIfValid(subtitle);
  container.ProcessAndAddOverlayIfValid(menu);
  container.ClearSubtitles();
  EXPECT_TRUE(Holds(container, menu));
  EXPECT_FALSE(Holds(container, file));
  EXPECT_FALSE(Holds(container, subtitle));
}

TEST(TestOverlayContainer, FlushKeepsAFileSubtitle)
{
  CDVDOverlayContainer container;
  const auto file = FileSubtitle();
  const auto subtitle = Subtitle(1000.0, 2000.0);
  container.ProcessAndAddOverlayIfValid(file);
  container.ProcessAndAddOverlayIfValid(subtitle);
  container.Flush();
  EXPECT_TRUE(Holds(container, file));
  EXPECT_FALSE(Holds(container, subtitle));
}

TEST(TestOverlayContainer, AMenuAndAFileSubtitleDoNotReplaceEachOther)
{
  CDVDOverlayContainer container;
  const auto file = FileSubtitle();
  const auto menu = Menu();
  container.ProcessAndAddOverlayIfValid(file);
  container.ProcessAndAddOverlayIfValid(menu);
  EXPECT_TRUE(Holds(container, file));

  // a new menu page takes the place of the old one only
  const auto page = Menu();
  container.ProcessAndAddOverlayIfValid(page);
  EXPECT_FALSE(Holds(container, menu));
  EXPECT_TRUE(Holds(container, file));

  // a file subtitle opened under a menu: the menu stays, on top
  container.ClearSubtitles();
  container.ProcessAndAddOverlayIfValid(FileSubtitle());
  EXPECT_TRUE(Holds(container, page));
  EXPECT_EQ(page, container.GetOverlays()->back());
}
