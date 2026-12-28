/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "utils/DoviL5.h"

#include <random>
#include <vector>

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

TEST(TestDoviL5, CroppedWithBarsOfTwoReadings)
{
  // 2.76:1 in the picture or 2.00:1 in the film: the larger bars, never a cut picture
  const L5 pad{280, 280, 0, 0};
  auto l5 = Stream(3840, 1600);
  Expect(l5, {104, 104, 0, 0}, true, true, pad, pad, Reason::UNCERTAIN);
  // 2.00:1 in the picture only
  Expect(l5, {0, 0, 320, 320}, true, true, pad, {280, 280, 320, 320}, Reason::ADDED);
}

TEST(TestDoviL5, CroppedBothWaysWithTheUncroppedFilmsBars)
{
  // 3760x1600 of a 3840x2160 film: all of it is picture, then a scene with more bars
  const L5 pad{257, 257, 0, 0};
  auto l5 = Stream(3760, 1600);
  Expect(l5, {280, 280, 40, 40}, true, true, pad, pad, Reason::UNCROPPED);
  Expect(l5, {280, 280, 440, 440}, true, true, pad, {257, 257, 400, 400}, Reason::UNCROPPED);
}

TEST(TestDoviL5, UncroppedFilmsBarsAreRememberedPerStream)
{
  // small padding: adding would still look like a film, so the scene before has to tell
  auto l5 = Stream(3840, 2024);
  const L5 pad{68, 68, 0, 0};
  Expect(l5, {68, 68, 0, 0}, true, true, pad, pad, Reason::UNCROPPED);
  Expect(l5, {276, 276, 0, 0}, true, true, pad, {276, 276, 0, 0}, Reason::UNCROPPED);
}

TEST(TestDoviL5, UncroppedFilmsBarsBeforeAnySceneTells)
{
  // the first scene, or the one a resume starts in: adding would cut the picture
  struct
  {
    int width, height, bar, pad, out;
  } const films[]{{3840, 2024, 276, 68, 276},
                  {3840, 1920, 276, 120, 276},
                  {1920, 1012, 138, 34, 138},
                  {3840, 1608, 138, 276, 276},
                  {3840, 1608, 100, 276, 276}};
  for (const auto& f : films)
  {
    auto l5 = Stream(f.width, f.height);
    Expect(l5, {f.bar, f.bar, 0, 0}, true, true, {f.pad, f.pad, 0, 0}, {f.out, f.out, 0, 0},
           Reason::UNCERTAIN);
  }
}

TEST(TestDoviL5, UncroppedFilmsSideBarsAreKept)
{
  auto l5 = Stream(3840, 1600);
  Expect(l5, {280, 280, 498, 498}, true, true, {280, 280, 0, 0}, {280, 280, 498, 498},
         Reason::UNCROPPED);
}

TEST(TestDoviL5, NeverCutsAnUncroppedFilm)
{
  // every crop of a 16:9 film with every shape a scene can have: the picture's own bars, or the
  // crop where that is tighter, are the most that may be masked
  constexpr int shapes[]{1333, 1370, 1667, 1778, 1850, 1896, 2000,
                         2200, 2350, 2390, 2400, 2550, 2760};
  for (const int width : {3840, 1920})
    for (int height = width * 1000 / 2760; height <= width * 9 / 16; height += 2)
      for (const int shape : shapes)
      {
        const int full = width * 9 / 16;
        const int pad = (full - height) / 2;
        const int bar = std::max(0, (full - width * 1000 / shape) / 2);
        if (pad <= 0 || bar <= 0)
          continue;
        auto l5 = Stream(width, height);
        const L5 out = l5.Resolve({bar, bar, 0, 0}, true, true, {pad, pad, 0, 0});
        EXPECT_LE(out.top, std::max(bar, pad)) << width << "x" << height << " bar " << bar;
        EXPECT_LE(out.bottom, std::max(bar, pad)) << width << "x" << height << " bar " << bar;
      }
}

TEST(TestDoviL5, SceneWithoutBarsInAFilmWithBars)
{
  // full pictures in an IMAX film, though the scan has bars
  auto l5 = Stream(3840, 2160);
  Expect(l5, PAD_1608, false, true, PAD_1608, PAD_1608, Reason::NONE);
  Expect(l5, {}, false, true, PAD_1608, {}, Reason::NONE);
}

namespace
{
DoviL5Scan Scan(const std::vector<L5>& samples, L5& bars)
{
  return DoviL5FromScan(samples, 3840, 2160, bars);
}
} // namespace

TEST(TestDoviL5, ScanSeesAPictureWiderThanTheSideBars)
{
  const L5 narrow{0, 0, 480, 480};
  L5 out;
  EXPECT_EQ(Scan({narrow, narrow, {}, narrow, {}, narrow, {}}, out), DoviL5Scan::VARIES);
  EXPECT_FALSE(out.Any());
}

TEST(TestDoviL5, ScanSeesAFullOpening)
{
  const L5 bar{276, 276, 0, 0};
  L5 out;
  EXPECT_EQ(Scan({bar, {}, bar, bar, bar, bar, bar, bar}, out), DoviL5Scan::VARIES);
}

TEST(TestDoviL5, ScanFindsBars)
{
  const L5 bar{276, 277, 0, 0};
  L5 out;
  EXPECT_EQ(Scan({bar, bar, bar, bar, bar, bar}, out), DoviL5Scan::OK);
  EXPECT_TRUE(out == (L5{276, 276, 0, 0}));
  // dark at the bottom, at the sides, up to the middle
  EXPECT_EQ(Scan({{276, 1017, 300, 1061}, {276, 600, 0, 0}, {1080, 276, 0, 0}, bar, bar, bar}, out),
            DoviL5Scan::OK);
  EXPECT_TRUE(out == (L5{276, 276, 0, 0}));
  EXPECT_EQ(Scan({{0, 0, 480, 480}, {0, 0, 480, 481}, {0, 0, 480, 480}, {0, 0, 480, 480}}, out),
            DoviL5Scan::OK);
  EXPECT_TRUE(out == (L5{0, 0, 480, 480}));
  EXPECT_EQ(Scan({{}, {}, {}, {}, {}, {}}, out), DoviL5Scan::OK);
  EXPECT_FALSE(out.Any());
}

TEST(TestDoviL5, ScanDoesNotTrustAFilmThatChanges)
{
  const L5 bar{276, 276, 0, 0};
  L5 out;
  // full pictures, one of them dark in its upper half; 1.90:1 scenes; a letterboxed opening
  EXPECT_EQ(Scan({bar, bar, bar, bar, bar, {}}, out), DoviL5Scan::VARIES);
  EXPECT_EQ(Scan({bar, bar, bar, bar, bar, bar, {1080, 40, 0, 0}}, out), DoviL5Scan::VARIES);
  EXPECT_EQ(Scan({bar, bar, bar, bar, bar, {68, 68, 0, 0}, {68, 68, 0, 0}}, out),
            DoviL5Scan::VARIES);
  EXPECT_EQ(Scan({bar, bar, {}, {}, {}, {}, {}}, out), DoviL5Scan::VARIES);
  EXPECT_FALSE(out.Any());
}

TEST(TestDoviL5, ScanWithoutAPicture)
{
  L5 out;
  EXPECT_EQ(Scan({}, out), DoviL5Scan::UNCLEAR);
  const L5 dark{1080, 1017, 0, 0};
  EXPECT_EQ(Scan({dark, dark, dark, dark, dark, dark}, out), DoviL5Scan::UNCLEAR);
  EXPECT_EQ(Scan({{300, 900, 0, 0}, {500, 400, 0, 0}, {700, 100, 0, 0}, {200, 210, 0, 0}}, out),
            DoviL5Scan::UNCLEAR);
  EXPECT_FALSE(out.Any());
}

TEST(TestDoviL5, ScanNeverCuts)
{
  // any mix of scenes with dark edges: never more than the smallest bar seen
  std::mt19937 random(5);
  const auto below = [&](int n) { return static_cast<int>(random() % n); };
  const int bars[]{0, 42, 68, 120, 240, 276, 300, 384};
  for (int film = 0; film < 200000; ++film)
  {
    const int main = bars[below(8)];
    const int other = below(3) ? main : bars[below(8)];
    std::vector<L5> samples;
    int smallest = 1080;
    for (int i = 0; i < 6 + below(2); ++i)
    {
      const int bar = below(4) ? main : other;
      smallest = std::min(smallest, bar);
      L5 s{bar + below(3), bar + below(3), 0, 0};
      if (!below(3))
        (below(2) ? s.top : s.bottom) = bar + below(1080 - bar);
      samples.push_back(s);
    }
    L5 out;
    if (Scan(samples, out) == DoviL5Scan::OK)
    {
      ASSERT_LE(std::max(out.top, out.bottom), smallest + 7);
    }
  }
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
