/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "utils/DoviL5.h"

#include <gtest/gtest.h>

namespace
{
using L5 = DoviL5Offsets;
using Reason = CDoviL5Resolver::Reason;

constexpr L5 PAD_1608{276, 276, 0, 0};

CDoviL5Resolver Stream(int width, int height)
{
  CDoviL5Resolver l5;
  l5.SetFrame(width, height);
  return l5;
}

void Expect(CDoviL5Resolver& l5,
            const L5& src,
            bool cropped,
            bool valid,
            const L5& bars,
            const L5& out,
            Reason reason)
{
  EXPECT_TRUE(l5.Resolve(src, cropped, valid, bars) == out);
  EXPECT_EQ(l5.GetReason(), reason);
}
} // namespace

TEST(TestDoviL5, CroppedWithoutBarsOfItsOwn)
{
  auto l5 = Stream(3840, 1608);
  Expect(l5, {}, true, true, PAD_1608, PAD_1608, Reason::BARS);
}

TEST(TestDoviL5, CroppedWithTheUncroppedFilmsBars)
{
  // exactly the padding, and a few lines off: never doubled
  for (const int bar : {272, 276, 280})
  {
    auto l5 = Stream(3840, 1608);
    Expect(l5, {bar, bar, 0, 0}, true, true, PAD_1608, PAD_1608, Reason::UNCROPPED);
  }
}

TEST(TestDoviL5, CroppedWithBarsInThePicture)
{
  // a 2.00:1 crop with a 2.39:1 scene, a pillarboxed scene and one without bars
  auto l5 = Stream(3840, 1920);
  const L5 pad{120, 120, 0, 0};
  Expect(l5, {157, 157, 0, 0}, true, true, pad, {277, 277, 0, 0}, Reason::ADDED);
  Expect(l5, {0, 0, 640, 640}, true, true, pad, {120, 120, 640, 640}, Reason::ADDED);
  Expect(l5, {}, true, true, pad, pad, Reason::BARS);
}

TEST(TestDoviL5, UncroppedFilmsBarsAreRememberedPerStream)
{
  // small padding: adding would still look like a film, so the scene before has to tell
  auto l5 = Stream(3840, 2024);
  const L5 pad{68, 68, 0, 0};
  Expect(l5, {68, 68, 0, 0}, true, true, pad, pad, Reason::UNCROPPED);
  Expect(l5, {276, 276, 0, 0}, true, true, pad, {276, 276, 0, 0}, Reason::UNCROPPED);
}

TEST(TestDoviL5, CroppedWithUnreadableBars)
{
  // seen in a file: one side only
  auto l5 = Stream(1918, 802);
  const L5 pad{138, 138, 0, 0};
  Expect(l5, {0, 0, 0, 464}, true, true, pad, pad, Reason::INVALID);
  // no picture left
  auto none = Stream(3840, 1608);
  Expect(none, {900, 900, 0, 0}, true, true, PAD_1608, PAD_1608, Reason::INVALID);
}

TEST(TestDoviL5, FullFrameKeepsItsBars)
{
  for (const L5& src : {L5{276, 276, 0, 0}, L5{280, 278, 0, 0}, L5{0, 0, 480, 480},
                        L5{0, 0, 635, 635}, L5{384, 384, 0, 0}})
  {
    auto l5 = Stream(3840, 2160);
    Expect(l5, src, false, false, {}, src, Reason::NONE);
  }
}

TEST(TestDoviL5, FullFrameWithUnreadableBars)
{
  for (const L5& src : {L5{276, 0, 0, 0}, L5{0, 0, 0, 928}, L5{1080, 1080, 0, 0},
                        L5{600, 600, 0, 0}, L5{0, 0, 1700, 1700}})
  {
    auto l5 = Stream(3840, 2160);
    Expect(l5, src, false, false, {}, {}, Reason::INVALID);
    Expect(l5, src, false, true, PAD_1608, PAD_1608, Reason::INVALID);
  }
}

TEST(TestDoviL5, FullFrameAgainstMeasuredBars)
{
  auto l5 = Stream(3840, 2160);
  const L5 bars{42, 42, 0, 0};
  Expect(l5, {}, false, true, bars, bars, Reason::BARS);

  auto large = Stream(3840, 2160);
  Expect(large, {276, 276, 0, 0}, false, false, {}, {276, 276, 0, 0}, Reason::NONE);
  Expect(large, {276, 276, 0, 0}, false, true, bars, bars, Reason::MEASURED);
  Expect(large, {276, 276, 0, 0}, false, true, {}, {}, Reason::MEASURED);
  // 2.35:1 against a measured 2.39:1, and smaller bars than measured
  auto close = Stream(3840, 2160);
  Expect(close, {276, 276, 0, 0}, false, true, {263, 263, 0, 0}, {276, 276, 0, 0}, Reason::NONE);
  auto small = Stream(3840, 2160);
  Expect(small, {42, 42, 0, 0}, false, true, PAD_1608, {42, 42, 0, 0}, Reason::NONE);
}

TEST(TestDoviL5, ChangingBarsAreNotOverruled)
{
  // an IMAX film: the scan saw mostly full pictures
  auto l5 = Stream(3840, 2160);
  Expect(l5, {}, false, true, {}, {}, Reason::NONE);
  Expect(l5, {276, 276, 0, 0}, false, true, {}, {276, 276, 0, 0}, Reason::NONE);
  Expect(l5, {}, false, true, {}, {}, Reason::NONE);
  Expect(l5, {276, 276, 0, 0}, false, true, {}, {276, 276, 0, 0}, Reason::NONE);
}

TEST(TestDoviL5, UnknownFrameSizeChangesNothing)
{
  CDoviL5Resolver l5;
  Expect(l5, {276, 0, 0, 0}, false, false, {}, {276, 0, 0, 0}, Reason::NONE);
}
