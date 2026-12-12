/*
 *  Copyright (C) 2024 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/VideoPlayer/DVDStreamInfo.h"

#include "HDR10Plus.h"

#include <cstdint>
#include <vector>

enum class PeakBrightnessSource {
  Histogram = 0,
  Histogram99,
  MaxScl,
  MaxSclLuminance,
  HistogramPlus
};

struct Hdr10PlusPqValues {
  uint16_t source_min_pq;
  uint16_t source_max_pq;
  uint16_t min_pq;
  uint16_t max_pq;
  uint16_t avg_pq;
  uint16_t max_display_mastering_luminance;
  uint16_t min_display_mastering_luminance;
  uint16_t max_content_light_level;
  uint16_t max_frame_average_light_level;

  bool operator==(const Hdr10PlusPqValues& o) const {
    return source_min_pq == o.source_min_pq && source_max_pq == o.source_max_pq &&
           min_pq == o.min_pq && max_pq == o.max_pq && avg_pq == o.avg_pq &&
           max_display_mastering_luminance == o.max_display_mastering_luminance &&
           min_display_mastering_luminance == o.min_display_mastering_luminance &&
           max_content_light_level == o.max_content_light_level &&
           max_frame_average_light_level == o.max_frame_average_light_level;
  }
};

// The last RPU made and the values it was made from: one per converter (stream), so a new title
// never inherits another title's RPU when libdovi rejects its first frame
struct Hdr10PlusRpuCache
{
  std::vector<uint8_t> rpu;
  Hdr10PlusPqValues pq = {};
};

std::vector<uint8_t> create_rpu_nalu_for_hdr10plus(
  Hdr10PlusRpuCache& cache,
  const Hdr10PlusMetadata& meta,
  const PeakBrightnessSource& peak_source,
  const HDRStaticMetadataInfo& hdrStaticMetadataInfo,
  bool capMaxPqAtSource);
