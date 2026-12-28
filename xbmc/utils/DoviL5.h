/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <vector>

//! Dolby Vision Level 5: the black bars around the picture, in lines / columns
struct DoviL5Offsets
{
  int top{0};
  int bottom{0};
  int left{0};
  int right{0};

  bool Any() const { return top || bottom || left || right; }
  bool operator==(const DoviL5Offsets&) const = default;
};

/*!
 * \brief Decides which L5 offsets the display gets, from a stream's own and the bars we know of.
 *
 * L5 describes the bars inside the coded frame. A cropped file (3840x1608) gets more bars around
 * it on the display ("padding"), so its offsets need them added. Some files are wrong, though:
 * their L5 was written for the uncropped film (the padding again), or can't be real. A wrong
 * guess must leave a bar unmasked, never cut the picture: when both readings are possible, the
 * larger bars of the two are taken, not their sum.
 *
 * One object per stream: it remembers what the stream's L5 has shown so far.
 */
class CDoviL5Resolver
{
public:
  enum class Reason
  {
    NONE, //!< the stream's own offsets
    BARS, //!< the stream has none: the known bars
    ADDED, //!< bars inside a cropped picture: the padding added
    UNCERTAIN, //!< in the cropped picture or in the uncropped film: the larger bars
    UNCROPPED, //!< written for the uncropped film: the padding is in them already
    INVALID, //!< not a real picture area: the known bars
    MEASURED, //!< larger than the measured bars: those
  };

  void SetFrame(int width, int height)
  {
    m_width = width;
    m_height = height;
  }

  /*!
   * \param src the stream's offsets, zero without L5
   * \param cropped bars is the padding around a cropped frame, else the bars measured inside it
   * \param barsValid bars is known
   */
  DoviL5Offsets Resolve(const DoviL5Offsets& src,
                        bool cropped,
                        bool barsValid,
                        const DoviL5Offsets& bars)
  {
    // L5 that changes follows the film's scenes, L5 that never does can be a mistake
    if (m_seen && src != m_last)
      m_varies = true;
    m_seen = true;
    m_last = src;

    const DoviL5Offsets known = barsValid ? bars : DoviL5Offsets{};
    m_reason = Reason::NONE;
    m_hadBars = m_hadBars || src.Any();
    if (!src.Any())
    {
      // no bars in this scene of a film that has them in others: a full picture
      if (!cropped && m_hadBars)
        return src;
      if (known.Any())
        m_reason = Reason::BARS;
      return known;
    }
    if (m_width <= 0 || m_height <= 0)
      return src;
    return cropped && barsValid ? Cropped(src, bars) : Full(src, barsValid, known);
  }

  Reason GetReason() const { return m_reason; }

private:
  // active areas films have, x1000: 2.76:1 is the widest, 1.19:1 the narrowest in wide use
  static constexpr int AR_MAX = 2900;
  static constexpr int AR_MIN = 950;
  static constexpr std::array<int, 13> COMMON{1333, 1370, 1667, 1778, 1850, 1896, 2000,
                                              2200, 2350, 2390, 2400, 2550, 2760};

  // a film's shape, to within a share of 1/1000
  static bool Common(int aspect, int tolerance)
  {
    return std::any_of(COMMON.begin(), COMMON.end(), [&](int ar)
                       { return std::abs(aspect - ar) * 1000 <= ar * tolerance; });
  }

  static int Aspect(int width, int height)
  {
    return width > 0 && height > 0 ? static_cast<int>(int64_t{width} * 1000 / height) : 0;
  }

  // an area w x h with these bars; a frame outside the range itself says nothing about them
  static bool Plausible(int w, int h, const DoviL5Offsets& o)
  {
    const int aspect = Aspect(w - o.left - o.right, h - o.top - o.bottom);
    const int frame = Aspect(w, h);
    return aspect > 0 && (aspect <= AR_MAX || frame > AR_MAX) &&
           (aspect >= AR_MIN || frame < AR_MIN);
  }

  // one bar without its counterpart, in a frame that has a film's shape (a crop of one side
  // only leaves a real single bar)
  bool OneSided(const DoviL5Offsets& o) const
  {
    if (!Common(Aspect(m_width, m_height), 10))
      return false;
    const auto single = [](int a, int b, int size)
    {
      const int large = std::max(a, b);
      return large > std::max(4, size / 50) && std::min(a, b) <= std::max(4, large / 10);
    };
    return single(o.top, o.bottom, m_height) || single(o.left, o.right, m_width);
  }

  DoviL5Offsets Cropped(const DoviL5Offsets& src, const DoviL5Offsets& pad)
  {
    const auto same = [](int a, int b) { return std::abs(a - b) <= std::max(4, b / 50); };
    const bool repeats = pad.top ? same(src.top, pad.top) && same(src.bottom, pad.bottom)
                                 : same(src.left, pad.left) && same(src.right, pad.right);
    const bool includes = src.top >= pad.top - 4 && src.bottom >= pad.bottom - 4 &&
                          src.left >= pad.left - 4 && src.right >= pad.right - 4;
    const bool inFrame = Plausible(m_width, m_height, src);
    const bool inFilm =
        Plausible(m_width + pad.left + pad.right, m_height + pad.top + pad.bottom, src);

    if (CutsBothWays(src))
      m_cut = src;
    if (m_cut)
    {
      const auto left = [](int bar, int cut, int pad) { return pad + std::max(bar - cut, 0); };
      m_reason = Reason::UNCROPPED;
      return {left(src.top, m_cut->top, pad.top), left(src.bottom, m_cut->bottom, pad.bottom),
              left(src.left, m_cut->left, pad.left), left(src.right, m_cut->right, pad.right)};
    }
    if (repeats)
    {
      m_uncropped = true;
      m_reason = Reason::UNCROPPED;
      return pad.top ? DoviL5Offsets{pad.top, pad.bottom, src.left, src.right}
                     : DoviL5Offsets{src.top, src.bottom, pad.left, pad.right};
    }
    if (OneSided(src))
    {
      m_reason = Reason::INVALID;
      return pad;
    }
    // in the uncropped film's lines: the padding is a part of them
    if ((m_uncropped || !inFrame) && includes && inFilm)
    {
      m_uncropped = true;
      m_reason = Reason::UNCROPPED;
      return Larger(src, pad);
    }
    if (!inFrame)
    {
      m_reason = Reason::INVALID;
      return pad;
    }
    if (m_uncropped)
    {
      m_reason = Reason::UNCROPPED;
      return Larger(src, pad);
    }
    // both readings are possible: added only if that alone gives a film's shape
    const int added = Aspect(m_width - src.left - src.right, m_height - src.top - src.bottom);
    const int whole = Aspect(m_width + pad.left + pad.right - src.left - src.right,
                             m_height + pad.top + pad.bottom - src.top - src.bottom);
    if (!Common(added, 6) || Common(whole, 20))
    {
      m_reason = Reason::UNCERTAIN;
      return Larger(src, pad);
    }
    m_reason = Reason::ADDED;
    return {src.top + pad.top, src.bottom + pad.bottom, src.left + pad.left, src.right + pad.right};
  }

  DoviL5Offsets Full(const DoviL5Offsets& src, bool measured, const DoviL5Offsets& bars)
  {
    if (OneSided(src) || !Plausible(m_width, m_height, src))
    {
      m_reason = Reason::INVALID;
      return bars;
    }
    const int rows = m_height / 80;
    // not at the sides: a scan can't always tell a bar from a dark edge there
    if (measured && !m_varies && (src.top > bars.top + rows || src.bottom > bars.bottom + rows))
    {
      m_reason = Reason::MEASURED;
      return {std::min(src.top, bars.top), std::min(src.bottom, bars.bottom), src.left, src.right};
    }
    return src;
  }

  // the uncropped film's bars, when the frame is what they leave of it in width and in height:
  // the padding is then not a part of them, as it is with only the lines or the columns cut
  bool CutsBothWays(const DoviL5Offsets& o) const
  {
    const auto cuts = [&](int width, int height)
    {
      return o.left + o.right > 8 && o.top + o.bottom > 8 &&
             std::abs(width - o.left - o.right - m_width) <= 8 &&
             std::abs(height - o.top - o.bottom - m_height) <= 8;
    };
    return cuts(3840, 2160) || cuts(1920, 1080);
  }

  static DoviL5Offsets Larger(const DoviL5Offsets& a, const DoviL5Offsets& b)
  {
    return {std::max(a.top, b.top), std::max(a.bottom, b.bottom), std::max(a.left, b.left),
            std::max(a.right, b.right)};
  }

  int m_width{0};
  int m_height{0};
  DoviL5Offsets m_last;
  bool m_seen{false};
  bool m_hadBars{false};
  bool m_varies{false};
  std::optional<DoviL5Offsets> m_cut; //!< from the film to this frame, cropped both ways
  bool m_uncropped{false};
  Reason m_reason{Reason::NONE};
};

enum class DoviL5Scan
{
  OK, //!< the bars, none too
  VARIES, //!< the picture's shape changes in the film
  UNCLEAR, //!< dark scenes or no film's shape: nothing known
};

/*!
 * \brief The film's bars from what a scan measured in some of its pictures.
 *
 * Bars are centred, and a dark picture edge only makes one look larger: a picture's bar is the
 * smaller one of a pair, and the film's never larger than any picture's.
 *
 * \param samples the dark lines and columns at the four edges of each picture
 * \param[out] bars the bars, zero unless OK
 */
inline DoviL5Scan DoviL5FromScan(const std::vector<DoviL5Offsets>& samples,
                                 int width,
                                 int height,
                                 DoviL5Offsets& bars)
{
  constexpr int TOLERANCE = 5;
  bars = {};
  if (samples.empty() || width <= 0 || height <= 0)
    return DoviL5Scan::UNCLEAR;

  // the bar most pictures have, the smallest of those alike; -1 without a majority
  const auto pick = [](const std::vector<int>& values)
  {
    int best = -1;
    size_t bestCount = 0;
    for (const int value : values)
    {
      const size_t count = std::count_if(values.begin(), values.end(), [value](int other)
                                         { return other >= value && other <= value + TOLERANCE; });
      if (count > bestCount || (count == bestCount && value < best))
      {
        best = value;
        bestCount = count;
      }
    }
    return bestCount * 2 >= values.size() ? best : -1;
  };

  std::vector<int> rows;
  std::vector<int> cols;
  for (const DoviL5Offsets& s : samples)
  {
    rows.push_back(std::min(s.top, s.bottom));
    cols.push_back(std::abs(s.left - s.right) <= TOLERANCE ? std::min(s.left, s.right) : 0);
  }
  const int tb = pick(rows);
  if (tb < 0)
    return DoviL5Scan::UNCLEAR;
  const int lr = std::max(pick(cols), 0);

  for (const DoviL5Offsets& s : samples)
  {
    const int bar = std::min(s.top, s.bottom);
    const int area = height - s.top - s.bottom;
    // a letterboxed picture, not one that is dark
    const bool boxed = std::abs(s.top - s.bottom) <= TOLERANCE && area > 0 &&
                       int64_t{width} * 1000 <= int64_t{area} * 2900;
    if (bar < tb - TOLERANCE || std::min(s.left, s.right) < lr - TOLERANCE ||
        (boxed && bar > tb + std::max(TOLERANCE, height / 40)))
      return DoviL5Scan::VARIES;
  }

  const int areaWidth = width - 2 * lr;
  const int areaHeight = height - 2 * tb;
  if (areaWidth <= 0 || areaHeight <= 0)
    return DoviL5Scan::UNCLEAR;
  const int aspect = static_cast<int>(int64_t{areaWidth} * 1000 / areaHeight);
  if ((tb || lr) && (aspect < 1200 || aspect > 2900))
    return DoviL5Scan::UNCLEAR;
  bars = {tb, tb, lr, lr};
  return DoviL5Scan::OK;
}
