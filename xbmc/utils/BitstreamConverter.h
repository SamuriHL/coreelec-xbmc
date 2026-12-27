/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/FFmpeg.h"

#include <stdint.h>

#include <optional>

extern "C"
{
#include <libavutil/avutil.h>
#include <libavformat/avformat.h>
#include <libavfilter/avfilter.h>
#include <libavcodec/avcodec.h>

#ifdef HAVE_LIBDOVI
#include <libdovi/rpu_parser.h>
#endif
}

// HDR10+ -> Dolby Vision profile 8.1 conversion: SEI extractors + RPU synthesis.
#include "DoviL5.h"
#include "HevcSei.h"
#include "HDR10PlusConvert.h"

typedef struct
{
  const uint8_t* data;
  const uint8_t* end;
  int head;
  uint64_t cache;
} nal_bitstream;

typedef struct mpeg2_sequence
{
  uint32_t width;
  uint32_t height;
  uint32_t fps_rate;
  uint32_t fps_scale;
  float ratio;
  uint32_t ratio_info;
} mpeg2_sequence;

typedef struct h264_sequence
{
  uint32_t  width;
  uint32_t  height;
  float     ratio;
  uint32_t  ratio_info;
} h264_sequence;

typedef struct
{
  int profile_idc;
  int level_idc;
  int sps_id;

  int chroma_format_idc;
  int separate_colour_plane_flag;
  int bit_depth_luma_minus8;
  int bit_depth_chroma_minus8;
  int qpprime_y_zero_transform_bypass_flag;
  int seq_scaling_matrix_present_flag;

  int log2_max_frame_num_minus4;
  int pic_order_cnt_type;
  int log2_max_pic_order_cnt_lsb_minus4;

  int max_num_ref_frames;
  int gaps_in_frame_num_value_allowed_flag;
  int pic_width_in_mbs_minus1;
  int pic_height_in_map_units_minus1;

  int frame_mbs_only_flag;
  int mb_adaptive_frame_field_flag;

  int direct_8x8_inference_flag;

  int frame_cropping_flag;
  int frame_crop_left_offset;
  int frame_crop_right_offset;
  int frame_crop_top_offset;
  int frame_crop_bottom_offset;
} sps_info_struct;

class CBitstreamParser
{
public:
  CBitstreamParser();
  ~CBitstreamParser() = default;

  static bool Open() { return true; }
  static void Close();
  static bool CanStartDecode(const uint8_t* buf, int buf_size);
};

// Dolby Vision CMv4.0 metadata mode (coreelec.amlogic.dolbyvision.cmv40.append).
// NO_L2 through AUTO all append CMv4.0 metadata to CMv2.9 titles, differing
// only in when: SMART re-decides every frame, AUTO once per title. STRIP is
// the inverse operation - it removes CMv4.0 from titles that carry it, leaving
// plain CMv2.9. See CBitstreamConverter::processDoviRpu.
enum DOVICMv40Mode : int
{
  CMV40_NONE = 0,   // Off - never append
  CMV40_NO_L2,      // append only when the stream lacks L2 trims
  CMV40_ALWAYS,     // always append
  CMV40_SMART,      // per-frame: append unless content peak > display*(1+pct)
  CMV40_AUTO,       // per-title: append when the source mastering peak passes
                    // the trigger below (or the stream has no L2 trims)
  CMV40_STRIP,      // down-convert: remove CMv4.0, leave the RPU plain CMv2.9
};

// What CMV40_AUTO tests the stream's source mastering peak against. SOURCE
// compares it to the display's own peak (append when the display can already
// show the whole grade); the fixed values append when the title was mastered
// at or below that brightness. Unlike SMART this is a per-title decision - the
// source peak is a stream constant - so it never flips mid-playback.
enum DOVICMv40AutoTrigger : int
{
  CMV40_AUTO_SOURCE = 0,   // display peak >= source mastering peak
  CMV40_AUTO_1000_NITS,    // source mastering peak <= 1000 nits
  CMV40_AUTO_2000_NITS,
  CMV40_AUTO_4000_NITS,
  CMV40_AUTO_10000_NITS,
};

// What actually happened to the RPU when an append was attempted. The Smart
// decision logging says what we DECIDED; this says what the RPU GOT, which is
// not inferable from the rest of the log: the L5 stage has usually already
// flagged the RPU for re-serialisation, so a libdovi append that silently did
// nothing looks identical to one that worked.
enum DOVICMv40AppendResult : int
{
  CMV40_APPEND_ADDED = 0,    // CMv4.0 metadata inserted (stream had no L2 trims)
  CMV40_APPEND_ADDED_TRIMS,  // inserted + L8 synthesised from the stream's L2 trims
  CMV40_APPEND_ALREADY,      // RPU already carried CMv4.0 - nothing to do
  CMV40_APPEND_NOT_WANTED,   // mode does not call for an append on this RPU
  CMV40_APPEND_NO_DM_DATA,   // RPU carries no VDR DM data to extend
  CMV40_APPEND_FAILED,       // libdovi refused or errored
};

// DV Level 5 (active-area / letterbox) handling for the RPU. See
// CBitstreamConverter::processDoviRpu.
enum DOVIL5Mode : int
{
  DOVI_L5_SOURCE = 0, // leave the RPU's L5 offsets as authored
  DOVI_L5_ZERO,       // force 0,0,0,0 (full frame active - old dovizerolevel5=on)
  DOVI_L5_DETECT,     // inject detected active-area offsets when source L5 is empty
};

class CBitstreamConverter
{
public:
  // Reads transfer_characteristics out of the HEVC SPS VUI in `extradata`.
  // nullopt when there is no SPS, no VUI, or the bitstream runs short - the
  // caller then keeps whatever the container declared.
  static std::optional<uint8_t> hevc_extract_sps_vui_transfer(const uint8_t* extradata,
                                                              size_t size);

  CBitstreamConverter();
  ~CBitstreamConverter();

  bool Open(enum AVCodecID codec, uint8_t* in_extradata, int in_extrasize, bool to_annexb);
  void Close();
  bool NeedConvert() const { return m_convert_bitstream; }
  bool Convert(uint8_t* pData, int iSize);
  bool Convert(uint8_t *pData_bl, int iSize_bl, uint8_t *pData_el, int iSize_el);
  uint8_t* GetConvertBuffer() const;
  int GetConvertSize() const;
  uint8_t* GetExtraData();
  const uint8_t* GetExtraData() const;
  int GetExtraSize() const;
  void ResetStartDecode();
  bool CanStartDecode() const;
  /*! \brief The decoder starts anew: hold the enhancement layer until its parameter sets */
  void RestartEnhancementLayer() { m_elStarted = false; }
  void SetConvertDovi(bool value) { m_convert_dovi = value; }
  // Real DV RPU stream (profile 5/7/8): run processDoviRpu on the already-
  // annex-b single-stream path too (TS/M2TS input), so L5 active-area and
  // CMv4.0 append apply there like they do on the hvcC and dual-layer paths.
  // Without this, that path only processed the RPU when the profile-7 -> 8.1
  // conversion (m_convert_dovi, S5-only) was active.
  void SetProcessDoviRpu(bool value) { m_process_dovi_rpu = value; }
  void SetRemoveDovi(bool value) { m_removeDovi = value; }
  void SetRemoveHdr10Plus(bool value) { m_removeHdr10Plus = value; }
  // HDR10+ -> Dolby Vision profile 8.1: synthesize a DV RPU from HDR10+ dynamic
  // metadata and inject it into the stream (see ProcessSeiPrefix / the h265 loop).
  void SetConvertHdr10Plus(bool value) { m_convert_Hdr10Plus = value; }
  void SetConvertHdr10PlusPeakBrightnessSource(enum PeakBrightnessSource value)
  {
    m_convert_Hdr10Plus_peak_brightness_source = value;
  }
  // Compat shim for the other platforms (WebOS/Android) that still drive the
  // stock boolean: on -> Zero, off -> Source.
  void SetDoviZeroLevel5(bool value) { m_doviL5Mode = value ? DOVI_L5_ZERO : DOVI_L5_SOURCE; }
  void SetDoviL5Mode(int mode) { m_doviL5Mode = mode; }
  // Detected active-area offsets (valid only when the detector has finished);
  // used in DOVI_L5_DETECT mode when the source RPU carries no L5.
  void SetDoviL5DetectedOffsets(bool valid, uint16_t top, uint16_t bottom, uint16_t left,
                                uint16_t right)
  {
    m_doviL5DetectedValid = valid;
    m_doviL5DetTop = top;
    m_doviL5DetBottom = bottom;
    m_doviL5DetLeft = left;
    m_doviL5DetRight = right;
  }
  // L5 "osdst": when the osd-unmask setting is on AND an overlay (OSD/subtitle) is
  // on screen, force L5 to zero so the letterbox bars are not masked over the
  // overlay. m_doviL5OverlayVisible is refreshed per-packet from the GUI state.
  void SetDoviL5OsdUnmask(bool value) { m_doviL5OsdUnmask = value; }
  void SetDoviL5OverlayVisible(bool value) { m_doviL5OverlayVisible = value; }
  // Geometric letterbox for hard-cropped content: the detected offsets describe
  // display-scaling bars (not baked-in bars), so they apply in SOURCE mode too.
  // The coded frame's size lets the source L5 be checked (0 = unknown, no check).
  void SetDoviL5Geometric(bool value, int width, int height)
  {
    m_doviL5Geometric = value;
    m_doviL5.SetFrame(width, height);
  }
  // CMv4.0 append: mode + smart-bypass inputs. Set the two bypass inputs
  // BEFORE SetAppendCMv40 (it resets the per-decision logging sentinels). The
  // bypass inputs are only consulted when the mode is CMV40_SMART. Safe to
  // re-call mid-stream (live-apply); the sentinel reset re-states the current
  // decision and append outcome once, rather than per frame.
  void SetAppendCMv40(enum DOVICMv40Mode value) { m_append_cmv40 = value; m_smart_last_effective = CMV40_SMART; m_cmv40_native_logged = false; m_cmv40_append_result_logged = false; m_cmv40_strip_logged = false; m_cmv40_auto_last_effective = CMV40_SMART; m_cmv40_src_pq_memo = -1; }
  void SetSmartBypassDisplayNits(int nits) { m_smart_display_nits = nits; }
  void SetSmartBypassThresholdPct(int pct) { m_smart_threshold_pct = pct; }
  // CMV40_AUTO trigger. Set BEFORE SetAppendCMv40, like the bypass inputs.
  void SetCMv40AutoTrigger(enum DOVICMv40AutoTrigger value) { m_cmv40_auto_trigger = value; }
  void SetKeepHevcLayers(bool value) { m_keepHevcLayers = value; }
  bool GetDoviIsFEL() const { return m_doviIsFEL; }
  //! @brief Whether the access unit just converted contained an IRAP (IDR/CRA/BLA).
  //! A seamless Blu-ray branch is authored to start on one, and that IRAP is what
  //! resets decoder references. Only the dual-layer overload classifies the unit,
  //! so `known` is false after a single-layer conversion; a caller must treat
  //! unknown as "do not act", never as "no IRAP".
  bool GetLastAuIsIrap(bool& known) const
  {
    known = m_lastAuIrapKnown;
    return m_lastAuIsIrap;
  }
  bool GetIsHdrPlus() const { return m_IsHdr10Plus; }

  // Profile-7 FEL tiny-IDR padding (see AppendHEVCFillerNAL). Public because
  // CAMLCodec has to widen its idle-input wedge detector by exactly this much:
  // a padded access unit is deliberately larger than the parser fetch quantum,
  // which is also the threshold that decides a short buffer is idle rather
  // than stalled.
  // The kernel vh265 parser fetch quantum: an access unit smaller than this
  // is never handed to the decoder, so this - not any single NAL's size - is
  // what decides whether a unit needs padding.
  static constexpr uint32_t DV_FEL_TINY_AU_THRESHOLD = 16384;
  static constexpr uint32_t DV_FEL_IDR_FILLER_PAYLOAD = 32 * 1024;

  static bool mpeg2_sequence_header(const uint8_t* data,
                                    const uint32_t size,
                                    mpeg2_sequence* sequence);
  static bool h264_sequence_header(const uint8_t *data,
                                   const uint32_t size,
                                   h264_sequence *sequence);

protected:
  static int avc_parse_nal_units(AVIOContext* pb, const uint8_t* buf_in, int size);
  static int avc_parse_nal_units_buf(const uint8_t* buf_in, uint8_t** buf, int* size);
  int isom_write_avcc(AVIOContext* pb, const uint8_t* data, int len);
  // bitstream to bytestream (Annex B) conversion support.
  bool IsIDR(uint8_t unit_type);
  bool IsSlice(uint8_t unit_type);
  static void AppendHEVCFillerNAL(uint8_t** poutbuf,
                                  uint32_t* poutbuf_size,
                                  uint32_t payload_size);
  bool BitstreamConvertInitAVC(void* in_extradata, int in_extrasize);
  bool BitstreamConvertInitHEVC(void* in_extradata, int in_extrasize);
  bool BitstreamConvertInitVVC(void* in_extradata, int in_extrasize);
  bool BitstreamConvert(uint8_t* pData, int iSize, uint8_t** poutbuf, int* poutbuf_size);
  static void BitstreamAllocAndCopy(uint8_t** poutbuf,
                                    int* poutbuf_size,
                                    const uint8_t* sps_pps,
                                    uint32_t sps_pps_size,
                                    const uint8_t* in,
                                    uint32_t in_size,
                                    uint8_t nal_type);
  static void BitstreamAllocAndCopy(uint8_t** poutbuf,
                                    uint32_t* poutbuf_size,
                                    const uint8_t* in,
                                    uint32_t in_size,
                                    uint8_t nal_type);

#ifdef HAVE_LIBDOVI
  const DoviData* processDoviRpu(uint8_t* buf, uint32_t nalSize);
#endif

  // HDR10+ -> DV 8.1: accumulate the source's static HDR metadata (mastering
  // display + content light level) from SEI, used to build the synthesized RPU.
  void ApplyMasteringDisplayColourVolume(const MasteringDisplayColourVolume& metadata);
  void ApplyContentLightLevel(const ContentLightLevel& metadata);

  typedef struct omx_bitstream_ctx {
      uint8_t  length_size;
      uint8_t  first_idr;
      uint8_t  idr_sps_pps_seen;
      uint8_t *sps_pps_data;
      uint32_t size;
  } omx_bitstream_ctx;

  uint8_t* m_convertBuffer;
  int m_convertSize;
  uint8_t* m_inputBuffer;
  int m_inputSize;
  bool HoldEnhancementLayer(const uint8_t* nal, uint32_t size);

  uint32_t m_sps_pps_size;
  omx_bitstream_ctx m_sps_pps_context;
  bool m_convert_bitstream;
  bool m_to_annexb;
  bool m_combine;

  FFmpegExtraData m_extraData;
  bool m_convert_3byteTo4byteNALSize;
  bool m_convert_bytestream;
  AVCodecID m_codec;
  bool m_start_decode;
  bool m_elStarted{false};
  bool m_convert_dovi;
  bool m_process_dovi_rpu{false};
  bool m_removeDovi;
  bool m_removeHdr10Plus;
  int m_doviL5Mode{DOVI_L5_SOURCE};
  bool m_doviL5DetectedValid{false};
  uint16_t m_doviL5DetTop{0};
  uint16_t m_doviL5DetBottom{0};
  uint16_t m_doviL5DetLeft{0};
  uint16_t m_doviL5DetRight{0};
  bool m_doviL5OsdUnmask{false};
  bool m_doviL5OverlayVisible{false};
  bool m_doviL5Suppressed{false};
  bool m_doviL5Geometric{false};
  CDoviL5Resolver m_doviL5;
  unsigned int m_doviL5Logged{0}; //!< each reason once per stream
  enum DOVICMv40Mode m_append_cmv40{CMV40_NONE};
  int m_smart_display_nits{0};
  int m_smart_threshold_pct{20};
  DOVICMv40Mode m_smart_last_effective{CMV40_SMART};
  int m_smart_last_logged_content{-1};
  int m_smart_last_logged_threshold{-1};
  bool m_smart_last_logged_bypass{false};
  bool m_cmv40_native_logged{false};
  // append-outcome logging: emit on the first attempt and whenever the outcome
  // changes, so a healthy stream costs one line but a failure cannot hide
  bool m_cmv40_append_result_logged{false};
  DOVICMv40AppendResult m_cmv40_last_append_result{CMV40_APPEND_ADDED};
  // strip-outcome logging: same one-line-per-stream contract as the append side
  bool m_cmv40_strip_logged{false};
  int m_cmv40_last_strip_result{-2};
  enum DOVICMv40AutoTrigger m_cmv40_auto_trigger{CMV40_AUTO_SOURCE};
  // source_max_pq -> nits is a PQ EOTF evaluation and the field is a stream
  // constant, so convert it once per distinct value instead of per frame.
  int m_cmv40_src_pq_memo{-1};
  int m_cmv40_src_nits_memo{0};
  // Sentinel-as-"not yet decided": the effective mode is only ever ALWAYS or
  // NONE, so CMV40_SMART means nothing has been logged for this stream yet.
  DOVICMv40Mode m_cmv40_auto_last_effective{CMV40_SMART};
  // CMv4.0 append: the stream's L8 target set (bit n = target display index n)
  uint64_t m_cmv40_l8_targets{0};
  bool m_doviIsFEL{false};
  bool m_lastAuIsIrap = false;
  bool m_lastAuIrapKnown = false;
  bool m_IsHdr10Plus{false};
  bool m_Hdr10PlusTested{false};
  bool m_convert_Hdr10Plus{false};
  enum PeakBrightnessSource m_convert_Hdr10Plus_peak_brightness_source{PeakBrightnessSource::HistogramPlus};
  HDRStaticMetadataInfo m_hdrStaticMetadataInfo;
  // Held across access units that carry neither an HDR10+ SEI nor a native RPU,
  // so TV-led DV doesn't lose its per-frame metadata when a source drops HDR10+
  // SEI mid-stream (e.g. AMZN encodes omit it for end credits).
  Hdr10PlusMetadata m_lastHdr10PlusMeta{};
  bool m_lastHdr10PlusMetaValid{false};
  Hdr10PlusRpuCache m_hdr10PlusRpuCache;
  bool m_keepHevcLayers{false};
};
