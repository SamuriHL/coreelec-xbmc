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
 * guess must leave a bar unmasked, never cut the picture.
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
    if (!src.Any())
    {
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
    static constexpr std::array<int, 13> COMMON{1333, 1370, 1667, 1778, 1850, 1896, 2000,
                                                2200, 2350, 2390, 2400, 2550, 2760};
    const int aspect = Aspect(m_width, m_height);
    if (std::none_of(COMMON.begin(), COMMON.end(),
                     [aspect](int ar) { return std::abs(aspect - ar) * 100 <= ar; }))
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

    if (repeats)
    {
      m_uncropped = true;
      m_reason = Reason::UNCROPPED;
      return pad;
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
    const int cols = m_width / 80;
    if (measured && !m_varies &&
        (src.top > bars.top + rows || src.bottom > bars.bottom + rows ||
         src.left > bars.left + cols || src.right > bars.right + cols))
    {
      m_reason = Reason::MEASURED;
      return {std::min(src.top, bars.top), std::min(src.bottom, bars.bottom),
              std::min(src.left, bars.left), std::min(src.right, bars.right)};
    }
    return src;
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
  bool m_varies{false};
  bool m_uncropped{false};
  Reason m_reason{Reason::NONE};
};
