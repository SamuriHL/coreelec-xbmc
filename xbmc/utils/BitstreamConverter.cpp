/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "utils/log.h"

#include <assert.h>

#ifndef UINT16_MAX
#define UINT16_MAX (65535U)
#endif

#include "BitstreamConverter.h"
#include "utils/StringUtils.h"
#include "HevcSei.h"
#if defined(HAS_LIBAMCODEC)
#include "utils/AMLUtils.h"
#endif

#include <algorithm>
#include <cmath>
#include <limits>

extern "C"
{
#include <libavutil/intreadwrite.h>
}

namespace
{
// HDR10+ -> DV: cap the L1 scene peak at the mastering peak only where the TV
// parses the RPU (TV-led DV out); box-side tone mapping keeps the highlights.
bool CapHdr10PlusPeakAtSource()
{
#if defined(HAS_LIBAMCODEC)
  return aml_dv_tvled_output_active();
#else
  return true;
#endif
}
} // namespace

enum
{
  AVC_NAL_SLICE = 1,
  AVC_NAL_DPA,
  AVC_NAL_DPB,
  AVC_NAL_DPC,
  AVC_NAL_IDR_SLICE,
  AVC_NAL_SEI,
  AVC_NAL_SPS,
  AVC_NAL_PPS,
  AVC_NAL_AUD,
  AVC_NAL_END_SEQUENCE,
  AVC_NAL_END_STREAM,
  AVC_NAL_FILLER_DATA,
  AVC_NAL_SPS_EXT,
  AVC_NAL_AUXILIARY_SLICE = 19
};

enum
{
  HEVC_NAL_TRAIL_N = 0,
  HEVC_NAL_TRAIL_R = 1,
  HEVC_NAL_TSA_N = 2,
  HEVC_NAL_TSA_R = 3,
  HEVC_NAL_STSA_N = 4,
  HEVC_NAL_STSA_R = 5,
  HEVC_NAL_RADL_N = 6,
  HEVC_NAL_RADL_R = 7,
  HEVC_NAL_RASL_N = 8,
  HEVC_NAL_RASL_R = 9,
  HEVC_NAL_BLA_W_LP = 16,
  HEVC_NAL_BLA_W_RADL = 17,
  HEVC_NAL_BLA_N_LP = 18,
  HEVC_NAL_IDR_W_RADL = 19,
  HEVC_NAL_IDR_N_LP = 20,
  HEVC_NAL_CRA_NUT = 21,
  HEVC_NAL_VPS = 32,
  HEVC_NAL_SPS = 33,
  HEVC_NAL_PPS = 34,
  HEVC_NAL_AUD = 35,
  HEVC_NAL_EOS_NUT = 36,
  HEVC_NAL_EOB_NUT = 37,
  HEVC_NAL_FD_NUT = 38,
  HEVC_NAL_SEI_PREFIX = 39,
  HEVC_NAL_SEI_SUFFIX = 40,
  HEVC_NAL_UNSPEC62 = 62, // Dolby Vision RPU
  HEVC_NAL_UNSPEC63 = 63 // Dolby Vision EL
};

enum
{
  VVC_TRAIL_NUT = 0,
  VVC_STSA_NUT = 1,
  VVC_RADL_NUT = 2,
  VVC_RASL_NUT = 3,
  VVC_RSV_VCL_4 = 4,
  VVC_RSV_VCL_5 = 5,
  VVC_RSV_VCL_6 = 6,
  VVC_IDR_W_RADL = 7,
  VVC_IDR_N_LP = 8,
  VVC_CRA_NUT = 9,
  VVC_GDR_NUT = 10,
  VVC_RSV_IRAP_11 = 11,
  VVC_OPI_NUT = 12,
  VVC_DCI_NUT = 13,
  VVC_VPS_NUT = 14,
  VVC_SPS_NUT = 15,
  VVC_PPS_NUT = 16,
  VVC_PREFIX_APS_NUT = 17,
  VVC_SUFFIX_APS_NUT = 18,
  VVC_PH_NUT = 19,
  VVC_AUD_NUT = 20,
  VVC_EOS_NUT = 21,
  VVC_EOB_NUT = 22,
  VVC_PREFIX_SEI_NUT = 23,
  VVC_SUFFIX_SEI_NUT = 24,
  VVC_FD_NUT = 25,
  VVC_RSV_NVCL_26 = 26,
  VVC_RSV_NVCL_27 = 27,
  VVC_UNSPEC_28 = 28,
  VVC_UNSPEC_29 = 29,
  VVC_UNSPEC_30 = 30,
  VVC_UNSPEC_31 = 31,
};

enum
{
  SEI_BUFFERING_PERIOD = 0,
  SEI_PIC_TIMING,
  SEI_PAN_SCAN_RECT,
  SEI_FILLER_PAYLOAD,
  SEI_USER_DATA_REGISTERED_ITU_T_T35,
  SEI_USER_DATA_UNREGISTERED,
  SEI_RECOVERY_POINT,
  SEI_DEC_REF_PIC_MARKING_REPETITION,
  SEI_SPARE_PIC,
  SEI_SCENE_INFO,
  SEI_SUB_SEQ_INFO,
  SEI_SUB_SEQ_LAYER_CHARACTERISTICS,
  SEI_SUB_SEQ_CHARACTERISTICS,
  SEI_FULL_FRAME_FREEZE,
  SEI_FULL_FRAME_FREEZE_RELEASE,
  SEI_FULL_FRAME_SNAPSHOT,
  SEI_PROGRESSIVE_REFINEMENT_SEGMENT_START,
  SEI_PROGRESSIVE_REFINEMENT_SEGMENT_END,
  SEI_MOTION_CONSTRAINED_SLICE_GROUP_SET,
  SEI_FILM_GRAIN_CHARACTERISTICS,
  SEI_DEBLOCKING_FILTER_DISPLAY_PREFERENCE,
  SEI_STEREO_VIDEO_INFO,
  SEI_POST_FILTER_HINTS,
  SEI_TONE_MAPPING
};

/*
 *  GStreamer h264 parser
 *  Copyright (C) 2005 Michal Benes <michal.benes@itonis.tv>
 *            (C) 2008 Wim Taymans <wim.taymans@gmail.com>
 *  gsth264parse.c
 *
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *  See LICENSES/README.md for more information.
 */
static void nal_bs_init(nal_bitstream* bs, const uint8_t* data, size_t size)
{
  bs->data = data;
  bs->end = data + size;
  bs->head = 0;
  // fill with something other than 0 to detect
  //  emulation prevention bytes
  bs->cache = 0xffffffff;
}

static uint32_t nal_bs_read(nal_bitstream* bs, int n)
{
  uint32_t res = 0;
  int shift;

  if (n == 0)
    return res;

  // fill up the cache if we need to
  while (bs->head < n)
  {
    uint8_t a_byte;
    bool check_three_byte;

    check_three_byte = true;
  next_byte:
    if (bs->data >= bs->end)
    {
      // we're at the end, can't produce more than head number of bits
      n = bs->head;
      break;
    }
    // get the byte, this can be an emulation_prevention_three_byte that we need
    // to ignore.
    a_byte = *bs->data++;
    if (check_three_byte && a_byte == 0x03 && ((bs->cache & 0xffff) == 0))
    {
      // next byte goes unconditionally to the cache, even if it's 0x03
      check_three_byte = false;
      goto next_byte;
    }
    // shift bytes in cache, moving the head bits of the cache left
    bs->cache = (bs->cache << 8) | a_byte;
    bs->head += 8;
  }

  // bring the required bits down and truncate
  if ((shift = bs->head - n) > 0)
    res = static_cast<uint32_t>(bs->cache >> shift);
  else
    res = static_cast<uint32_t>(bs->cache);

  // mask out required bits
  if (n < 32)
    res &= (1 << n) - 1;
  bs->head = shift;

  return res;
}

static bool nal_bs_eos(nal_bitstream* bs)
{
  return (bs->data >= bs->end) && (bs->head == 0);
}

// read unsigned Exp-Golomb code
static int nal_bs_read_ue(nal_bitstream* bs)
{
  int i = 0;

  while (nal_bs_read(bs, 1) == 0 && !nal_bs_eos(bs) && i < 31)
    i++;

  return ((1 << i) - 1 + nal_bs_read(bs, i));
}

// Defined below with the other bitstream primitives; needed here first.
static int nal_bs_read_se(nal_bitstream* bs);

// ---------------------------------------------------------------------------
// HEVC SPS parsing, only to recover the VUI transfer characteristic.
//
// Some HEVC MKVs declare BT.2020-10 in the container while the elementary
// stream's own VUI says ARIB STD-B67 (HLG). The container value wins in
// ffmpeg's codecpar, so the stream is played with the wrong EOTF.
// CDVDDemuxFFmpeg::DetermineHdrType() consults this to break that tie.
//
// Everything here is read-only and fails closed: any short read, unexpected
// value or missing VUI returns nullopt and leaves the caller on the container's
// classification.
// ---------------------------------------------------------------------------
static const uint8_t* hevc_find_sps_nal(const uint8_t* extradata, size_t size,
                                        size_t& sps_nal_size)
{
  if (!extradata || size < 8) return nullptr;

  if (extradata[0] == 0x01)
  {
    if (size < 23) return nullptr;
    size_t pos = 22;
    uint8_t num_arrays = extradata[pos++];

    for (uint8_t i = 0; i < num_arrays; i++)
    {
      if (pos + 3 > size) return nullptr;
      uint8_t nal_type = extradata[pos++] & 0x3F;
      uint16_t num_nalus = (extradata[pos] << 8) | extradata[pos + 1];
      pos += 2;

      for (uint16_t j = 0; j < num_nalus; j++)
      {
        if (pos + 2 > size) return nullptr;
        uint16_t nal_size = (extradata[pos] << 8) | extradata[pos + 1];
        pos += 2;
        if (pos + nal_size > size) return nullptr;

        if (nal_type == HEVC_NAL_SPS)
        {
          sps_nal_size = nal_size;
          return extradata + pos;
        }
        pos += nal_size;
      }
    }
    return nullptr;
  }

  for (size_t pos = 0; pos + 4 < size; pos++)
  {
    size_t header_len = 0;
    if (extradata[pos] == 0 && extradata[pos + 1] == 0 &&
        extradata[pos + 2] == 0 && extradata[pos + 3] == 1)
      header_len = 4;
    else if (extradata[pos] == 0 && extradata[pos + 1] == 0 && extradata[pos + 2] == 1)
      header_len = 3;

    if (header_len == 0) continue;

    size_t nal_start = pos + header_len;
    if (nal_start + 2 > size) return nullptr;

    uint8_t nal_type = (extradata[nal_start] >> 1) & 0x3F;
    if (nal_type != HEVC_NAL_SPS) continue;

    size_t end = size;
    for (size_t s = nal_start + 2; s + 2 < size; s++)
    {
      if (extradata[s] == 0 && extradata[s + 1] == 0 && extradata[s + 2] == 1)
      {
        end = s;
        break;
      }
      if (s + 3 < size && extradata[s] == 0 && extradata[s + 1] == 0 &&
          extradata[s + 2] == 0 && extradata[s + 3] == 1)
      {
        end = s;
        break;
      }
    }

    sps_nal_size = end - nal_start;
    return extradata + nal_start;
  }

  return nullptr;
}


static bool hevc_skip_profile_tier_level(nal_bitstream& bs, int max_sub_layers_minus1)
{
  nal_bs_read(&bs, 2);
  nal_bs_read(&bs, 1);
  nal_bs_read(&bs, 5);
  nal_bs_read(&bs, 32);
  nal_bs_read(&bs, 16);
  nal_bs_read(&bs, 16);
  nal_bs_read(&bs, 16);
  nal_bs_read(&bs, 8);

  std::vector<bool> sub_layer_profile_present(max_sub_layers_minus1, false);
  std::vector<bool> sub_layer_level_present(max_sub_layers_minus1, false);
  for (int i = 0; i < max_sub_layers_minus1; i++)
  {
    sub_layer_profile_present[i] = (nal_bs_read(&bs, 1) != 0);
    sub_layer_level_present[i] = (nal_bs_read(&bs, 1) != 0);
  }

  if (max_sub_layers_minus1 > 0)
  {
    for (int i = max_sub_layers_minus1; i < 8; i++)
      nal_bs_read(&bs, 2);
  }

  for (int i = 0; i < max_sub_layers_minus1; i++)
  {
    if (sub_layer_profile_present[i])
    {
      nal_bs_read(&bs, 2);
      nal_bs_read(&bs, 1);
      nal_bs_read(&bs, 5);
      nal_bs_read(&bs, 32);
      nal_bs_read(&bs, 16);
      nal_bs_read(&bs, 16);
      nal_bs_read(&bs, 16);
    }
    if (sub_layer_level_present[i])
      nal_bs_read(&bs, 8);
  }

  return !nal_bs_eos(&bs);
}

static void hevc_skip_scaling_list_data(nal_bitstream& bs)
{
  for (int sizeId = 0; sizeId < 4; sizeId++)
  {
    int step = (sizeId == 3) ? 3 : 1;
    for (int matrixId = 0; matrixId < 6; matrixId += step)
    {
      int scaling_list_pred_mode_flag = nal_bs_read(&bs, 1);
      if (!scaling_list_pred_mode_flag)
      {
        nal_bs_read_ue(&bs);
      }
      else
      {
        int coefNum = std::min(64, 1 << (4 + (sizeId << 1)));
        if (sizeId > 1)
          nal_bs_read_se(&bs);
        for (int i = 0; i < coefNum; i++)
          nal_bs_read_se(&bs);
      }
    }
  }
}

static bool hevc_parse_st_ref_pic_set(nal_bitstream& bs, int stRpsIdx,
                                      int num_short_term_ref_pic_sets,
                                      std::vector<int>& numDeltaPocs)
{
  bool inter_pred_flag = false;
  if (stRpsIdx != 0)
    inter_pred_flag = (nal_bs_read(&bs, 1) != 0);

  if (inter_pred_flag)
  {
    int delta_idx_minus1 = 0;
    if (stRpsIdx == num_short_term_ref_pic_sets)
      delta_idx_minus1 = nal_bs_read_ue(&bs);
    nal_bs_read(&bs, 1);
    nal_bs_read_ue(&bs);

    int refRpsIdx = stRpsIdx - (delta_idx_minus1 + 1);
    if (refRpsIdx < 0 || refRpsIdx >= static_cast<int>(numDeltaPocs.size()))
      return false;
    int refNumDeltaPocs = numDeltaPocs[refRpsIdx];

    int numDelta = 0;
    for (int j = 0; j <= refNumDeltaPocs; j++)
    {
      int used_by_curr_pic_flag = nal_bs_read(&bs, 1);
      int use_delta_flag = 1;
      if (!used_by_curr_pic_flag)
        use_delta_flag = nal_bs_read(&bs, 1);
      if (used_by_curr_pic_flag || use_delta_flag)
        numDelta++;
    }
    numDeltaPocs[stRpsIdx] = numDelta;
  }
  else
  {
    int num_negative_pics = nal_bs_read_ue(&bs);
    int num_positive_pics = nal_bs_read_ue(&bs);

    if (num_negative_pics < 0 || num_negative_pics > 64 ||
        num_positive_pics < 0 || num_positive_pics > 64)
      return false;

    for (int i = 0; i < num_negative_pics; i++)
    {
      nal_bs_read_ue(&bs);
      nal_bs_read(&bs, 1);
    }
    for (int i = 0; i < num_positive_pics; i++)
    {
      nal_bs_read_ue(&bs);
      nal_bs_read(&bs, 1);
    }
    numDeltaPocs[stRpsIdx] = num_negative_pics + num_positive_pics;
  }

  return !nal_bs_eos(&bs);
}


std::optional<uint8_t> CBitstreamConverter::hevc_extract_sps_vui_transfer(
    const uint8_t* extradata, size_t size)
{
  size_t sps_nal_size = 0;
  const uint8_t* sps_nal = hevc_find_sps_nal(extradata, size, sps_nal_size);
  if (!sps_nal || sps_nal_size < 3) return std::nullopt;

  nal_bitstream bs;
  nal_bs_init(&bs, sps_nal + 2, sps_nal_size - 2);

  nal_bs_read(&bs, 4);
  int max_sub_layers_minus1 = nal_bs_read(&bs, 3);
  nal_bs_read(&bs, 1);

  if (!hevc_skip_profile_tier_level(bs, max_sub_layers_minus1))
    return std::nullopt;

  nal_bs_read_ue(&bs);

  int chroma_format_idc = nal_bs_read_ue(&bs);
  if (chroma_format_idc == 3)
    nal_bs_read(&bs, 1);

  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);

  if (nal_bs_read(&bs, 1))
  {
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
  }

  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);
  int log2_max_pic_order_cnt_lsb_minus4 = nal_bs_read_ue(&bs);

  int sps_sub_layer_ordering_info_present_flag = nal_bs_read(&bs, 1);
  int start_layer = sps_sub_layer_ordering_info_present_flag ? 0 : max_sub_layers_minus1;
  for (int i = start_layer; i <= max_sub_layers_minus1; i++)
  {
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
  }

  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);

  int scaling_list_enabled_flag = nal_bs_read(&bs, 1);
  if (scaling_list_enabled_flag)
  {
    int sps_scaling_list_data_present_flag = nal_bs_read(&bs, 1);
    if (sps_scaling_list_data_present_flag)
      hevc_skip_scaling_list_data(bs);
  }

  nal_bs_read(&bs, 1);
  nal_bs_read(&bs, 1);
  int pcm_enabled_flag = nal_bs_read(&bs, 1);
  if (pcm_enabled_flag)
  {
    nal_bs_read(&bs, 4);
    nal_bs_read(&bs, 4);
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
    nal_bs_read(&bs, 1);
  }

  int num_short_term_ref_pic_sets = nal_bs_read_ue(&bs);
  if (num_short_term_ref_pic_sets < 0 || num_short_term_ref_pic_sets > 64)
    return std::nullopt;

  std::vector<int> numDeltaPocs(num_short_term_ref_pic_sets, 0);
  for (int i = 0; i < num_short_term_ref_pic_sets; i++)
  {
    if (!hevc_parse_st_ref_pic_set(bs, i, num_short_term_ref_pic_sets, numDeltaPocs))
      return std::nullopt;
  }

  if (nal_bs_read(&bs, 1))
  {
    int num_long_term_ref_pics_sps = nal_bs_read_ue(&bs);
    if (num_long_term_ref_pics_sps < 0 || num_long_term_ref_pics_sps > 32)
      return std::nullopt;
    int poc_bits = log2_max_pic_order_cnt_lsb_minus4 + 4;
    if (poc_bits < 4 || poc_bits > 16) return std::nullopt;
    for (int i = 0; i < num_long_term_ref_pics_sps; i++)
    {
      nal_bs_read(&bs, poc_bits);
      nal_bs_read(&bs, 1);
    }
  }

  nal_bs_read(&bs, 1);
  nal_bs_read(&bs, 1);

  int vui_parameters_present_flag = nal_bs_read(&bs, 1);
  if (!vui_parameters_present_flag) return std::nullopt;

  if (nal_bs_read(&bs, 1))
  {
    int aspect_ratio_idc = nal_bs_read(&bs, 8);
    if (aspect_ratio_idc == 255)
    {
      nal_bs_read(&bs, 16);
      nal_bs_read(&bs, 16);
    }
  }

  if (nal_bs_read(&bs, 1))
    nal_bs_read(&bs, 1);

  if (nal_bs_read(&bs, 1))
  {
    nal_bs_read(&bs, 3);
    nal_bs_read(&bs, 1);
    if (nal_bs_read(&bs, 1))
    {
      nal_bs_read(&bs, 8);
      uint8_t transfer = static_cast<uint8_t>(nal_bs_read(&bs, 8));
      return transfer;
    }
  }

  return std::nullopt;
}

// read signed Exp-Golomb code
static int nal_bs_read_se(nal_bitstream *bs)
{
  int i = 0;

  i = nal_bs_read_ue (bs);
  /* (-1)^(i+1) Ceil (i / 2) */
  i = (i + 1) / 2 * (i & 1 ? 1 : -1);

  return i;
}

static const uint8_t* avc_find_startcode_internal(const uint8_t* p, const uint8_t* end)
{
  const uint8_t* a = p + 4 - ((intptr_t)p & 3);

  for (end -= 3; p < a && p < end; p++)
  {
    if (p[0] == 0 && p[1] == 0 && p[2] == 1)
      return p;
  }

  for (end -= 3; p < end; p += 4)
  {
    uint32_t x = *(const uint32_t*)p;
    if ((x - 0x01010101) & (~x) & 0x80808080) // generic
    {
      if (p[1] == 0)
      {
        if (p[0] == 0 && p[2] == 1)
          return p;
        if (p[2] == 0 && p[3] == 1)
          return p + 1;
      }
      if (p[3] == 0)
      {
        if (p[2] == 0 && p[4] == 1)
          return p + 2;
        if (p[4] == 0 && p[5] == 1)
          return p + 3;
      }
    }
  }

  for (end += 3; p < end; p++)
  {
    if (p[0] == 0 && p[1] == 0 && p[2] == 1)
      return p;
  }

  return end + 3;
}

static const uint8_t* avc_find_startcode(const uint8_t* p, const uint8_t* end)
{
  const uint8_t* out = avc_find_startcode_internal(p, end);
  if (p < out && out < end && !out[-1])
    out--;
  return out;
}

static uint8_t hevc_layer_id(const uint8_t* nal)
{
  return ((nal[0] & 0x1) << 5) | (nal[1] >> 3);
}

// baseLayerOnly: a kept non-base layer's VPS/SPS does not start the decoder
static bool hevc_has_parameter_set(const uint8_t* data, int size, bool baseLayerOnly = false)
{
  const uint8_t* const end = data + size;
  const uint8_t* nal = avc_find_startcode(data, end);
  while (nal < end)
  {
    while (nal < end && !*nal)
      ++nal;
    if (nal >= end || *nal++ != 1 || nal >= end)
      break;

    const uint8_t unitType = (*nal >> 1) & 0x3f;
    if ((unitType == HEVC_NAL_VPS || unitType == HEVC_NAL_SPS) &&
        (!baseLayerOnly || (end - nal >= 2 && hevc_layer_id(nal) == 0)))
      return true;
    nal = avc_find_startcode(nal, end);
  }
  return false;
}

static bool has_sei_recovery_point(const uint8_t* p, const uint8_t* end)
{
  int pt(0), ps(0), offset(1);

  do
  {
    pt = 0;
    do
    {
      pt += p[offset];
    } while (p[offset++] == 0xFF);

    ps = 0;
    do
    {
      ps += p[offset];
    } while (p[offset++] == 0xFF);

    if (pt == SEI_RECOVERY_POINT)
    {
      nal_bitstream bs;
      nal_bs_init(&bs, p + offset, ps);
      return nal_bs_read_ue(&bs) >= 0;
    }
    offset += ps;
  } while (p + offset < end && p[offset] != 0x80);

  return false;
}

////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////
CBitstreamParser::CBitstreamParser() = default;

void CBitstreamParser::Close()
{
}

bool CBitstreamParser::CanStartDecode(const uint8_t* buf, int buf_size)
{
  if (!buf)
    return false;

  bool rtn = false;
  uint32_t state = -1;
  const uint8_t *buf_begin, *buf_end = buf + buf_size;

  for (; rtn == false;)
  {
    buf = find_start_code(buf, buf_end, &state);
    if (buf >= buf_end)
    {
      break;
    }

    switch (state & 0x1f)
    {
      case AVC_NAL_SLICE:
        break;
      case AVC_NAL_IDR_SLICE:
        rtn = true;
        break;
      case AVC_NAL_SEI:
        buf_begin = buf - 1;
        buf = find_start_code(buf, buf_end, &state) - 4;
        if (has_sei_recovery_point(buf_begin, buf))
          rtn = true;
        break;
      case AVC_NAL_SPS:
        rtn = true;
        break;
      case AVC_NAL_PPS:
        break;
      default:
        break;
    }
  }

  return rtn;
}

////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////
CBitstreamConverter::CBitstreamConverter()
{
  m_convert_bitstream = false;
  m_convertBuffer = NULL;
  m_convertSize = 0;
  m_inputBuffer = NULL;
  m_inputSize = 0;
  m_to_annexb = false;
  m_convert_3byteTo4byteNALSize = false;
  m_convert_bytestream = false;
  m_sps_pps_context.sps_pps_data = NULL;
  m_start_decode = true;
  m_convert_dovi = false;
  m_removeDovi = false;
  m_removeHdr10Plus = false;
  m_convert_Hdr10Plus = false;
  m_hdrStaticMetadataInfo = {};
  m_combine = false;
}

CBitstreamConverter::~CBitstreamConverter()
{
  Close();
}

bool CBitstreamConverter::Open(enum AVCodecID codec,
                               uint8_t* in_extradata,
                               int in_extrasize,
                               bool to_annexb)
{
  m_to_annexb = to_annexb;

  m_codec = codec;
  switch (m_codec)
  {
    case AV_CODEC_ID_H264:
      if (in_extrasize < 7 || in_extradata == NULL)
      {
        CLog::Log(LOGERROR, "CBitstreamConverter::Open avcC data too small or missing");
        return false;
      }
      // valid avcC data (bitstream) always starts with the value 1 (version)
      if (m_to_annexb)
      {
        if (in_extradata[0] == 1)
        {
          CLog::Log(LOGINFO, "CBitstreamConverter::Open bitstream to annexb init");
          m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
          m_convert_bitstream =
              BitstreamConvertInitAVC(m_extraData.GetData(), m_extraData.GetSize());
          return true;
        }
        else
          CLog::Log(LOGINFO, "CBitstreamConverter::Open Invalid avcC");
      }
      else
      {
        // valid avcC atom data always starts with the value 1 (version)
        if (in_extradata[0] != 1)
        {
          if ((in_extradata[0] == 0 && in_extradata[1] == 0 && in_extradata[2] == 0 &&
               in_extradata[3] == 1) ||
              (in_extradata[0] == 0 && in_extradata[1] == 0 && in_extradata[2] == 1))
          {
            CLog::Log(LOGINFO, "CBitstreamConverter::Open annexb to bitstream init");
            // video content is from x264 or from bytestream h264 (AnnexB format)
            // NAL reformatting to bitstream format needed
            AVIOContext* pb;
            if (avio_open_dyn_buf(&pb) < 0)
              return false;
            m_convert_bytestream = true;
            // create a valid avcC atom data from ffmpeg's extradata
            isom_write_avcc(pb, in_extradata, in_extrasize);
            // unhook from ffmpeg's extradata
            in_extradata = NULL;
            // extract the avcC atom data into extradata then write it into avcCData for VDADecoder
            in_extrasize = avio_close_dyn_buf(pb, &in_extradata);
            // make a copy of extradata contents
            m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
            // done with the converted extradata, we MUST free using av_free
            av_free(in_extradata);
            return true;
          }
          else
          {
            CLog::Log(LOGINFO, "CBitstreamConverter::Open invalid avcC atom data");
            return false;
          }
        }
        else
        {
          if (in_extradata[4] == 0xFE)
          {
            CLog::Log(LOGINFO,
                      "CBitstreamConverter::Open annexb to bitstream init 3 byte to 4 byte nal");
            // video content is from so silly encoder that think 3 byte NAL sizes
            // are valid, setup to convert 3 byte NAL sizes to 4 byte.
            in_extradata[4] = 0xFF;
            m_convert_3byteTo4byteNALSize = true;

            m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
            return true;
          }
        }
        // valid avcC atom
        m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
        return true;
      }
      return false;
      break;
    case AV_CODEC_ID_HEVC:
      if (in_extrasize < 23 || in_extradata == NULL)
      {
        CLog::Log(LOGERROR, "CBitstreamConverter::Open hvcC data too small or missing");
        return false;
      }
      // valid hvcC data (bitstream) always starts with the value 1 (version)
      if (m_to_annexb)
      {
        /** @todo from Amlogic
        * It seems the extradata is encoded as hvcC format.
        * Temporarily, we support configurationVersion==0 until 14496-15 3rd
        * is finalized. When finalized, configurationVersion will be 1 and we
        * can recognize hvcC by checking if extradata[0]==1 or not.
        */

        if (in_extradata[0] || in_extradata[1] || in_extradata[2] > 1)
        {
          CLog::Log(LOGINFO, "CBitstreamConverter::Open bitstream to annexb init");
          m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
          m_convert_bitstream =
              BitstreamConvertInitHEVC(m_extraData.GetData(), m_extraData.GetSize());
          return true;
        }
        else
          CLog::Log(LOGINFO, "CBitstreamConverter::Open Invalid hvcC");
      }
      else
      {
        // valid hvcC atom data always starts with the value 1 (version)
        if (in_extradata[0] != 1)
        {
          if ((in_extradata[0] == 0 && in_extradata[1] == 0 && in_extradata[2] == 0 &&
               in_extradata[3] == 1) ||
              (in_extradata[0] == 0 && in_extradata[1] == 0 && in_extradata[2] == 1))
          {
            CLog::Log(LOGINFO, "CBitstreamConverter::Open annexb to bitstream init");
            //! @todo convert annexb to bitstream format
            return false;
          }
          else
          {
            CLog::Log(LOGINFO, "CBitstreamConverter::Open invalid hvcC atom data");
            return false;
          }
        }
        else
        {
          if ((in_extradata[4] & 0x3) == 2)
          {
            CLog::Log(LOGINFO,
                      "CBitstreamConverter::Open annexb to bitstream init 3 byte to 4 byte nal");
            // video content is from so silly encoder that think 3 byte NAL sizes
            // are valid, setup to convert 3 byte NAL sizes to 4 byte.
            in_extradata[4] |= 0x03;
            m_convert_3byteTo4byteNALSize = true;
          }
        }
        // valid hvcC atom
        m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
        return true;
      }
      return false;
      break;
    case AV_CODEC_ID_VVC:
      if (in_extradata && in_extradata[0] == 0xff && (in_extradata[1] & 0xf0) == 0x0)
      {
        std::string extradatastr;
        CLog::Log(LOGINFO, "CBitstreamConverter::Open VVC, convert to annexb format");

        m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
        m_convert_bytestream =
            BitstreamConvertInitVVC(m_extraData.GetData(), m_extraData.GetSize());
      }
      else
      {
        CLog::Log(LOGINFO, "CBitstreamConverter::Open VVC, no extra data");
        m_convert_bytestream = true;
      }
      return true;
      break;
    default:
      return false;
      break;
  }
  return false;
}

void CBitstreamConverter::Close()
{
  if (m_sps_pps_context.sps_pps_data)
    av_free(m_sps_pps_context.sps_pps_data), m_sps_pps_context.sps_pps_data = NULL;

  if (m_convertBuffer)
    av_free(m_convertBuffer), m_convertBuffer = NULL;
  m_convertSize = 0;

  m_extraData = {};

  m_inputSize = 0;
  m_inputBuffer = NULL;

  m_convert_bitstream = false;
  m_convert_bytestream = false;
  m_convert_3byteTo4byteNALSize = false;
  m_combine = false;
}

bool CBitstreamConverter::Convert(uint8_t* pData, int iSize)
{
  // Single-layer conversion does not classify the access unit, so any previous
  // dual-layer verdict is stale from here on. Say "unknown" rather than let a
  // caller act on it: a DV stream whose core goes inactive mid-title falls to
  // this overload while GetDoviIsFEL() stays true.
  m_lastAuIrapKnown = false;

  if (m_convertBuffer)
  {
    av_free(m_convertBuffer);
    m_convertBuffer = NULL;
  }
  m_inputSize = 0;
  m_convertSize = 0;
  m_inputBuffer = NULL;

  if (pData)
  {
    if (m_codec == AV_CODEC_ID_H264 || m_codec == AV_CODEC_ID_HEVC)
    {
      if (m_to_annexb)
      {
        int demuxer_bytes = iSize;
        uint8_t* demuxer_content = pData;

        if (m_convert_bitstream)
        {
          // convert demuxer packet from bitstream to bytestream (AnnexB)
          int bytestream_size = 0;
          uint8_t* bytestream_buff = NULL;

          BitstreamConvert(demuxer_content, demuxer_bytes, &bytestream_buff, &bytestream_size);
          if (bytestream_buff && (bytestream_size > 0))
          {
            m_convertSize = bytestream_size;
            m_convertBuffer = bytestream_buff;
            return true;
          }
          else
          {
            m_convertSize = 0;
            m_convertBuffer = NULL;
            CLog::Log(LOGERROR, "CBitstreamConverter::Convert: error converting.");
            return false;
          }
        }
        else
        {
          if (!m_start_decode && m_codec == AV_CODEC_ID_HEVC)
            m_start_decode = hevc_has_parameter_set(pData, iSize, m_keepHevcLayers);

          if (m_convert_dovi || m_process_dovi_rpu)
          {
            uint32_t nal_buf_size = iSize;
            AVIOContext *pb;
            uint32_t offset = 0;
            uint8_t *buf=NULL, *end, *start;

            if (avio_open_dyn_buf(&pb) < 0)
              return false;

            nal_buf_size = avc_parse_nal_units(pb, pData, iSize);
            avio_close_dyn_buf(pb, &buf);

            // process frame data
            start = buf;
            end = buf + nal_buf_size;
            while (end - buf > 4)
            {
              uint32_t size;
              uint8_t  nal_type;
              size = std::min<uint32_t>(AV_RB32(buf), end - buf - 4);
              buf += 4;
              nal_type = (buf[0] >> 1) & 0x3f;

              if (nal_type == HEVC_NAL_EOS_NUT)
              {
                // HEVC's end of sequence (36). This path is HEVC only, and the AVC
                // constant (10) tested here never matched, so the EOS has always
                // gone out where the stream has it. That is where it belongs: an
                // IRAP after an EOS starts a new coded video sequence with
                // NoRaslOutputFlag set, so the RASL pictures of a CRA that opens a
                // seamless join are not decoded against the outgoing clip. Moving
                // it behind this unit (the AVC relocation that stood here) would
                // end the incoming sequence instead; dropping it would decode
                // those RASL pictures across the join.
                BitstreamAllocAndCopy(&m_convertBuffer, &offset, buf, size, nal_type);
              }
              else if (nal_type == HEVC_NAL_UNSPEC62)
              {
                const uint8_t *nalu_62_data = buf;
#ifdef HAVE_LIBDOVI
                const DoviData* rpu_data = processDoviRpu(buf, size);

                if (rpu_data)
                {
                  nalu_62_data = rpu_data->data;
                  size = rpu_data->len;
                }
#endif

                BitstreamAllocAndCopy(&m_convertBuffer, &offset, nalu_62_data, size, nal_type);

#ifdef HAVE_LIBDOVI
                if (rpu_data)
                  dovi_data_free(rpu_data);
#endif
              }
              else
              {
                // Drop the enhancement layer only for the profile-7 -> 8.1
                // conversion; in RPU-processing-only mode (L5/CMv4.0 on an
                // annex-b stream) the in-band EL must survive for FEL/MEL.
                if (nal_type == HEVC_NAL_UNSPEC63 && !m_convert_dovi)
                {
                  // an in-band EL unit already carries its own 7E 01 header; the copy writes
                  // that header itself (for the dual-PID EL, a bare NAL), so pass the payload
                  if (size > 2 && !HoldEnhancementLayer(buf + 2, size - 2))
                    BitstreamAllocAndCopy(&m_convertBuffer, &offset, buf + 2, size - 2, nal_type);
                }
                else if (nal_type != HEVC_NAL_UNSPEC63)
                  BitstreamAllocAndCopy(&m_convertBuffer, &offset, buf, size, nal_type);
              }

              if (nal_type != HEVC_NAL_UNSPEC63 || !m_convert_dovi)
                CLog::Log(LOGDEBUG, LOGVIDEO, "CBitstreamConverter::Convert: nal_type: {}, size: {}{}",
                  nal_type, size, nal_type == HEVC_NAL_EOS_NUT ? " (EOS kept in place)" : "");

              buf += size;
            }

            av_free(start);

            m_convertSize = offset;
            m_combine = true;
          }
          else
          {
            m_inputSize = iSize;
            m_inputBuffer = pData;
          }

          return true;
        }
      }
      else
      {
        m_inputSize = iSize;
        m_inputBuffer = pData;

        if (m_convert_bytestream)
        {
          if (m_convertBuffer)
          {
            av_free(m_convertBuffer);
            m_convertBuffer = NULL;
          }
          m_convertSize = 0;

          // convert demuxer packet from bytestream (AnnexB) to bitstream
          AVIOContext* pb;

          if (avio_open_dyn_buf(&pb) < 0)
          {
            return false;
          }
          m_convertSize = avc_parse_nal_units(pb, pData, iSize);
          m_convertSize = avio_close_dyn_buf(pb, &m_convertBuffer);
        }
        else if (m_convert_3byteTo4byteNALSize)
        {
          if (m_convertBuffer)
          {
            av_free(m_convertBuffer);
            m_convertBuffer = NULL;
          }
          m_convertSize = 0;

          // convert demuxer packet from 3 byte NAL sizes to 4 byte
          AVIOContext* pb;
          if (avio_open_dyn_buf(&pb) < 0)
            return false;

          uint32_t nal_size;
          uint8_t* end = pData + iSize;
          uint8_t* nal_start = pData;
          while (nal_start < end)
          {
            nal_size = AV_RB24(nal_start);
            avio_wb32(pb, nal_size);
            nal_start += 3;
            avio_write(pb, nal_start, nal_size);
            nal_start += nal_size;
          }

          m_convertSize = avio_close_dyn_buf(pb, &m_convertBuffer);
        }
        return true;
      }
    }
    else if (m_codec == AV_CODEC_ID_VVC)
    {
      if (m_to_annexb)
      {
        int nal_stream_pos = 0;

        m_inputSize = iSize;
        m_inputBuffer = pData;

        if (!m_start_decode)
        {
          uint32_t packet_format = AV_RB32(m_inputBuffer);
          m_convert_bytestream = packet_format != 0x1 && packet_format != 0x100;
        }

        while (nal_stream_pos < iSize)
        {
          if (m_convert_bytestream)
          {
            static const uint8_t nalu_header[4] = {0, 0, 0, 1};
            uint32_t unit_size = AV_RB32(m_inputBuffer + nal_stream_pos) + 4;
            uint16_t unit_type = (AV_RB16(m_inputBuffer + nal_stream_pos + 4) >> 3) & 0x1f;

            if (unit_type == VVC_SPS_NUT || IsIDR(unit_type))
              m_start_decode = true;

            memcpy(m_inputBuffer + nal_stream_pos, nalu_header, 4);
            nal_stream_pos += unit_size;
          }
          else if (!m_start_decode)
          {
            uint8_t* buf = m_inputBuffer + nal_stream_pos;

            if (buf[0] == 0x0 && buf[1] == 0x0 && buf[2] == 0x1)
            {
              uint16_t unit_type = (AV_RB16(m_inputBuffer + nal_stream_pos + 3) >> 3) & 0x1f;

              if (unit_type == VVC_SPS_NUT || IsIDR(unit_type))
                m_start_decode = true;

              nal_stream_pos += 5;
            }
            else
              nal_stream_pos++;
          }
          else
            break;
        }
      }
      return true;
    }
  }

  return false;
}

namespace
{
// hvcC/avcC length prefixes are lengthSizeMinusOne+1 bytes, not always 4.
uint32_t ReadNalLength(const uint8_t* buf, unsigned int lengthSize)
{
  uint32_t size = 0;
  for (unsigned int i = 0; i < lengthSize; i++)
    size = (size << 8) | buf[i];
  return size;
}
} // unnamed namespace

bool CBitstreamConverter::Convert(uint8_t *pData_bl, int iSize_bl, uint8_t *pData_el, int iSize_el)
{
  if (m_convertBuffer)
  {
    av_free(m_convertBuffer);
    m_convertBuffer = NULL;
  }
  m_inputSize = 0;
  m_convertSize = 0;
  m_inputBuffer = NULL;

  if (!m_start_decode && !m_convert_bitstream && m_codec == AV_CODEC_ID_HEVC && pData_bl)
    m_start_decode = hevc_has_parameter_set(pData_bl, iSize_bl);

  if (pData_bl && pData_el)
  {
    uint32_t offset = 0, size_eos;
    uint8_t *buf=NULL, *end, *start, *buf_eos=NULL;

    uint32_t bl_frame_nal_buf_size = iSize_bl;
    uint32_t el_frame_nal_buf_size = iSize_el;
    if (!m_convert_bitstream)
    {
      AVIOContext *pb;

      if (avio_open_dyn_buf(&pb) < 0)
        return false;

      bl_frame_nal_buf_size = avc_parse_nal_units(pb, pData_bl, iSize_bl);
      el_frame_nal_buf_size = avc_parse_nal_units(pb, pData_el, iSize_el);
      avio_close_dyn_buf(pb, &buf);
    }
    else
      buf = pData_bl;

    // avc_parse_nal_units() always emits a 4 byte big-endian length (avio_wb32), so
    // the 4 below is right for that path. The m_convert_bitstream path walks the
    // packet as it arrived, where the prefix is whatever hvcC/avcC declared and only
    // happens to be 4 bytes on nearly every real stream.
    const unsigned int nalLengthSize =
        m_convert_bitstream ? m_sps_pps_context.length_size : 4;

    // process bl frame data
    //
    // A profile-7 FEL menu still is a single tiny IDR, well under the kernel
    // parser's 16K fetch quantum, so the access unit never reaches the decoder
    // and playback parks (see the idle-input branch in CAMLCodec::GetPicture).
    // Record the requirement rather than padding inline: filler data belongs
    // with the trailing NAL units of an access unit, so it is emitted once,
    // after the last BL NAL and ahead of the RPU/EL run - never between two
    // slice segments of the same picture. One filler per AU, whatever the
    // slice count.
    //
    // The size test is on the WHOLE access unit, not on the IRAP NAL. Avatar:
    // Fire and Ash codes its pictures as eight slice segments, and the first
    // segment of a CRA picture is routinely 261 bytes while the picture as a
    // whole is ~110 KB. A per-NAL test fires on those - 268 times in a four
    // second window during ordinary playback - and pads access units that were
    // never short. What actually strands a unit is the total falling below one
    // parser fetch, so that is what is measured.
    //
    // m_doviIsFEL is only ever set for a profile 4/7 RPU carrying a FEL
    // enhancement layer, so it is the whole gate - no separate profile test.
    // It is re-tested on every RPU until it reads FEL and then latched (see
    // processDoviRpu), so it can switch on mid-title; access units before the
    // first FEL-reading RPU are never padded. Stills are mid-title.
    const bool felPadding = m_doviIsFEL;
    bool sawIrap = false;

    start = buf;
    end = buf + bl_frame_nal_buf_size;
    while (end - buf > static_cast<ptrdiff_t>(nalLengthSize))
    {
      uint32_t size;
      uint8_t  nal_type;
      size = std::min<uint32_t>(ReadNalLength(buf, nalLengthSize), end - buf - nalLengthSize);
      buf += nalLengthSize;
      nal_type = (buf[0] >> 1) & 0x3f;

      // End of sequence, per codec. AVC_NAL_END_SEQUENCE is 10; HEVC's is 36
      // (HEVC_NAL_EOS_NUT). This test compared an HEVC nal_type against the AVC
      // constant, so it has never once matched on this path and the relocation
      // below has never run for HEVC - the EOS was emitted inline, at the head
      // of the access unit, immediately before the incoming sequence's VPS/SPS/
      // PPS and IDR.
      //
      // That is the access unit a Blu-ray seamless playitem branch delivers, and
      // it is what the decoder chokes on. EOS is the ONLY property separating the
      // three access units that lose frames from the seven same-sized tiny IRAPs
      // in the same title that play clean: nal_type 36 appears at the three
      // branches and nowhere else in the feature, on both layers. The measured
      // cost is 883ms / 1166ms / 613ms of video per branch, which matches this
      // file's own note in AMLCodec.cpp (~2320) that the EOS closing every m2ts
      // segment costs "~1s of dropped frames per playitem boundary". That note
      // says the stream-based path "discards it and keeps decoding"; it does not,
      // because of the constant above.
      //
      // Drop it rather than relocate it. The relocation appends to the very end
      // of the merged unit, which on a dual-layer stream would place it AFTER the
      // RPU the Dolby Vision core keys on - an unknown we have no way to validate
      // from source. Dropping is safe on its own terms: the IDR_N_LP that follows
      // starts a new coded video sequence regardless, so nothing downstream needs
      // the EOS to know the sequence ended. AVC keeps its existing relocation.
      const bool isEndOfSequence = (m_codec == AV_CODEC_ID_HEVC)
                                       ? (nal_type == HEVC_NAL_EOS_NUT ||
                                          nal_type == HEVC_NAL_EOB_NUT)
                                       : (nal_type == AVC_NAL_END_SEQUENCE);
      if (!isEndOfSequence)
        BitstreamAllocAndCopy(&m_convertBuffer, &offset, buf, size, nal_type);
      else if (m_codec != AV_CODEC_ID_HEVC)
      {
        buf_eos = buf;
        size_eos = size;
      }
      CLog::Log(LOGDEBUG, LOGVIDEO, "CBitstreamConverter::Convert: BL nal_type: {}, size: {}{}",
        nal_type, size, isEndOfSequence && m_codec == AV_CODEC_ID_HEVC ? " (EOS dropped)" : "");

      if (size > 0 && IsIDR(nal_type))
        sawIrap = true;

      buf += size;
    }

    m_lastAuIsIrap = sawIrap;
    m_lastAuIrapKnown = true;

    if (felPadding && sawIrap && offset > 0 && offset < DV_FEL_TINY_AU_THRESHOLD)
    {
      CLog::Log(LOGDEBUG, LOGVIDEO,
                "CBitstreamConverter::Convert: tiny FEL IRAP access unit ({} bytes) - appending "
                "{} bytes of filler so it clears the parser fetch quantum",
                offset, DV_FEL_IDR_FILLER_PAYLOAD);
      AppendHEVCFillerNAL(&m_convertBuffer, &offset, DV_FEL_IDR_FILLER_PAYLOAD);
    }

    if (m_convert_bitstream)
      buf = pData_el;

    // process el frame data
    end = buf + el_frame_nal_buf_size;
    while (end - buf > static_cast<ptrdiff_t>(nalLengthSize))
    {
      uint32_t size;
      uint8_t  nal_type;
      size = std::min<uint32_t>(ReadNalLength(buf, nalLengthSize), end - buf - nalLengthSize);
      buf += nalLengthSize;
      nal_type = (buf[0] >> 1) & 0x3f;

      if (nal_type == HEVC_NAL_UNSPEC62)
      {
        const uint8_t *nalu_62_data = buf;
#ifdef HAVE_LIBDOVI
        const DoviData* rpu_data = processDoviRpu(buf, size);

        if (rpu_data)
        {
          nalu_62_data = rpu_data->data;
          size = rpu_data->len;
        }
#endif

        BitstreamAllocAndCopy(&m_convertBuffer, &offset, nalu_62_data, size, nal_type);

#ifdef HAVE_LIBDOVI
        if (rpu_data)
          dovi_data_free(rpu_data);
#endif
      }
      else if (nal_type == HEVC_NAL_EOS_NUT || nal_type == HEVC_NAL_EOB_NUT)
      {
        // Same end-of-sequence, on the enhancement layer. It arrives on both
        // layers at a branch and is re-wrapped as UNSPEC63 here, so it has to be
        // dropped on both or the merged unit still carries one.
        CLog::Log(LOGDEBUG, LOGVIDEO,
                  "CBitstreamConverter::Convert: EL nal_type: {}, size: {} (EOS dropped)",
                  nal_type, size);
      }
      else
      {
        if (!m_convert_dovi && !HoldEnhancementLayer(buf, size))
          BitstreamAllocAndCopy(&m_convertBuffer, &offset, buf, size, HEVC_NAL_UNSPEC63);
      }
      if (!m_convert_dovi || nal_type == HEVC_NAL_UNSPEC62)
        CLog::Log(LOGDEBUG, LOGVIDEO, "CBitstreamConverter::Convert: EL nal_type: {}, size: {}",
          nal_type, size);

      buf += size;
    }

    // append end of sequence if exist
    if (buf_eos)
      BitstreamAllocAndCopy(&m_convertBuffer, &offset, buf_eos, size_eos, AVC_NAL_END_SEQUENCE);

    if (!m_convert_bitstream)
      av_free(start);

    m_convertSize = offset;
    m_combine = true;
  }

  return true;
}

uint8_t* CBitstreamConverter::GetConvertBuffer() const
{
  if ((m_convert_bitstream || m_convert_bytestream || m_convert_3byteTo4byteNALSize || m_combine) &&
      m_convertBuffer != NULL)
    return m_convertBuffer;
  else
    return m_inputBuffer;
}

int CBitstreamConverter::GetConvertSize() const
{
  if ((m_convert_bitstream || m_convert_bytestream || m_convert_3byteTo4byteNALSize || m_combine) &&
      m_convertBuffer != NULL)
    return m_convertSize;
  else
    return m_inputSize;
}

uint8_t* CBitstreamConverter::GetExtraData()
{
  if (m_convert_bitstream)
    return m_sps_pps_context.sps_pps_data;
  else
    return m_extraData.GetData();
}
const uint8_t* CBitstreamConverter::GetExtraData() const
{
  if (m_convert_bitstream)
    return m_sps_pps_context.sps_pps_data;
  else
    return m_extraData.GetData();
}
int CBitstreamConverter::GetExtraSize() const
{
  if (m_convert_bitstream)
    return m_sps_pps_context.size;
  else
    return m_extraData.GetSize();
}

void CBitstreamConverter::ResetStartDecode()
{
  m_start_decode = false;
  m_sps_pps_context.first_idr = 1;
  m_sps_pps_context.idr_sps_pps_seen = 0;
}

// The layers of a dual-layer stream need not have their keyframes together. The EL
// decoder reads the shared stream on to its first parameter sets, past every base layer
// picture before them, and those are lost: feed it nothing until they come. Those ahead
// of the base layer's start do not count, the decoder never gets them.
bool CBitstreamConverter::HoldEnhancementLayer(const uint8_t* nal, uint32_t size)
{
  if (!m_elStarted && m_start_decode && size > 0 && ((nal[0] >> 1) & 0x3f) == HEVC_NAL_VPS)
    m_elStarted = true;
  return !m_elStarted;
}

bool CBitstreamConverter::CanStartDecode() const
{
  return m_start_decode;
}

bool CBitstreamConverter::BitstreamConvertInitAVC(void* in_extradata, int in_extrasize)
{
  // based on h264_mp4toannexb_bsf.c (ffmpeg)
  // which is Copyright (c) 2007 Benoit Fouet <benoit.fouet@free.fr>
  // and Licensed GPL 2.1 or greater

  m_sps_pps_size = 0;
  m_sps_pps_context.sps_pps_data = NULL;

  // nothing to filter
  if (!in_extradata || in_extrasize < 6)
    return false;

  uint16_t unit_size;
  uint32_t total_size = 0;
  uint8_t *out = NULL, unit_nb, sps_done = 0, sps_seen = 0, pps_seen = 0;
  uint8_t mvc_done = 0;
  const uint8_t* extradata = (uint8_t*)in_extradata + 4;
  static const uint8_t nalu_header[4] = {0, 0, 0, 1};

  // retrieve length coded size
  m_sps_pps_context.length_size = (*extradata++ & 0x3) + 1;

  // retrieve sps and pps unit(s)
  unit_nb = *extradata++ & 0x1f; // number of sps unit(s)
  if (!unit_nb)
  {
    goto pps;
  }
  else
  {
    sps_seen = 1;
  }

  while (unit_nb--)
  {
    void* tmp;

    unit_size = extradata[0] << 8 | extradata[1];
    total_size += unit_size + 4;

    if (total_size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
        (extradata + 2 + unit_size) > ((uint8_t*)in_extradata + in_extrasize))
    {
      av_free(out);
      return false;
    }
    tmp = av_realloc(out, total_size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!tmp)
    {
      av_free(out);
      return false;
    }
    out = (uint8_t*)tmp;
    memcpy(out + total_size - unit_size - 4, nalu_header, 4);
    memcpy(out + total_size - unit_size, extradata + 2, unit_size);
    extradata += 2 + unit_size;

  pps:
    if (!unit_nb && !sps_done++)
    {
      unit_nb = *extradata++; // number of pps unit(s)
      if (unit_nb)
        pps_seen = 1;
    }

    if (!unit_nb && !mvc_done++)
    {
      if (in_extrasize - total_size > 14 && memcmp(extradata + 8, "mvcC", 4) == 0)
      {
        // start over; take SPS and PPS from the mvcC atom
        extradata += 12 + 5; // skip over mvcC atom header
        unit_nb = *extradata++ & 0x1f;  // number of sps unit(s)
        sps_done = 0;
        pps_seen = 0;
      }
    }
  }

  if (out)
    memset(out + total_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

  if (!sps_seen)
    CLog::Log(LOGDEBUG, "SPS NALU missing or invalid. The resulting stream may not play");
  if (!pps_seen)
    CLog::Log(LOGDEBUG, "PPS NALU missing or invalid. The resulting stream may not play");

  m_sps_pps_context.sps_pps_data = out;
  m_sps_pps_context.size = total_size;
  m_sps_pps_context.first_idr = 1;
  m_sps_pps_context.idr_sps_pps_seen = 0;

  return true;
}

bool CBitstreamConverter::BitstreamConvertInitHEVC(void* in_extradata, int in_extrasize)
{
  m_sps_pps_size = 0;
  m_sps_pps_context.sps_pps_data = NULL;

  // nothing to filter
  if (!in_extradata || in_extrasize < 23)
    return false;

  uint16_t unit_nb, unit_size;
  uint32_t total_size = 0;
  uint8_t *out = NULL, array_nb, nal_type, sps_seen = 0, pps_seen = 0;
  const uint8_t* extradata = (uint8_t*)in_extradata + 21;
  static const uint8_t nalu_header[4] = {0, 0, 0, 1};

  // retrieve length coded size
  m_sps_pps_context.length_size = (*extradata++ & 0x3) + 1;

  array_nb = *extradata++;
  while (array_nb--)
  {
    nal_type = *extradata++ & 0x3f;
    unit_nb = extradata[0] << 8 | extradata[1];
    extradata += 2;

    if (nal_type == HEVC_NAL_SPS && unit_nb)
    {
      sps_seen = 1;
    }
    else if (nal_type == HEVC_NAL_PPS && unit_nb)
    {
      pps_seen = 1;
    }
    while (unit_nb--)
    {
      void* tmp;

      unit_size = extradata[0] << 8 | extradata[1];
      extradata += 2;
      if ((nal_type != HEVC_NAL_SPS && nal_type != HEVC_NAL_PPS && nal_type != HEVC_NAL_VPS) ||
          (!m_keepHevcLayers && unit_size >= 2 && hevc_layer_id(extradata) > 0))
      {
        extradata += unit_size;
        continue;
      }
      total_size += unit_size + 4;

      if (total_size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
          (extradata + unit_size) > ((uint8_t*)in_extradata + in_extrasize))
      {
        av_free(out);
        return false;
      }
      tmp = av_realloc(out, total_size + AV_INPUT_BUFFER_PADDING_SIZE);
      if (!tmp)
      {
        av_free(out);
        return false;
      }
      out = (uint8_t*)tmp;
      memcpy(out + total_size - unit_size - 4, nalu_header, 4);
      memcpy(out + total_size - unit_size, extradata, unit_size);
      extradata += unit_size;
    }
  }

  if (out)
    memset(out + total_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

  if (!sps_seen)
    CLog::Log(LOGDEBUG, "SPS NALU missing or invalid. The resulting stream may not play");
  if (!pps_seen)
    CLog::Log(LOGDEBUG, "PPS NALU missing or invalid. The resulting stream may not play");

  m_sps_pps_context.sps_pps_data = out;
  m_sps_pps_context.size = total_size;
  m_sps_pps_context.first_idr = 1;
  m_sps_pps_context.idr_sps_pps_seen = 0;

  return true;
}

bool CBitstreamConverter::BitstreamConvertInitVVC(void* in_extradata, int in_extrasize)
{
  m_sps_pps_size = 0;
  m_sps_pps_context.sps_pps_data = NULL;

  // nothing to filter
  if (!in_extradata)
    return false;

  uint16_t unit_size;
  uint32_t total_size = 0;
  uint8_t *out = NULL, array_nb, nal_type, sps_seen = 0, pps_seen = 0;
  uint8_t num_sublayers, num_bytes_constraint_info, ptl_sublayer_level_present_flags;
  const uint8_t* extradata = (uint8_t*)in_extradata;
  static const uint8_t nalu_header[4] = {0, 0, 0, 1};

  // length coded size
  m_sps_pps_context.length_size = sizeof(nalu_header);

  // skip several fields of VVCDecoderConfigurationRecord
  // extradata point to 00 after FF, 8b
  extradata++;
  // ols_idx, num_sublayers , constant_frame_rate, chroma_format_idc, 16b
  num_sublayers = ((extradata[0] << 8 | extradata[1]) >> 4) & 0x7;
  extradata += 2;
  // bit_depth_minus8, 8b
  extradata++;
  // num_bytes_constraint_info, 8b
  num_bytes_constraint_info = extradata[0] & 0x3f;
  extradata++;
  // general_profile_idc, general_tier_flag, 8b
  // general_level_idc, 8b
  extradata += 2;
  // constraint_info, 8b * num_bytes_constraint_info
  extradata += num_bytes_constraint_info;
  // ptl_sublayer_level_present_flag, 8b
  ptl_sublayer_level_present_flags = *extradata++ & 0x3f;
  for (int i = num_sublayers - 2; i >= 0; i--)
    if ((ptl_sublayer_level_present_flags >> i) & 0x1)
      extradata++;
  // ptl_num_sub_profiles, 8b
  extradata++;
  // max_picture_width, 16b
  extradata += 2;
  // max_picture_height, 16b
  extradata += 2;
  // avg_frame_rate, 16b
  extradata += 2;
  // num_of_arrays, 8b
  array_nb = *extradata++;

  while (array_nb--)
  {
    void* tmp;

    extradata++; // array_completeness, 8b
    if (extradata[0] == 0x0 && extradata[1] == 0x01)
    {
      extradata += 2; // nal header, 16b
      unit_size = extradata[0] << 8 | extradata[1];
      extradata += 2; // nal unit size, 16b
      nal_type = (extradata[1] >> 3) & 0x1f;

      if (nal_type == VVC_SPS_NUT)
      {
        sps_seen = 1;
        m_start_decode = true;
      }
      else if (nal_type == VVC_PPS_NUT)
      {
        pps_seen = 1;
      }
      else
      {
        extradata += unit_size;
        continue;
      }
      total_size += unit_size + 4;

      if (total_size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
          (extradata + unit_size) > ((uint8_t*)in_extradata + in_extrasize))
      {
        av_free(out);
        return false;
      }
      tmp = av_realloc(out, total_size + AV_INPUT_BUFFER_PADDING_SIZE);
      if (!tmp)
      {
        av_free(out);
        return false;
      }
      out = (uint8_t*)tmp;
      memcpy(out + total_size - unit_size - 4, nalu_header, 4);
      memcpy(out + total_size - unit_size, extradata, unit_size);
      extradata += unit_size;
    }
    else
      return false;
  }

  if (out)
    memset(out + total_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

  if (!sps_seen)
    CLog::Log(LOGDEBUG, "SPS NALU missing or invalid. The resulting stream may not play");
  if (!pps_seen)
    CLog::Log(LOGDEBUG, "PPS NALU missing or invalid. The resulting stream may not play");

  m_sps_pps_context.sps_pps_data = out;
  m_sps_pps_context.size = total_size;
  m_sps_pps_context.first_idr = 1;
  m_sps_pps_context.idr_sps_pps_seen = 0;

  return true;
}

bool CBitstreamConverter::IsIDR(uint8_t unit_type)
{
  switch (m_codec)
  {
    case AV_CODEC_ID_H264:
      return unit_type == AVC_NAL_IDR_SLICE;
    case AV_CODEC_ID_HEVC:
      return unit_type == HEVC_NAL_IDR_W_RADL || unit_type == HEVC_NAL_IDR_N_LP ||
             unit_type == HEVC_NAL_CRA_NUT;
    case AV_CODEC_ID_VVC:
      return unit_type == VVC_IDR_W_RADL || unit_type == VVC_IDR_N_LP ||
             unit_type == VVC_CRA_NUT;
    default:
      return false;
  }
}

bool CBitstreamConverter::IsSlice(uint8_t unit_type)
{
  switch (m_codec)
  {
    case AV_CODEC_ID_H264:
      return unit_type == AVC_NAL_SLICE;
    case AV_CODEC_ID_HEVC:
      return unit_type == HEVC_NAL_TRAIL_R || unit_type == HEVC_NAL_TRAIL_N ||
             unit_type == HEVC_NAL_TSA_N || unit_type == HEVC_NAL_TSA_R ||
             unit_type == HEVC_NAL_STSA_N || unit_type == HEVC_NAL_STSA_R ||
             unit_type == HEVC_NAL_BLA_W_LP || unit_type == HEVC_NAL_BLA_W_RADL ||
             unit_type == HEVC_NAL_BLA_N_LP || unit_type == HEVC_NAL_CRA_NUT ||
             unit_type == HEVC_NAL_RADL_N || unit_type == HEVC_NAL_RADL_R ||
             unit_type == HEVC_NAL_RASL_N || unit_type == HEVC_NAL_RASL_R;
    default:
      return false;
  }
}

void CBitstreamConverter::ApplyMasteringDisplayColourVolume(const MasteringDisplayColourVolume& metadata)
{
  if (!m_hdrStaticMetadataInfo.has_mdcv_metadata ||
      m_hdrStaticMetadataInfo.max_lum != metadata.maxLuminance ||
      m_hdrStaticMetadataInfo.min_lum != metadata.minLuminance)
  {
    m_hdrStaticMetadataInfo.has_mdcv_metadata = true;
    m_hdrStaticMetadataInfo.max_lum = metadata.maxLuminance;
    m_hdrStaticMetadataInfo.min_lum = metadata.minLuminance;
    CLog::Log(LOGINFO, "CBitstreamConverter::ApplyMasteringDisplayColourVolume max [{}] min [{}]",
              m_hdrStaticMetadataInfo.max_lum, m_hdrStaticMetadataInfo.min_lum);
  }
}

void CBitstreamConverter::ApplyContentLightLevel(const ContentLightLevel& metadata)
{
  if (!m_hdrStaticMetadataInfo.has_cll_metadata ||
      m_hdrStaticMetadataInfo.max_cll != metadata.maxContentLightLevel ||
      m_hdrStaticMetadataInfo.max_fall != metadata.maxFrameAverageLightLevel)
  {
    m_hdrStaticMetadataInfo.has_cll_metadata = true;
    m_hdrStaticMetadataInfo.max_cll = metadata.maxContentLightLevel;
    m_hdrStaticMetadataInfo.max_fall = metadata.maxFrameAverageLightLevel;
  }
}

bool CBitstreamConverter::BitstreamConvert(uint8_t* pData,
                                           int iSize,
                                           uint8_t** poutbuf,
                                           int* poutbuf_size)
{
  // based on h264_mp4toannexb_bsf.c (ffmpeg)
  // which is Copyright (c) 2007 Benoit Fouet <benoit.fouet@free.fr>
  // and Licensed GPL 2.1 or greater

  int i;
  uint8_t* buf = pData;
  uint32_t buf_size = iSize;
  uint8_t unit_type, nal_sps, nal_pps, nal_sei;
  uint32_t nal_size;
  uint32_t cumul_size = 0;
  const uint8_t* buf_end = buf + buf_size;

#ifdef HAVE_LIBDOVI
  const DoviData* rpu_data = NULL;
#endif

  std::vector<uint8_t> finalPrefixSeiNalu;

  // HDR10+ -> Dolby Vision profile 8.1: dynamic metadata captured from this
  // access unit's SEI, converted into a synthesized DV RPU emitted after the loop.
  Hdr10PlusMetadata hdr10plus_meta = {};
  bool have_hdr10plus_meta = false;
  bool au_has_rpu = false;

  switch (m_codec)
  {
    case AV_CODEC_ID_H264:
      nal_sps = AVC_NAL_SPS;
      nal_pps = AVC_NAL_PPS;
      nal_sei = AVC_NAL_SEI;
      break;
    case AV_CODEC_ID_HEVC:
      nal_sps = HEVC_NAL_SPS;
      nal_pps = HEVC_NAL_PPS;
      nal_sei = HEVC_NAL_SEI_PREFIX;
      break;
    default:
      return false;
  }

  do
  {
    if (buf_end - buf < m_sps_pps_context.length_size)
      goto fail;

    for (nal_size = 0, i = 0; i < m_sps_pps_context.length_size; i++)
      nal_size = (nal_size << 8) | buf[i];

    buf += m_sps_pps_context.length_size;

    // Validate before reading the NAL header or forming a pointer to its end.
    if (nal_size == 0 || nal_size > static_cast<uint32_t>(buf_end - buf))
      goto fail;

    if (m_codec == AV_CODEC_ID_H264)
    {
      unit_type = *buf & 0x1f;
    }
    else
    {
      unit_type = (*buf >> 1) & 0x3f;
    }

    // some hw hevc decoders do not ignore units of non-base layers
    if (m_codec == AV_CODEC_ID_HEVC && !m_keepHevcLayers && nal_size >= 2 && hevc_layer_id(buf) > 0)
    {
      buf += nal_size;
      cumul_size += nal_size + m_sps_pps_context.length_size;
      continue;
    }

    // Don't add sps/pps if the unit already contain them
    if (m_sps_pps_context.first_idr && (unit_type == nal_sps || unit_type == nal_pps))
      m_sps_pps_context.idr_sps_pps_seen = 1;

    if (!m_start_decode && (unit_type == nal_sps || IsIDR(unit_type) ||
                            (unit_type == nal_sei && has_sei_recovery_point(buf, buf + nal_size))))
      m_start_decode = true;

    // prepend only to the first access unit of an IDR picture, if no sps/pps already present
    if (m_sps_pps_context.first_idr && IsIDR(unit_type) && !m_sps_pps_context.idr_sps_pps_seen)
    {
      BitstreamAllocAndCopy(poutbuf, poutbuf_size, m_sps_pps_context.sps_pps_data,
                            m_sps_pps_context.size, buf, nal_size, unit_type);
      m_sps_pps_context.first_idr = 0;
    }
    else
    {
      bool write_buf = true;
      const uint8_t* buf_to_write = buf;
      int32_t final_nal_size = nal_size;

      if (!m_sps_pps_context.first_idr && IsSlice(unit_type))
      {
        m_sps_pps_context.first_idr = 1;
        m_sps_pps_context.idr_sps_pps_seen = 0;
      }

      if (m_removeDovi && (unit_type == HEVC_NAL_UNSPEC62 || unit_type == HEVC_NAL_UNSPEC63))
        write_buf = false;

      // Try removing HDR10+ only if the NAL is big enough, optimization
      if (unit_type == HEVC_NAL_SEI_PREFIX && nal_size >= 7)
      {
        if (!m_Hdr10PlusTested && !m_removeHdr10Plus && !m_IsHdr10Plus)
          m_IsHdr10Plus = CHevcSei::ContainsHdr10Plus(buf, nal_size);

        if (m_convert_Hdr10Plus && !m_removeHdr10Plus)
        {
          // HDR10+ -> DV 8.1: accumulate the source's static HDR metadata
          // (mastering-display + content-light-level) that feeds the RPU, and
          // capture the HDR10+ dynamic metadata. Strip the HDR10+ SEI so it can't
          // coexist with the synthesized DV RPU emitted after the loop.
          std::vector<uint8_t> clearBuf;
          auto messages = CHevcSei::ParseSeiRbspUnclearedEmulation(buf, nal_size, clearBuf);

          if (auto mdcv = CHevcSei::ExtractMasteringDisplayColourVolume(messages, clearBuf))
            ApplyMasteringDisplayColourVolume(mdcv.value());
          if (auto cll = CHevcSei::ExtractContentLightLevel(messages, clearBuf))
            ApplyContentLightLevel(cll.value());

          if (auto hdr10plus = CHevcSei::ExtractHdr10Plus(messages, clearBuf))
          {
            hdr10plus_meta = hdr10plus.value();
            have_hdr10plus_meta = true;
            m_IsHdr10Plus = true;

            finalPrefixSeiNalu = CHevcSei::RemoveHdr10PlusFromSeiNalu(buf, nal_size).second;
            if (!finalPrefixSeiNalu.empty())
            {
              buf_to_write = finalPrefixSeiNalu.data();
              final_nal_size = finalPrefixSeiNalu.size();
            }
            else
            {
              write_buf = false;
            }
          }
        }
        else if (m_removeHdr10Plus)
        {
          auto [containsHdr10Plus, nalu] = CHevcSei::RemoveHdr10PlusFromSeiNalu(buf, nal_size);

          if (containsHdr10Plus)
          {
            finalPrefixSeiNalu = std::move(nalu);
            if (!finalPrefixSeiNalu.empty())
            {
              buf_to_write = finalPrefixSeiNalu.data();
              final_nal_size = finalPrefixSeiNalu.size();
            }
            else
            {
              write_buf = false;
            }
          }
        }
      }

      if (write_buf)
      {
        if (unit_type == HEVC_NAL_UNSPEC62)
        {
          au_has_rpu = true;
#ifdef HAVE_LIBDOVI
          // Convert the RPU itself
          rpu_data = processDoviRpu(buf, nal_size);
          if (rpu_data)
          {
            buf_to_write = rpu_data->data;
            final_nal_size = rpu_data->len;
          }
#endif
        }
        else if (unit_type == HEVC_NAL_UNSPEC63 &&
                 (m_convert_dovi || nal_size <= 2 || HoldEnhancementLayer(buf + 2, nal_size - 2)))
        {
          // the enhancement layer is converted away, or cannot start yet
          write_buf = false;
        }
      }

      if (write_buf)
        BitstreamAllocAndCopy(poutbuf, poutbuf_size, NULL, 0, buf_to_write, final_nal_size,
                              unit_type);

#ifdef HAVE_LIBDOVI
      if (rpu_data)
      {
        dovi_data_free(rpu_data);
        rpu_data = NULL;
      }
#endif

      if (m_IsHdr10Plus && !finalPrefixSeiNalu.empty())
        finalPrefixSeiNalu.clear();
    }

    buf += nal_size;
    cumul_size += nal_size + m_sps_pps_context.length_size;
  } while (cumul_size < buf_size);

  // HDR10+ -> Dolby Vision profile 8.1: once this access unit's SEI has been
  // scanned and the HDR10+ SEI stripped above, emit the synthesized DV RPU NALU
  // built from the captured HDR10+ dynamic metadata + accumulated static HDR
  // metadata. The RPU is appended last so it trails the slice data in the AU.
  if (m_convert_Hdr10Plus && have_hdr10plus_meta)
  {
    auto rpu = create_rpu_nalu_for_hdr10plus(m_hdr10PlusRpuCache, hdr10plus_meta,
                                             m_convert_Hdr10Plus_peak_brightness_source,
                                             m_hdrStaticMetadataInfo, CapHdr10PlusPeakAtSource());
    if (!rpu.empty())
    {
      BitstreamAllocAndCopy(poutbuf, poutbuf_size, NULL, 0, rpu.data(), rpu.size(),
                            HEVC_NAL_UNSPEC62);
      m_lastHdr10PlusMeta = hdr10plus_meta;
      m_lastHdr10PlusMetaValid = true;
    }
  }
  // HDR10+ SEIs can stop mid-stream (AMZN encodes drop them for end credits)
  // while the stream is already flagged DV: TV-led DV needs an RPU on every
  // frame or the TV drops out of DV, so hold the last converted metadata.
  else if (m_convert_Hdr10Plus && m_lastHdr10PlusMetaValid && !au_has_rpu)
  {
    auto rpu = create_rpu_nalu_for_hdr10plus(m_hdr10PlusRpuCache, m_lastHdr10PlusMeta,
                                             m_convert_Hdr10Plus_peak_brightness_source,
                                             m_hdrStaticMetadataInfo, CapHdr10PlusPeakAtSource());
    if (!rpu.empty())
      BitstreamAllocAndCopy(poutbuf, poutbuf_size, NULL, 0, rpu.data(), rpu.size(),
                            HEVC_NAL_UNSPEC62);
  }

  m_Hdr10PlusTested = true;

  return true;

fail:
  av_free(*poutbuf), *poutbuf = NULL;
  *poutbuf_size = 0;
  return false;
}

void CBitstreamConverter::BitstreamAllocAndCopy(uint8_t** poutbuf,
                                                int* poutbuf_size,
                                                const uint8_t* sps_pps,
                                                uint32_t sps_pps_size,
                                                const uint8_t* in,
                                                uint32_t in_size,
                                                uint8_t nal_type)
{
  // based on h264_mp4toannexb_bsf.c (ffmpeg)
  // which is Copyright (c) 2007 Benoit Fouet <benoit.fouet@free.fr>
  // and Licensed GPL 2.1 or greater

  uint32_t offset = *poutbuf_size;
  uint8_t nal_header_size = offset ? 3 : 4;
  void* tmp;

  // According to x265, this type is always encoded with four-sized header
  // https://bitbucket.org/multicoreware/x265_git/src/4bf31dc15fb6d1f93d12ecf21fad5e695f0db5c0/source/encoder/nal.cpp#lines-100
  if (nal_type == HEVC_NAL_UNSPEC62)
    nal_header_size = 4;

  *poutbuf_size += sps_pps_size + in_size + nal_header_size;
  tmp = av_realloc(*poutbuf, *poutbuf_size);
  if (!tmp)
    return;
  *poutbuf = (uint8_t*)tmp;
  if (sps_pps)
    memcpy(*poutbuf + offset, sps_pps, sps_pps_size);

  memcpy(*poutbuf + sps_pps_size + nal_header_size + offset, in, in_size);
  if (!offset)
  {
    AV_WB32(*poutbuf + sps_pps_size, 1);
  }
  else if (nal_header_size == 4)
  {
    (*poutbuf + offset + sps_pps_size)[0] = 0;
    (*poutbuf + offset + sps_pps_size)[1] = 0;
    (*poutbuf + offset + sps_pps_size)[2] = 0;
    (*poutbuf + offset + sps_pps_size)[3] = 1;
  }
  else
  {
    (*poutbuf + offset + sps_pps_size)[0] = 0;
    (*poutbuf + offset + sps_pps_size)[1] = 0;
    (*poutbuf + offset + sps_pps_size)[2] = 1;
  }
}

void CBitstreamConverter::BitstreamAllocAndCopy(uint8_t** poutbuf,
                                                uint32_t* poutbuf_size,
                                                const uint8_t* in,
                                                uint32_t in_size,
                                                uint8_t nal_type)
{
  uint32_t offset = *poutbuf_size;
  uint8_t nal_header_size = offset ? 3 : 4;
  void *tmp;

  if (nal_type == HEVC_NAL_UNSPEC62)
    nal_header_size = 4;
  else if (nal_type == HEVC_NAL_UNSPEC63)
    nal_header_size = 5;

  *poutbuf_size += in_size + nal_header_size;
  tmp = av_realloc(*poutbuf, *poutbuf_size);
  if (!tmp)
    return;
  *poutbuf = (uint8_t*)tmp;

  memcpy(*poutbuf + nal_header_size + offset, in, in_size);

  if (nal_header_size == 5)
  {
    (*poutbuf + offset)[0] = 0;
    (*poutbuf + offset)[1] = 0;
    (*poutbuf + offset)[2] = 1;
    (*poutbuf + offset)[3] = HEVC_NAL_UNSPEC63 << 1;
    (*poutbuf + offset)[4] = 1;
  }
  else if (nal_header_size == 4)
  {
    (*poutbuf + offset)[0] = 0;
    (*poutbuf + offset)[1] = 0;
    (*poutbuf + offset)[2] = 0;
    (*poutbuf + offset)[3] = 1;
  }
  else
  {
    (*poutbuf + offset)[0] = 0;
    (*poutbuf + offset)[1] = 0;
    (*poutbuf + offset)[2] = 1;
  }
}

// Append an HEVC filler-data NAL (FD_NUT, type 38) carrying payload_size bytes.
//
// Why: the kernel vh265 parser only fetches once it holds a whole quantum (16K),
// so an access unit smaller than that is never handed to the decoder at all. A
// profile-7 FEL menu still is one tiny IDR - measured at ~585 bytes on Halo S2D1
// - and simply parks forever. Filler data is the standard way to bulk an AU out:
// it is a legal HEVC NAL that every conformant decoder discards.
//
// filler_data_rbsp() is ff_byte (0xFF) repeated, then rbsp_trailing_bits() = a
// stop bit plus zero padding to a byte boundary = 0x80. The payload contains no
// zero bytes, so no start-code emulation is possible and no emulation-prevention
// bytes are needed.
//
// Unlike the donor this increments *poutbuf_size only after the realloc has
// succeeded; growing the size past the real allocation on failure would leave
// the caller writing into a buffer that never grew.
void CBitstreamConverter::AppendHEVCFillerNAL(uint8_t** poutbuf,
                                              uint32_t* poutbuf_size,
                                              uint32_t payload_size)
{
  if (payload_size == 0)
    return;

  const uint32_t offset = *poutbuf_size;
  const uint8_t nal_header_size = offset ? 3 : 4;

  void* tmp = av_realloc(*poutbuf, offset + nal_header_size + 2 + payload_size);
  if (!tmp)
    return;
  *poutbuf = static_cast<uint8_t*>(tmp);
  *poutbuf_size = offset + nal_header_size + 2 + payload_size;

  uint8_t* p = *poutbuf + offset;
  if (nal_header_size == 4)
  {
    p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 1;
  }
  else
  {
    p[0] = 0; p[1] = 0; p[2] = 1;
  }

  // nal_unit_header: forbidden_zero=0, type=FD_NUT, layer_id=0, tid_plus1=1
  p[nal_header_size] = static_cast<uint8_t>(HEVC_NAL_FD_NUT << 1);
  p[nal_header_size + 1] = 0x01;

  uint8_t* payload = p + nal_header_size + 2;
  if (payload_size > 1)
    memset(payload, 0xFF, payload_size - 1);
  payload[payload_size - 1] = 0x80;
}

int CBitstreamConverter::avc_parse_nal_units(AVIOContext* pb, const uint8_t* buf_in, int size)
{
  const uint8_t* p = buf_in;
  const uint8_t* end = p + size;
  const uint8_t *nal_start, *nal_end;

  size = 0;
  nal_start = avc_find_startcode(p, end);

  for (;;)
  {
    while (nal_start < end && !*(nal_start++))
      ;
    if (nal_start == end)
      break;

    nal_end = avc_find_startcode(nal_start, end);
    avio_wb32(pb, nal_end - nal_start);
    avio_write(pb, nal_start, nal_end - nal_start);
    size += 4 + nal_end - nal_start;
    nal_start = nal_end;
  }
  return size;
}

int CBitstreamConverter::avc_parse_nal_units_buf(const uint8_t* buf_in, uint8_t** buf, int* size)
{
  AVIOContext* pb;
  int ret = avio_open_dyn_buf(&pb);
  if (ret < 0)
    return ret;

  avc_parse_nal_units(pb, buf_in, *size);

  av_freep(buf);
  *size = avio_close_dyn_buf(pb, buf);
  return 0;
}

int CBitstreamConverter::isom_write_avcc(AVIOContext* pb, const uint8_t* data, int len)
{
  // extradata from bytestream h264, convert to avcC atom data for bitstream
  if (len > 6)
  {
    /* check for h264 start code */
    if (AV_RB32(data) == 0x00000001 || AV_RB24(data) == 0x000001)
    {
      uint8_t *buf = NULL, *end, *start;
      uint32_t sps_size = 0, pps_size = 0;
      uint8_t *sps = 0, *pps = 0;

      int ret = avc_parse_nal_units_buf(data, &buf, &len);
      if (ret < 0)
        return ret;
      start = buf;
      end = buf + len;

      /* look for sps and pps */
      while (end - buf > 4)
      {
        uint32_t size;
        uint8_t nal_type;
        size = std::min<uint32_t>(AV_RB32(buf), end - buf - 4);
        buf += 4;
        nal_type = buf[0] & 0x1f;
        if (nal_type == 7) /* SPS */
        {
          sps = buf;
          sps_size = size;
        }
        else if (nal_type == 8) /* PPS */
        {
          pps = buf;
          pps_size = size;
        }
        buf += size;
      }
      if (!sps || !pps || sps_size < 4 || sps_size > UINT16_MAX || pps_size > UINT16_MAX)
        assert(0);

      avio_w8(pb, 1); /* version */
      avio_w8(pb, sps[1]); /* profile */
      avio_w8(pb, sps[2]); /* profile compat */
      avio_w8(pb, sps[3]); /* level */
      avio_w8(pb, 0xff); /* 6 bits reserved (111111) + 2 bits nal size length - 1 (11) */
      avio_w8(pb, 0xe1); /* 3 bits reserved (111) + 5 bits number of sps (00001) */

      avio_wb16(pb, sps_size);
      avio_write(pb, sps, sps_size);
      if (pps)
      {
        avio_w8(pb, 1); /* number of pps */
        avio_wb16(pb, pps_size);
        avio_write(pb, pps, pps_size);
      }
      av_free(start);
    }
    else
    {
      avio_write(pb, data, len);
    }
  }
  return 0;
}

////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////
bool CBitstreamConverter::mpeg2_sequence_header(const uint8_t* data,
                                                const uint32_t size,
                                                mpeg2_sequence* sequence)
{
  // parse nal's until a sequence_header_code is found
  // and return the width, height, aspect ratio and frame rate if changed.
  bool changed = false;

  if (!data)
    return changed;

  const uint8_t* p = data;
  const uint8_t* end = p + size;
  const uint8_t *nal_start, *nal_end;

  nal_start = avc_find_startcode(p, end);
  while (nal_start < end)
  {
    while (!*(nal_start++))
      ;
    nal_end = avc_find_startcode(nal_start, end);
    if (*nal_start == 0xB3)
    {
      nal_bitstream bs;
      nal_bs_init(&bs, nal_start, end - nal_start);

      // sequence_header_code
      nal_bs_read(&bs, 8);

      // width
      // nal_start + 12 bits == horizontal_size_value
      uint32_t width = nal_bs_read(&bs, 12);
      if (width != sequence->width)
      {
        changed = true;
        sequence->width = width;
      }
      // height
      // nal_start + 24 bits == vertical_size_value
      uint32_t height = nal_bs_read(&bs, 12);
      if (height != sequence->height)
      {
        changed = true;
        sequence->height = height;
      }

      // aspect ratio
      // nal_start + 28 bits == aspect_ratio_information
      float ratio = sequence->ratio;
      uint32_t ratio_info = nal_bs_read(&bs, 4);
      switch (ratio_info)
      {
        case 0x01:
          ratio = 1.0f;
          break;
        default:
        case 0x02:
          ratio = 4.0f / 3;
          break;
        case 0x03:
          ratio = 16.0f / 9;
          break;
        case 0x04:
          ratio = 2.21f;
          break;
      }
      if (ratio_info != sequence->ratio_info)
      {
        changed = true;
        sequence->ratio = ratio;
        sequence->ratio_info = ratio_info;
      }

      // frame rate
      // nal_start + 32 bits == frame_rate_code
      uint32_t fpsrate = sequence->fps_rate;
      uint32_t fpsscale = sequence->fps_scale;
      uint32_t rate_info = nal_bs_read(&bs, 4);

      switch (rate_info)
      {
        default:
        case 0x01:
          fpsrate = 24000;
          fpsscale = 1001;
          break;
        case 0x02:
          fpsrate = 24000;
          fpsscale = 1000;
          break;
        case 0x03:
          fpsrate = 25000;
          fpsscale = 1000;
          break;
        case 0x04:
          fpsrate = 30000;
          fpsscale = 1001;
          break;
        case 0x05:
          fpsrate = 30000;
          fpsscale = 1000;
          break;
        case 0x06:
          fpsrate = 50000;
          fpsscale = 1000;
          break;
        case 0x07:
          fpsrate = 60000;
          fpsscale = 1001;
          break;
        case 0x08:
          fpsrate = 60000;
          fpsscale = 1000;
          break;
      }

      if (fpsscale != sequence->fps_scale || fpsrate != sequence->fps_rate)
      {
        changed = true;
        sequence->fps_rate = fpsrate;
        sequence->fps_scale = fpsscale;
      }
    }
    nal_start = nal_end;
  }

  return changed;
}

bool CBitstreamConverter::h264_sequence_header(const uint8_t *data, const uint32_t size, h264_sequence *sequence)
{
    // parse nal units until SPS is found
    // and return the width, height and aspect ratio if changed.
    bool changed = false;

    if (!data)
        return changed;

    const uint8_t *p = data;
    const uint8_t *end = p + size;
    const uint8_t *nal_start, *nal_end;

    int profile_idc;
    int chroma_format_idc = 1;
    uint8_t pic_order_cnt_type;
    uint8_t aspect_ratio_idc = 0;
    uint8_t separate_colour_plane_flag = 0;
    int8_t frame_mbs_only_flag = -1;
    unsigned int pic_width, pic_width_cropped;
    unsigned int pic_height, pic_height_cropped;
    unsigned int frame_crop_right_offset = 0;
    unsigned int frame_crop_bottom_offset = 0;
    unsigned int sar_width = 0;
    unsigned int sar_height = 0;

    int lastScale;
    int nextScale;
    int deltaScale;

    nal_start = avc_find_startcode(p, end);

    while (nal_start < end)
    {
        while (!*(nal_start++));

        nal_end = avc_find_startcode(nal_start, end);

        if ((*nal_start & 0x1f) == 7) // SPS
        {
            nal_bitstream bs;
            nal_bs_init(&bs, nal_start, end - nal_start);

            nal_bs_read(&bs, 8); // NAL unit type

            profile_idc = nal_bs_read(&bs, 8);  // profile_idc

            nal_bs_read(&bs, 1);  // constraint_set0_flag
            nal_bs_read(&bs, 1);  // constraint_set1_flag
            nal_bs_read(&bs, 1);  // constraint_set2_flag
            nal_bs_read(&bs, 1);  // constraint_set3_flag
            nal_bs_read(&bs, 4);  // reserved
            nal_bs_read(&bs, 8);  // level_idc
            nal_bs_read_ue(&bs);  // sps_id

            if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
                profile_idc == 244 || profile_idc == 44  || profile_idc == 83  ||
                profile_idc == 86  || profile_idc == 118 || profile_idc == 128 )
            {

                chroma_format_idc = nal_bs_read_ue(&bs); // chroma_format_idc
                // high_profile
                if (chroma_format_idc == 3)
                {
                    separate_colour_plane_flag = nal_bs_read(&bs, 1); // separate_colour_plane_flag
                }

                nal_bs_read_ue(&bs); // bit_depth_luma_minus8
                nal_bs_read_ue(&bs); // bit_depth_chroma_minus8
                nal_bs_read(&bs, 1); // qpprime_y_zero_transform_bypass_flag

                if (nal_bs_read (&bs, 1)) // seq_scaling_matrix_present_flag
                {

                    for (int idx = 0; idx < ((chroma_format_idc != 3) ? 8 : 12); ++idx)
                    {
                        if (nal_bs_read(&bs, 1)) // scaling list present
                        {
                            lastScale = nextScale = 8;
                            int sl_n = ((idx < 6) ? 16 : 64);

                            for(int sl_i = 0; sl_i < sl_n; ++sl_i)
                            {
                                if (nextScale != 0)
                                {
                                    deltaScale = nal_bs_read_se(&bs);
                                    nextScale = (lastScale + deltaScale + 256) % 256;

                                }
                                lastScale = (nextScale == 0) ? lastScale : nextScale;
                            }
                        }
                    }
                }
            }

            nal_bs_read_ue(&bs); // log2_max_frame_num_minus4

            pic_order_cnt_type = nal_bs_read_ue(&bs); // pic_order_cnt_type

            if (pic_order_cnt_type == 0)
                nal_bs_read_ue(&bs); //  log2_max_pic_order_cnt_lsb_minus4
            else if (pic_order_cnt_type == 1)
            {
                nal_bs_read(&bs, 1); // delta_pic_order_always_zero_flag
                nal_bs_read_se(&bs); // offset_for_non_ref_pic
                nal_bs_read_se(&bs); // offset_for_top_to_bottom_field

                unsigned int tmp, idx;
                tmp =  nal_bs_read_ue(&bs);
                for (idx = 0; idx < tmp; ++idx)
                    nal_bs_read_se(&bs); // offset_for_ref_frame[i]
            }

            nal_bs_read_ue(&bs); // num_ref_frames
            nal_bs_read(&bs, 1); // gaps_in_frame_num_allowed_flag

            pic_width = (nal_bs_read_ue(&bs) + 1) * 16 ; // pic_width
            pic_height = (nal_bs_read_ue(&bs) + 1) * 16; // pic_height

            frame_mbs_only_flag = nal_bs_read(&bs, 1); // frame_mbs_only_flag
            if (!frame_mbs_only_flag)
            {
                pic_height *= 2;
                nal_bs_read(&bs, 1); // mb_adaptive_frame_field_flag
            }

            nal_bs_read(&bs, 1); // direct_8x8_inference_flag

            if (nal_bs_read(&bs, 1)) // frame_cropping_flag
            {
                nal_bs_read_ue(&bs); // frame_crop_left_offset
                frame_crop_right_offset = nal_bs_read_ue(&bs); // frame_crop_right_offset
                nal_bs_read_ue(&bs); // frame_crop_top_offset
                frame_crop_bottom_offset = nal_bs_read_ue(&bs); // frame_crop_bottom_offset
            }

            if (nal_bs_read(&bs, 1)) // vui_parameters_present_flag
            {
                if (nal_bs_read(&bs, 1)) //aspect_ratio_info_present_flag
                {
                    aspect_ratio_idc = nal_bs_read(&bs, 8); // aspect_ratio_idc

                    if (aspect_ratio_idc == 255) // EXTENDED_SAR
                    {
                        sar_width  = nal_bs_read(&bs, 16);
                        sar_height = nal_bs_read(&bs, 16);

                    }
                }

                if (nal_bs_read(&bs, 1)) //overscan_info_present_flag
                    nal_bs_read(&bs, 1); //overscan_appropriate_flag

                if (nal_bs_read(&bs, 1))  //video_signal_type_present_flag
                {
                    nal_bs_read(&bs, 3); //video_format
                    nal_bs_read(&bs, 1); //video_full_range_flag
                    if (nal_bs_read(&bs, 1)) // colour_description_present_flag
                    {
                        nal_bs_read(&bs, 8); // colour_primaries
                        nal_bs_read(&bs, 8); // transfer_characteristics
                        nal_bs_read(&bs, 8); // matrix_coefficients
                    }
                }

                if (nal_bs_read(&bs, 1)) //chroma_loc_info_present_flag
                {
                    nal_bs_read_ue(&bs); //chroma_sample_loc_type_top_field ue(v)
                    nal_bs_read_ue(&bs); //chroma_sample_loc_type_bottom_field ue(v)
                }

                if (nal_bs_read(&bs, 1)) //timing_info_present_flag
                {
                    nal_bs_read(&bs, 32); //num_units_in_tick
                    nal_bs_read(&bs, 32); //time_scale
                    nal_bs_read(&bs, 1); // fixed rate
                }
            }

            unsigned int ChromaArrayType, crop;
            ChromaArrayType = separate_colour_plane_flag ? 0 : chroma_format_idc;

            // cropped width
            unsigned int CropUnitX, SubWidthC;
            CropUnitX = 1;
            SubWidthC = chroma_format_idc == 3 ? 1 : 2;
            if (ChromaArrayType != 0)
                CropUnitX = SubWidthC;
            crop = CropUnitX * frame_crop_right_offset;
            pic_width_cropped = pic_width - crop;

            if (pic_width_cropped != sequence->width)
            {
                changed = true;
                sequence->width = pic_width_cropped;
            }

            // cropped height
            unsigned int CropUnitY, SubHeightC;
            CropUnitY = 2 - frame_mbs_only_flag;
            SubHeightC = chroma_format_idc <= 1 ? 2 : 1;
            if (ChromaArrayType != 0)
                CropUnitY *= SubHeightC;
            crop = CropUnitY * frame_crop_bottom_offset;
            pic_height_cropped = pic_height - crop;

            if (pic_height_cropped != sequence->height)
            {
                changed = true;
                sequence->height = pic_height_cropped;
            }

            // aspect ratio
            float ratio = sequence->ratio;
            if (pic_height_cropped)
                ratio = pic_width_cropped / (double) pic_height_cropped;
            switch (aspect_ratio_idc)
            {
                case 0:
                    // Unspecified
                    break;
                case 1:
                    // 1:1
                    break;
                case 2:
                    // 12:11
                    ratio *= 1.0909090909090908f;
                    break;
                case 3:
                    // 10:11
                    ratio *= 0.90909090909090906f;
                    break;
                case 4:
                    // 16:11
                    ratio *= 1.4222222222222222f;
                    break;
                case 5:
                    // 40:33
                    ratio *= 1.2121212121212122f;
                    break;
                case 6:
                    // 24:11
                    ratio *= 2.1818181818181817f;
                    break;
                case 7:
                    // 20:11
                    ratio *= 1.8181818181818181f;
                    break;
                case 8:
                    // 32:11
                    ratio *= 2.9090909090909092f;
                    break;
                case 9:
                    // 80:33
                    ratio *= 2.4242424242424243f;
                    break;
                case 10:
                    // 18:11
                    ratio *= 1.6363636363636365f;
                    break;
                case 11:
                    // 15:11
                    ratio *= 1.3636363636363635f;
                    break;
                case 12:
                    // 64:33
                    ratio *= 1.9393939393939394f;
                    break;
                case 13:
                    // 160:99
                    ratio *= 1.6161616161616161f;
                    break;
                case 14:
                    // 4:3
                    ratio *= 1.3333333333333333f;
                    break;
                case 15:
                    // 3:2
                    ratio *= 1.5f;
                    break;
                case 16:
                    // 2:1
                    ratio *= 2.0f;
                    break;
                case 255:
                    // EXTENDED_SAR
                    if (sar_height)
                        ratio *= sar_width / (float)sar_height;
                    else
                        ratio = 0.0f;
                    break;
            } // switch
            if (aspect_ratio_idc != sequence->ratio_info)
            {
                changed = true;
                sequence->ratio = ratio;
                sequence->ratio_info = aspect_ratio_idc;
            }
            if (changed)
            {
              CLog::Log(LOGDEBUG, "CBitstreamConverter::h264_sequence_header: "
                "width({:d}), height({:d}), ratio({:f}), {:d}x{:d}", pic_width_cropped, pic_height_cropped, ratio, sar_width, sar_height);
            }

            break;
        } // SPS
        nal_start = nal_end;
    }

    return changed;
}

#ifdef HAVE_LIBDOVI
namespace
{
// ST.2084 (PQ) inverse-EOTF constants, for content peak nits from L1 max_pq.
constexpr double ST2084_M1 = 2610.0 / 16384.0;
constexpr double ST2084_M2 = 2523.0 / 4096.0 * 128.0;
constexpr double ST2084_C1 = 3424.0 / 4096.0;
constexpr double ST2084_C2 = 2413.0 / 4096.0 * 32.0;
constexpr double ST2084_C3 = 2392.0 / 4096.0 * 32.0;
constexpr double ST2084_Y_MAX = 10000.0;

// 12-bit PQ code value -> nits (with a few exact fast-paths).
int max_pq_to_nits(int pq)
{
  if (pq < 2055) return 96;
  if (pq >= 4095) return 10000;
  const double e = pq / 4095.0;
  const double p = std::pow(e, 1.0 / ST2084_M2);
  const double num = std::max(p - ST2084_C1, 0.0);
  const double den = ST2084_C2 - ST2084_C3 * p;
  if (std::abs(den) < std::numeric_limits<double>::epsilon())
    return 0;
  return static_cast<int>(std::round(ST2084_Y_MAX * std::pow(num / den, 1.0 / ST2084_M1)));
}

// Append CMv4.0 safe-default metadata to a CMv2.9 RPU (in place; caller emits).
// L8 trim blocks are synthesised from the stream's L2 trims: in CM v4.0 the DM
// computes its trims from L8 ONLY, so an append without L8 silently drops the
// authored trims (the original motivation for the Smart per-frame bypass).
// No-op if already CMv4.0 (level254 present) or the mode does not call for an
// append on this stream (NO_L2 requires an empty L2 block).
//
// l8Targets is the stream's L8 target set: every target an earlier frame had
// keeps an L8 (neutral without trims), as authored CMv4.0 carries them.
//
// Reports WHICH of those outcomes occurred rather than a bare bool: the caller
// logs it, and CMV40_APPEND_FAILED is otherwise undetectable on-box.
DOVICMv40AppendResult AppendCMv40(DOVICMv40Mode mode,
                                  const DoviVdrDmData* vdr,
                                  DoviRpuOpaque* rpu,
                                  uint64_t* l8Targets)
{
  if (!vdr || !rpu)
    return CMV40_APPEND_NO_DM_DATA;
  if (vdr->dm_data.level254)
    return CMV40_APPEND_ALREADY;
  const bool level2IsEmpty = (vdr->dm_data.level2.len == 0);
  const bool shouldAppend = (mode == CMV40_ALWAYS) || level2IsEmpty;
  if (!shouldAppend)
    return CMV40_APPEND_NOT_WANTED;
  // libdovi: 2 = inserted + L8 from L2, 1 = inserted (no L2 trims),
  //          0 = RPU already had CMv4.0, -1 = error.
  const int ret = dovi_rpu_add_cmv40_metadata_with_l8_targets(rpu, l8Targets);
  if (ret == 2)
    return CMV40_APPEND_ADDED_TRIMS;
  if (ret == 1)
    return CMV40_APPEND_ADDED;
  return ret == 0 ? CMV40_APPEND_ALREADY : CMV40_APPEND_FAILED;
}

// Down-convert CMv4.0 -> CMv2.9: remove the CMv4.0 extension blocks
// (L3/L8/L9/L10/L11/L254) from the RPU, leaving a plain CMv2.9 payload. The
// inverse of AppendCMv40, and for the opposite kind of display: CMv2.9-only
// Dolby Vision sets that never learned to fall back from CMv4.0 and go black
// (no OSD either) on it, rather than ignoring the levels they cannot parse.
//
// Gated on level254 (the CMv4.0 marker): libdovi's remove is documented to do
// nothing when there is no CMv4.0 metadata and would still report success, so
// without the gate every CMv2.9 stream would be re-serialised for nothing.
//
// Returns 1 = stripped, 0 = nothing to strip, -1 = libdovi errored.
int StripCMv40(const DoviVdrDmData* vdr, DoviRpuOpaque* rpu)
{
  if (!vdr || !rpu)
    return 0;
  if (!vdr->dm_data.level254)
    return 0;
  // libdovi: 0 = success, -1 = error (the error text lands in RpuOpaque.error).
  return dovi_rpu_remove_cmv40_metadata(rpu) == 0 ? 1 : -1;
}

const char* Cmv40StripResultName(int r)
{
  switch (r)
  {
    case 1:  return "CMv4.0 removed - RPU is now plain CMv2.9";
    case 0:  return "no change - RPU carries no CMv4.0 to remove";
    default: return "FAILED - libdovi rejected the removal";
  }
}

const char* Cmv40AppendResultName(DOVICMv40AppendResult r)
{
  switch (r)
  {
    case CMV40_APPEND_ADDED:       return "metadata added (stream has no L2 trims)";
    case CMV40_APPEND_ADDED_TRIMS: return "metadata added - L2 trims carried into L8";
    case CMV40_APPEND_ALREADY:     return "no change - RPU already carries CMv4.0";
    case CMV40_APPEND_NOT_WANTED:  return "skipped - mode does not append to this RPU";
    case CMV40_APPEND_NO_DM_DATA:  return "skipped - RPU has no VDR DM data";
    case CMV40_APPEND_FAILED:      return "FAILED - libdovi rejected the append";
  }
  return "unknown";
}

const char* DoviL5ReasonName(CDoviL5Resolver::Reason reason)
{
  switch (reason)
  {
    case CDoviL5Resolver::Reason::BARS:
      return "none in the stream: the known bars";
    case CDoviL5Resolver::Reason::ADDED:
      return "bars inside a cropped picture: the ones around it added";
    case CDoviL5Resolver::Reason::UNCERTAIN:
      return "unclear if for the cropped picture: the larger bars";
    case CDoviL5Resolver::Reason::UNCROPPED:
      return "written for the uncropped film: not added twice";
    case CDoviL5Resolver::Reason::INVALID:
      return "not a real picture area: ignored";
    case CDoviL5Resolver::Reason::MEASURED:
      return "larger than the measured bars: those";
    default:
      return "the stream's own";
  }
}
} // namespace

// Processes Dolby Vision RPU
//   - Sets `m_doviIsFEL` flag to true when DV is profile 7 / FEL
//   - Converts to profile 8.1 if `m_convert_dovi` is enabled
//   - Applies the L5 active-area mode (zero / detected offsets) if not SOURCE
//
// The returned data must be freed with `dovi_data_free`
// May be NULL if no processing was done or if parsing errored
const DoviData* CBitstreamConverter::processDoviRpu(uint8_t* buf, uint32_t nalSize)
{
  // L5 "osdst": while an overlay is shown, zero L5 so the bars are not masked over
  // the OSD/subtitles. Takes priority over the L5 mode; forces processing even in
  // SOURCE mode (so the source L5 is suppressed while the overlay is up, and
  // restored the moment it hides).
  const bool l5OverlaySuppress = m_doviL5OsdUnmask && m_doviL5OverlayVisible;
  if (l5OverlaySuppress != m_doviL5Suppressed)
  {
    m_doviL5Suppressed = l5OverlaySuppress;
    CLog::Log(LOGDEBUG, "CBitstreamConverter: DV L5 bars {} (overlay)",
              l5OverlaySuppress ? "un-masked" : "masked again");
  }

  // The bars we know of: DETECT mode's (luma-detected), or geometric ones (hard-cropped
  // display bars, which apply in SOURCE too). Checked against the source L5 per frame below.
  const bool l5BarsValid =
      m_doviL5DetectedValid && (m_doviL5Mode == DOVI_L5_DETECT || m_doviL5Geometric);

  // NOTE: no early-exit for SOURCE mode any more - we always parse the RPU so we
  // can guarantee an L5 block is present (HW5 needs one to engage DM; a missing-L5
  // RPU passed through raw gets no tone-mapping). The parse is cheap; only frames
  // that actually need a change are re-serialized.

  DoviRpuOpaque* rpu = dovi_parse_unspec62_nalu(buf, nalSize);
  const DoviRpuDataHeader* header = dovi_rpu_get_header(rpu);
  const DoviData* rpuData = NULL;

  int ret = 0;
  bool processed = false;

  if (!header)
  {
    dovi_rpu_free(rpu);
    return rpuData;
  }

  // Keep testing until a full enhancement layer is actually seen, rather than
  // deciding on the FIRST RPU this converter ever parses.
  //
  // The single-shot test misreported an entire title whenever the decoder opened
  // anywhere other than a clip start. Measured on M3GAN 2.0: opening the feature
  // from the ISO began mid-GOP, so the first converted access unit was
  // "BL nal_type: 1" with a 73-byte EL slice - no residual, so that RPU reads MEL
  // quite correctly - and the title latched MEL for its whole duration, logging
  // "minimum enhancement layer" at OpenDecoder. The same disc, entered at a
  // segment start, logs "full enhancement layer" for the same stream.
  //
  // Re-testing cannot produce a false positive: a genuine MEL stream's el_type
  // never reads "FEL", so this can only ever correct a missed FEL, never invent
  // one. Latching on the positive keeps it a one-way decision.
  if (!m_doviIsFEL)
  {
    if (header->el_type && (header->guessed_profile == 4 || header->guessed_profile == 7))
    {
      if (StringUtils::EqualsNoCase(header->el_type, "FEL"))
      {
        m_doviIsFEL = true;
        CLog::Log(LOGINFO, "CBitstreamConverter::processDoviRpu - full enhancement layer "
                           "detected (profile {})", header->guessed_profile);
      }
    }
  }

  if (m_convert_dovi && header->guessed_profile == 7)
  {
    ret = dovi_convert_rpu_with_mode(rpu, 2);
    processed = true;
  }

  // L5 active-area (letterbox) offsets.
  //  - Overlay-suppress (osdst) or ZERO mode: whole frame active.
  //  - Otherwise CDoviL5Resolver decides from the source L5 and the known bars; and
  //    ALWAYS guarantee an L5 block exists (inject 0 if absent) so HW5 engages DM - a
  //    missing-L5 RPU passed through raw gets no tone-mapping at all.
  if (ret == 0 && (l5OverlaySuppress || m_doviL5Mode == DOVI_L5_ZERO))
  {
    ret = dovi_rpu_set_active_area_offsets(rpu, 0, 0, 0, 0);
    processed = true;
  }
  else if (ret == 0)
  {
    const DoviVdrDmData* l5vdr = dovi_rpu_get_vdr_dm_data(rpu);
    const bool hasL5Block = l5vdr && l5vdr->dm_data.level5;
    DoviL5Offsets source;
    if (hasL5Block)
      source = {l5vdr->dm_data.level5->active_area_top_offset,
                l5vdr->dm_data.level5->active_area_bottom_offset,
                l5vdr->dm_data.level5->active_area_left_offset,
                l5vdr->dm_data.level5->active_area_right_offset};
    const DoviL5Offsets l5 =
        m_doviL5.Resolve(source, m_doviL5Geometric, l5BarsValid,
                         {m_doviL5DetTop, m_doviL5DetBottom, m_doviL5DetLeft, m_doviL5DetRight});
    const unsigned int reason =
        1u << (2 * static_cast<unsigned int>(m_doviL5.GetReason()) + (l5BarsValid ? 1 : 0));
    if (l5 != source && !(m_doviL5Logged & reason))
    {
      m_doviL5Logged |= reason;
      CLog::Log(LOGINFO, "CBitstreamConverter: DV L5 T{} B{} L{} R{} -> T{} B{} L{} R{} ({})",
                source.top, source.bottom, source.left, source.right, l5.top, l5.bottom, l5.left,
                l5.right, DoviL5ReasonName(m_doviL5.GetReason()));
    }
    // a missing L5 block gets one, a neutral one too, so the DV core tone-maps
    if (!hasL5Block || l5 != source)
    {
      ret = dovi_rpu_set_active_area_offsets(rpu, l5.left, l5.right, l5.top, l5.bottom);
      processed = true;
    }
    if (l5vdr)
      dovi_rpu_free_vdr_dm_data(l5vdr);
  }

  // CMv4.0 -> CMv2.9 down-convert ("Strip"). Shares the spinner with the append
  // modes below and is their inverse: it acts only on native CMv4.0 streams,
  // which the append path deliberately leaves alone.
  if (ret == 0 && m_append_cmv40 == CMV40_STRIP)
  {
    const DoviVdrDmData* vdr = dovi_rpu_get_vdr_dm_data(rpu);
    const int stripResult = StripCMv40(vdr, rpu);
    if (stripResult == 1)
      processed = true;
    // Same one-line-per-stream contract as the append side: first frame, then
    // only when the outcome moves. A libdovi refusal is otherwise invisible -
    // the L5 stage has usually already set `processed`, so a strip that did
    // nothing serialises exactly like one that worked.
    if (!m_cmv40_strip_logged || stripResult != m_cmv40_last_strip_result)
    {
      CLog::Log(stripResult < 0 ? LOGERROR : LOGINFO,
                "CBitstreamConverter::processDoviRpu - CMv4.0 strip -> {}",
                Cmv40StripResultName(stripResult));
      m_cmv40_strip_logged = true;
      m_cmv40_last_strip_result = stripResult;
    }
    if (vdr)
      dovi_rpu_free_vdr_dm_data(vdr);
  }

  // CMv4.0 append: add CMv4.0 metadata to CMv2.9 RPUs. "Smart" decides per
  // frame - append unless the frame's content peak exceeds the display peak by
  // the threshold, in which case CMv2.9 is kept so its L2 trims apply. "Auto"
  // decides once per stream from the source mastering peak. STRIP is excluded
  // explicitly: it shares the spinner but is the inverse operation, and
  // AppendCMv40's no-L2 rule would otherwise fire on it.
  if (ret == 0 && m_append_cmv40 != CMV40_NONE && m_append_cmv40 != CMV40_STRIP)
  {
    const DoviVdrDmData* vdr = dovi_rpu_get_vdr_dm_data(rpu);
    DOVICMv40Mode effectiveMode = m_append_cmv40;
    if (vdr && vdr->dm_data.level254)
    {
      // Native CMv4.0 RPU (level 254 present): the stream already carries the
      // studio's CMv4.0 grade, so there is nothing to append and Smart has
      // nothing to decide - skip the whole append path (and its per-frame
      // evaluation/logging) rather than synthesizing metadata over it.
      effectiveMode = CMV40_NONE;
      if (!m_cmv40_native_logged)
      {
        CLog::Log(LOGINFO, "CBitstreamConverter::processDoviRpu - native CMv4.0 RPU detected - "
                           "CMv4.0 append/Smart is a no-op for this stream");
        m_cmv40_native_logged = true;
      }
    }
    else if (m_append_cmv40 == CMV40_SMART)
    {
      const bool level2IsEmpty = !vdr || (vdr->dm_data.level2.len == 0);
      const bool hasData = (m_smart_display_nits > 0 && vdr && vdr->dm_data.level1);
      const int contentNits =
          hasData ? max_pq_to_nits(static_cast<int>(vdr->dm_data.level1->max_pq)) : 0;
      const int threshold = m_smart_display_nits * (100 + m_smart_threshold_pct) / 100;
      const bool bypass = !level2IsEmpty && hasData && (contentNits > threshold);
      effectiveMode = bypass ? CMV40_NONE : CMV40_ALWAYS;
      // Log only when the inputs or the decision actually move. This used to
      // fire per FRAME: 24-60 lines/s on the video thread, which buries every
      // other event in the log and perturbs the very timing an on-box
      // diagnosis is trying to measure. The state-change INFO lines below
      // carry the decision history; this one carries the numbers behind it.
      if (contentNits != m_smart_last_logged_content ||
          threshold != m_smart_last_logged_threshold || bypass != m_smart_last_logged_bypass)
      {
        m_smart_last_logged_content = contentNits;
        m_smart_last_logged_threshold = threshold;
        m_smart_last_logged_bypass = bypass;
        CLog::Log(LOGDEBUG, LOGVIDEO,
                  "CBitstreamConverter::processDoviRpu - Smart CMv4.0 frame: content {}nits "
                  "display {}nits threshold {}nits ({}%) -> {}",
                  contentNits, m_smart_display_nits, threshold, m_smart_threshold_pct,
                  bypass ? "bypass" : "append");
      }
      if (effectiveMode != m_smart_last_effective)
      {
        if (level2IsEmpty)
          CLog::Log(LOGINFO, "CBitstreamConverter::processDoviRpu - Smart CMv4.0: no L2 trims, "
                             "appending CMv4.0 (evaluated per-frame)");
        else if (!hasData)
          CLog::Log(LOGINFO, "CBitstreamConverter::processDoviRpu - Smart CMv4.0: display nits "
                             "unavailable, defaulting to append (evaluated per-frame)");
        else
          CLog::Log(LOGINFO,
                    "CBitstreamConverter::processDoviRpu - Smart CMv4.0: content {}nits display "
                    "{}nits threshold {}nits ({}%) -> {} (decision changed; evaluated per-frame)",
                    contentNits, m_smart_display_nits, threshold, m_smart_threshold_pct,
                    bypass ? "bypass (no append)" : "append CMv4.0");
        m_smart_last_effective = effectiveMode;
      }
    }
    else if (m_append_cmv40 == CMV40_AUTO)
    {
      // Per-TITLE decision, taken from the stream's mastering peak
      // (source_max_pq), not from the frame. A CMv2.9 grade's L2 trims are
      // authored against that mastering peak; once the display can actually
      // show it - or the title was mastered at or below the selected level -
      // the CMv4.0 grade is the better one, so append. Above it, keep CMv2.9
      // so its trims still apply. A stream with no L2 trims has nothing to
      // lose and is always appended, as in every other mode.
      //
      // Unlike Smart this cannot flip mid-stream (the source peak is a stream
      // constant), so it needs no player-led pin: the CM version on the wire
      // stays put and the sink never re-acquires Dolby Vision.
      const bool level2IsEmpty = !vdr || (vdr->dm_data.level2.len == 0);
      const int srcMaxPq = vdr ? static_cast<int>(vdr->source_max_pq) : 0;
      if (srcMaxPq != m_cmv40_src_pq_memo)
      {
        m_cmv40_src_pq_memo = srcMaxPq;
        m_cmv40_src_nits_memo = max_pq_to_nits(srcMaxPq);
      }
      const int srcMaxNits = m_cmv40_src_nits_memo;
      int triggerNits = 0;
      switch (m_cmv40_auto_trigger)
      {
        case CMV40_AUTO_1000_NITS:  triggerNits = 1000;  break;
        case CMV40_AUTO_2000_NITS:  triggerNits = 2000;  break;
        case CMV40_AUTO_4000_NITS:  triggerNits = 4000;  break;
        case CMV40_AUTO_10000_NITS: triggerNits = 10000; break;
        case CMV40_AUTO_SOURCE:     break;
      }
      // SOURCE is the only trigger that consults the display; the fixed levels
      // do not need it at all. With SOURCE and an unknown display peak (0) the
      // comparison can never pass, so Auto degrades to "append only when the
      // stream has no L2 trims" - said out loud below rather than left silent.
      const bool trigger = (m_cmv40_auto_trigger == CMV40_AUTO_SOURCE)
                               ? (m_smart_display_nits >= srcMaxNits)
                               : (srcMaxNits <= triggerNits);
      effectiveMode = (level2IsEmpty || trigger) ? CMV40_ALWAYS : CMV40_NONE;
      if (effectiveMode != m_cmv40_auto_last_effective)
      {
        m_cmv40_auto_last_effective = effectiveMode;
        const char* outcome = (effectiveMode == CMV40_ALWAYS) ? "append CMv4.0" : "keep CMv2.9";
        if (m_cmv40_auto_trigger == CMV40_AUTO_SOURCE)
          CLog::Log(LOGINFO,
                    "CBitstreamConverter::processDoviRpu - Auto CMv4.0: source {}nits display "
                    "{}nits{} -> {} (decided per title)",
                    srcMaxNits, m_smart_display_nits,
                    m_smart_display_nits > 0 ? "" : " (unknown - trigger cannot pass)", outcome);
        else
          CLog::Log(LOGINFO,
                    "CBitstreamConverter::processDoviRpu - Auto CMv4.0: source {}nits trigger "
                    "<= {}nits -> {} (decided per title)",
                    srcMaxNits, triggerNits, outcome);
      }
    }
    if (effectiveMode != CMV40_NONE)
    {
      const DOVICMv40AppendResult appendResult =
          AppendCMv40(effectiveMode, vdr, rpu, &m_cmv40_l8_targets);
      if (appendResult == CMV40_APPEND_ADDED || appendResult == CMV40_APPEND_ADDED_TRIMS)
        processed = true;
      // What the RPU actually GOT. The Smart lines above only report the
      // decision, and the L5 stage has usually already set `processed`, so
      // without this an append that never happened is invisible in the log.
      // First attempt + every outcome change: one line per healthy stream.
      if (!m_cmv40_append_result_logged || appendResult != m_cmv40_last_append_result)
      {
        CLog::Log(appendResult == CMV40_APPEND_FAILED ? LOGERROR : LOGINFO,
                  "CBitstreamConverter::processDoviRpu - CMv4.0 append -> {}",
                  Cmv40AppendResultName(appendResult));
        m_cmv40_append_result_logged = true;
        m_cmv40_last_append_result = appendResult;
      }
    }
    if (vdr)
      dovi_rpu_free_vdr_dm_data(vdr);
  }

  if (ret == 0 && processed)
    rpuData = dovi_write_unspec62_nalu(rpu);

  dovi_rpu_free_header(header);
  dovi_rpu_free(rpu);

  return rpuData;
}
#endif
