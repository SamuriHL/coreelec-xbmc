/*
 *  Copyright (C) 2027 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/VideoPlayer/DVDCodecs/Video/DecodeOrderPts.h"

#include <set>
#include <vector>

#include <gtest/gtest.h>

namespace
{
constexpr double FRAME = DVD_TIME_BASE * 1001.0 / 24000;
constexpr int GOP = 6;
constexpr int PICTURES = 600;

// decode index of each picture in display order, I0 then P6 B3 B2 B4 B5 (P last shown)
std::vector<int> DisplayOrder()
{
  std::vector<int> order{0};
  for (int p = 1; p + GOP <= PICTURES; p += GOP)
    for (int offset : {2, 1, 3, 4, 5, 0})
      order.push_back(p + offset);
  return order;
}

// packets go in eight ahead of the picture that comes out
std::vector<double> Play(CDecodeOrderPts& sorter,
                         const std::vector<int>& order,
                         const std::vector<double>& pts,
                         const std::set<int>& lost = {},
                         int start = 0)
{
  std::vector<double> out;
  int fed = start;
  for (int index : order)
  {
    if (index < start)
      continue;
    for (; fed < static_cast<int>(pts.size()) && fed <= index + 8; ++fed)
      sorter.Put(pts[fed]);
    if (!lost.contains(index))
      out.push_back(sorter.Take(pts[index]));
  }
  return out;
}

std::vector<double> DecodeTimes()
{
  std::vector<double> pts;
  for (int i = 0; i < PICTURES; ++i)
    pts.push_back(i * FRAME);
  return pts;
}
} // namespace

TEST(TestDecodeOrderPts, DecodeTimesAreSorted)
{
  CDecodeOrderPts sorter;
  const auto out = Play(sorter, DisplayOrder(), DecodeTimes());
  EXPECT_TRUE(sorter.Repairing());
  for (size_t i = 3; i < out.size(); ++i)
    EXPECT_NEAR(out[i], i * FRAME, 1.0) << i;
}

TEST(TestDecodeOrderPts, DisplayTimesAreKept)
{
  const auto order = DisplayOrder();
  std::vector<double> pts(PICTURES, 0.0);
  for (size_t i = 0; i < order.size(); ++i)
    pts[order[i]] = i * FRAME;
  for (const std::set<int>& lost : {std::set<int>{}, std::set<int>{50, 51, 300}})
  {
    CDecodeOrderPts sorter;
    const auto out = Play(sorter, order, pts, lost);
    EXPECT_FALSE(sorter.Repairing());
    size_t n = 0;
    for (int index : order)
    {
      if (!lost.contains(index))
        EXPECT_EQ(out[n++], pts[index]);
    }
  }
}

TEST(TestDecodeOrderPts, NoReorderingIsKept)
{
  const auto pts = DecodeTimes();
  std::vector<int> order;
  for (int i = 0; i < PICTURES; ++i)
    order.push_back(i);
  const std::set<int> lost{50, 51, 300};
  CDecodeOrderPts sorter;
  const auto out = Play(sorter, order, pts, lost);
  EXPECT_FALSE(sorter.Repairing());
  size_t n = 0;
  for (int index : order)
  {
    if (!lost.contains(index))
      EXPECT_EQ(out[n++], pts[index]);
  }
}

TEST(TestDecodeOrderPts, InSyncAfterLostPicturesAndSeek)
{
  const auto order = DisplayOrder();
  const auto pts = DecodeTimes();
  CDecodeOrderPts sorter;
  auto out = Play(sorter, order, pts, {301, 302, 420});
  EXPECT_NEAR(out.back(), (order.size() - 1) * FRAME, 1.0);

  // a seek to 301: its first pictures need what was decoded before it
  sorter.Flush();
  out = Play(sorter, order, pts, {302, 303}, 301);
  EXPECT_TRUE(sorter.Repairing());
  EXPECT_NEAR(out.back(), (order.size() - 1) * FRAME, 1.0);
  for (size_t i = 1; i < out.size(); ++i)
    EXPECT_GE(out[i], out[i - 1]) << i;
}

TEST(TestDecodeOrderPts, UnknownTimesPassThrough)
{
  CDecodeOrderPts sorter;
  EXPECT_EQ(sorter.Take(5 * FRAME), 5 * FRAME);
  sorter.Put(DVD_NOPTS_VALUE);
  sorter.Put(0.0);
  EXPECT_EQ(sorter.Take(DVD_NOPTS_VALUE), DVD_NOPTS_VALUE);
  EXPECT_EQ(sorter.Take(9 * FRAME), 9 * FRAME);
  EXPECT_EQ(sorter.Take(0.0), 0.0);
}
