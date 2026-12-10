/*
 *  Copyright (C) 2024 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "utils/log.h"

#include <algorithm>
#include <vector>
#include <cmath>
#include <cstdint>
#include <limits>

#include "cores/VideoPlayer/DVDStreamInfo.h"

#include "HDR10PlusConvert.h"
#include "HDR10Plus.h"

#include <fmt/format.h>

extern "C"
{
#ifdef HAVE_LIBDOVI
#include <libdovi/rpu_parser.h>
#endif
}

// Nits to PQ
constexpr double ST2084_Y_MAX = 10000.0;
constexpr double ST2084_M1 = 2610.0 / 16384.0;
constexpr double ST2084_M2 = (2523.0 / 4096.0) * 128.0;
constexpr double ST2084_C1 = 3424.0 / 4096.0;
constexpr double ST2084_C2 = (2413.0 / 4096.0) * 32.0;
constexpr double ST2084_C3 = (2392.0 / 4096.0) * 32.0;

// L1 limits for CM v4.0 metadata, as libdovi and dovi_tool clamp them
// (ExtMetadataBlockLevel1::clamp_values_cm_version(V40)); 819 was the CM v2.9
// avg floor. dovi_generate_from_json does not clamp, so apply them here.
constexpr std::uint16_t L1_MIN_PQ_MAX_VALUE = 12;
constexpr std::uint16_t L1_MAX_PQ_MIN_VALUE = 2081;
constexpr std::uint16_t L1_MAX_PQ_MAX_VALUE = 4095;
constexpr std::uint16_t L1_AVG_PQ_MIN_VALUE = 1229;
// libdovi rejects the whole RPU when a Level 6 luminance field exceeds this.
constexpr std::uint32_t L6_LUMINANCE_MAX_VALUE = 10000;

int max_pq_to_nits(int pq) {
  if (pq < 2055) return 96;
  if (pq > 4095) return 10000;
  switch (pq) {
    case 3079: { return  1000; }
    case 3388: { return  2000; }
    case 3696: { return  4000; }
    case 4095: { return 10000; }
  }
  double pq_normalized = pq / 4095.0;
  double pq_pow = std::pow(pq_normalized, 1.0 / ST2084_M2);
  double num = std::max(pq_pow - ST2084_C1, 0.0);
  double den = ST2084_C2 - ST2084_C3 * pq_pow;
  if (std::abs(den) < std::numeric_limits<double>::epsilon()) {
    return 0;
  }
  return static_cast<int>(std::round(ST2084_Y_MAX * std::pow(num / den, 1.0 / ST2084_M1)));
}

static double nits_to_pq(double nits) {
  double y = nits / ST2084_Y_MAX;
  return std::pow((ST2084_C1 + ST2084_C2 * std::pow(y, ST2084_M1)) / (1.0 + ST2084_C3 * std::pow(y, ST2084_M1)), ST2084_M2);
}

static uint16_t cast_pq(double nits) {
  return static_cast<uint16_t>(std::round(nits_to_pq(nits) * 4095.0));
}

static uint16_t maximum_pq(const Hdr10PlusMetadata& meta, const PeakBrightnessSource& source) {

  if (meta.num_windows == 0) return 0;

  switch (source) {

    case PeakBrightnessSource::HistogramPlus:
    case PeakBrightnessSource::Histogram: {

      const auto& distributions = meta.luminance[0].distribution_maxrgb;
      if (distributions.empty()) return 0;

      auto max_value_it = std::max_element(distributions.begin(), distributions.end(),
                                  [](const auto& a, const auto& b) {
                                      return a.percentile < b.percentile;
                                  });
      const auto& max_value = *max_value_it;
      return cast_pq(static_cast<double>(max_value.percentile) / 10.0);
    }

    case PeakBrightnessSource::Histogram99: {

      const auto& distributions = meta.luminance[0].distribution_maxrgb;
      if (distributions.empty()) return 0;

      return cast_pq(static_cast<double>(distributions.back().percentile) / 10.0);
    }

    case PeakBrightnessSource::MaxScl: {

      const auto& max_scl = meta.luminance[0].maxscl;
      auto max_value = *std::max_element(max_scl, max_scl + sizeof(max_scl) / sizeof(max_scl[0]));
      return cast_pq(static_cast<double>(max_value) / 10.0);
    }

    case PeakBrightnessSource::MaxSclLuminance: {

      const auto& max_scl = meta.luminance[0].maxscl;
      double r = static_cast<double>(max_scl[0]);
      double g = static_cast<double>(max_scl[1]);
      double b = static_cast<double>(max_scl[2]);
      double luminance = (0.2627 * r) + (0.678 * g) + (0.0593 * b);
      return cast_pq(luminance / 10.0);

    }
  }

  return 0;
}

// Mean PQ of the maxRGB distribution, from any 1..15 percentile layout.
// Adapted from metadata_statistics() in CroqueMr's CB1
// (libreelec-CB1 commit 8d173a51, CB1/src/cb1_hdr10plus_dovi.c,
// GPL-2.0-or-later), itself a generalisation of the AVDVPlus HistogramPlus
// weights. Returns false for metadata that describes no distribution.
static bool histogram_average_pq(const Hdr10PlusMetadata& meta, double& mean_pq) {

  // ST 2094-40 values are multiples of 0.00001, 100000 = 10000 nits
  constexpr uint32_t ONE = 100000;
  const Luminance& lum = meta.luminance[0];
  const auto& d = lum.distribution_maxrgb;
  const uint16_t n = lum.num_distribution_maxrgb_percentiles;
  if (n < 1 || n > 15 || d.size() < n) return false;

  uint32_t peak = 0;
  for (uint32_t v : lum.maxscl) {
    if (v > ONE) return false;
    peak = std::max(peak, v);
  }
  if (lum.average_maxrgb > ONE) return false;

  // ST 2094-40 8.5.4: with application version 1 the entries at 5 and 10 are
  // not part of the distribution; version 0 with exactly 0 and 0.00255 there
  // is taken the same way.
  const bool reserved = n >= 3 && d[1].percentage == 5 && d[2].percentage == 10 &&
                        (meta.application_version >= 1 || (d[1].percentile == 0 && d[2].percentile == 255));

  double ps[17], vs[17];
  unsigned k = 0;
  unsigned last_percentage = 0;
  ps[k] = 0;
  vs[k++] = 0;
  for (uint16_t i = 0; i < n; i++) {
    const unsigned j = d[i].percentage;
    if (j > 100 || (i && j <= last_percentage) || d[i].percentile > ONE) return false;
    last_percentage = j;
    if (reserved && (i == 1 || i == 2)) continue;
    const double v = static_cast<double>(d[i].percentile);
    if (d[i].percentile > peak || (k > 1 && v < vs[k - 1])) return false;
    ps[k] = j == 99 ? 0.9998 : j / 100.0;
    vs[k++] = v;
  }
  if (k < 3) return false;
  vs[0] = vs[1];
  ps[k] = 1;
  vs[k] = std::max(static_cast<double>(peak), vs[k - 1]);
  k++;

  // AverageMaxRGB must lie within the bounds of the distribution, give or
  // take one source step.
  double minimum_mean = 0, maximum_mean = 0;
  for (unsigned i = 0; i + 1 < k; i++) {
    const double width = ps[i + 1] - ps[i];
    minimum_mean += (i ? vs[i] : 0) * width;
    maximum_mean += vs[i + 1] * width;
  }
  const double average = static_cast<double>(lum.average_maxrgb);
  if (average + 1 < minimum_mean || average > maximum_mean + 1) return false;

  double es[17];
  for (unsigned i = 0; i < k; i++)
    es[i] = nits_to_pq(vs[i] / 10.0);
  // MaxSCL bounds the tail above the last percentile but does not describe it
  es[k - 1] = es[k - 2];
  mean_pq = 0;
  for (unsigned i = 0; i + 1 < k; i++)
    mean_pq += (ps[i + 1] - ps[i]) * (es[i] + es[i + 1]) / 2.0;
  return true;
}

static uint16_t average_pq(const Hdr10PlusMetadata& meta, const PeakBrightnessSource& source) {

  if (meta.num_windows == 0) return 0;

  double mean_pq = 0;
  if ((source == PeakBrightnessSource::HistogramPlus) && histogram_average_pq(meta, mean_pq))
    return static_cast<uint16_t>(std::round(mean_pq * 4095.0));

  // The general estimator rejected the histogram. On the common 9-entry
  // layout keep the previous fixed-weight estimate (5/10 always treated as
  // reserved) instead of dropping to PQ(AverageMaxRGB): a version-0 stream
  // with real data in those entries would otherwise jump ~500 codes darker
  // and could pump between scenes. Never worse than before the port.
  if ((source == PeakBrightnessSource::HistogramPlus) &&
      (meta.luminance[0].num_distribution_maxrgb_percentiles == 9) &&
      (meta.luminance[0].distribution_maxrgb[1].percentage == 5) &&
      (meta.luminance[0].distribution_maxrgb[2].percentage == 10)) {

    double pq1 = nits_to_pq(static_cast<double>(meta.luminance[0].distribution_maxrgb[0].percentile) / 10.0);
    double pq2 = nits_to_pq(static_cast<double>(meta.luminance[0].distribution_maxrgb[3].percentile) / 10.0);
    double pq3 = nits_to_pq(static_cast<double>(meta.luminance[0].distribution_maxrgb[4].percentile) / 10.0);
    double pq4 = nits_to_pq(static_cast<double>(meta.luminance[0].distribution_maxrgb[5].percentile) / 10.0);
    double pq5 = nits_to_pq(static_cast<double>(meta.luminance[0].distribution_maxrgb[6].percentile) / 10.0);
    double pq6 = nits_to_pq(static_cast<double>(meta.luminance[0].distribution_maxrgb[7].percentile) / 10.0);
    double pq7 = nits_to_pq(static_cast<double>(meta.luminance[0].distribution_maxrgb[8].percentile) / 10.0);

    double old_mean_pq = (pq1 + pq2) / 2.0 * 0.2400 +
                         (pq2 + pq3) / 2.0 * 0.2500 +
                         (pq3 + pq4) / 2.0 * 0.2500 +
                         (pq4 + pq5) / 2.0 * 0.1500 +
                         (pq5 + pq6) / 2.0 * 0.0500 +
                         (pq6 + pq7) / 2.0 * 0.0498;

    return static_cast<uint16_t>(std::round(old_mean_pq * 4095.0));
  }

  return cast_pq(static_cast<double>(meta.luminance[0].average_maxrgb) / 10.0);
}

static uint16_t clamp16(uint16_t d, uint16_t min, uint16_t max) {
  uint16_t t = d < min ? min : d;
  return t > max ? max : t;
}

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

static std::vector<uint8_t> last_rpu;
static Hdr10PlusPqValues last_pq = {};

std::vector<uint8_t> create_rpu_nalu_for_hdr10plus(
  const Hdr10PlusMetadata& meta,
  const PeakBrightnessSource& peak_source,
  const HDRStaticMetadataInfo& hdrStaticMetadataInfo,
  bool capMaxPqAtSource)
{
  // Out-of-range mastering values make libdovi reject the RPU: treat them as
  // absent (the minimum, in 0.0001 nit units, needs a valid peak).
  const uint32_t maxLum =
      hdrStaticMetadataInfo.max_lum <= L6_LUMINANCE_MAX_VALUE ? hdrStaticMetadataInfo.max_lum : 0;
  const uint32_t minLum =
      maxLum != 0 && hdrStaticMetadataInfo.min_lum <= L6_LUMINANCE_MAX_VALUE
          ? hdrStaticMetadataInfo.min_lum
          : 0;

  uint16_t min_pq = 0;
  if (minLum == 0)
    min_pq = 0;
  else if (minLum < 2)
    min_pq = 7;
  else if (minLum < 5)
    min_pq = 10;
  else if (minLum < 10)
    min_pq = 17;
  else if (minLum < 20)
    min_pq = 26;
  else if (minLum < 50)
    min_pq = 38;
  else
    min_pq = 62;

  uint16_t source_min_pq = min_pq;
  uint16_t source_max_pq = 3079;
  switch (maxLum) {
      case 0:     { source_max_pq = 3079; break; }
      case 1000:  { source_max_pq = 3079; break; }
      case 2000:  { source_max_pq = 3388; break; }
      case 4000:  { source_max_pq = 3696; break; }
      case 10000: { source_max_pq = 4095; break; }
      default:    { source_max_pq = cast_pq(maxLum); break; }
  }

  uint16_t max_pq = maximum_pq(meta, peak_source);
  if (max_pq == 0) {
    switch (maxLum) {
      case 1000:  { max_pq = 3079; break; }
      case 2000:  { max_pq = 3388; break; }
      case 4000:  { max_pq = 3696; break; }
      case 10000: { max_pq = 4095; break; }
      default:    { max_pq = 3079; break; }
    }
  }

  uint16_t avg_pq = average_pq(meta, peak_source);

  Hdr10PlusPqValues pq = {};
  pq.source_min_pq = source_min_pq;
  pq.source_max_pq = source_max_pq;
  // source_min_pq keeps the mastering black; L1 min may carry at most 12
  pq.min_pq = std::min(min_pq, L1_MIN_PQ_MAX_VALUE);
  // HDR10+ maxscl/histogram may legally exceed the mastering peak. An L1 max_pq
  // above source_max_pq breaks a TV's DV tone mapping (red screen on TV-led),
  // so cap it there only; box-side tone mapping would lose those highlights.
  pq.max_pq = clamp16(max_pq, L1_MAX_PQ_MIN_VALUE,
                      capMaxPqAtSource ? source_max_pq : L1_MAX_PQ_MAX_VALUE);
  pq.avg_pq = clamp16(avg_pq, L1_AVG_PQ_MIN_VALUE, (pq.max_pq - 1));
  pq.max_display_mastering_luminance = static_cast<uint16_t>(maxLum);
  pq.min_display_mastering_luminance = static_cast<uint16_t>(minLum);
  pq.max_content_light_level =
      hdrStaticMetadataInfo.max_cll <= L6_LUMINANCE_MAX_VALUE ? hdrStaticMetadataInfo.max_cll : 0;
  pq.max_frame_average_light_level =
      hdrStaticMetadataInfo.max_fall <= L6_LUMINANCE_MAX_VALUE ? hdrStaticMetadataInfo.max_fall : 0;

  if (pq == last_pq)
    return last_rpu;

  last_pq = pq;

#ifdef HAVE_LIBDOVI
  std::string json = fmt::format(
    R"({{"profile":"8.1","cm_version":"V40","long_play_mode":true,"length":1,)"
    R"("source_min_pq":{},"source_max_pq":{},)"
    R"("level6":{{"max_display_mastering_luminance":{},"min_display_mastering_luminance":{},)"
    R"("max_content_light_level":{},"max_frame_average_light_level":{}}},)"
    R"("default_metadata_blocks":[{{"Level1":{{"min_pq":{},"max_pq":{},"avg_pq":{}}}}}],)"
    R"("shots":[{{"start":0,"duration":1}}]}})",
    pq.source_min_pq, pq.source_max_pq,
    pq.max_display_mastering_luminance, pq.min_display_mastering_luminance,
    pq.max_content_light_level, pq.max_frame_average_light_level,
    pq.min_pq, pq.max_pq, pq.avg_pq);

  // On failure keep the last good RPU: TV-led DV needs one on every frame, and
  // last_pq now holds the failed values, so this warns once per scene.
  bool written = false;
  const DoviRpuOpaqueList* list = dovi_generate_from_json(json.c_str());
  if (list && list->len > 0 && list->list && list->list[0])
  {
    DoviRpuOpaque* rpu = list->list[0];
    const DoviData* data = dovi_write_unspec62_nalu(rpu);
    if (data && data->len > 0)
    {
      last_rpu.assign(data->data, data->data + data->len);
      written = true;
    }
    if (data)
      dovi_data_free(data);
  }
  if (!written)
    CLog::Log(LOGWARNING, "HDR10PlusConvert: libdovi made no RPU ({}), keeping the last one",
              list && list->error ? list->error : "no data");
  // libdovi 3.4.0 rebuilds a Vec from list even when empty, and its error
  // results carry a null one: hand it a valid empty slot before freeing.
  DoviRpuOpaque* emptyList = nullptr;
  if (list && list->len == 0 && !list->list)
    const_cast<DoviRpuOpaqueList*>(list)->list = &emptyList;
  dovi_rpu_list_free(list);
#endif

  CLog::Log(LOGINFO, "HDR10PlusConvert::create_rpu_nalu_for_hdr10plus min_pq [{}] max_pq [{}] avg_pq [{}] mdml max [{}] mdml min [{}] cll [{}] fall [{}]",
    pq.min_pq, pq.max_pq, pq.avg_pq,
    pq.max_display_mastering_luminance, pq.min_display_mastering_luminance,
    pq.max_content_light_level, pq.max_frame_average_light_level);

  return last_rpu;
}
