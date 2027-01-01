/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <algorithm>
#include <math.h>

#include "DVDCodecs/DVDFactoryCodec.h"
#include "utils/MemUtils.h"
#include "DVDVideoCodecAmlogic.h"
#include "windowing/amlogic/GraphicsTick.h"
#include "utils/PresentationTimeline.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "DVDStreamInfo.h"
#include "filesystem/File.h"
#include "AMLCodec.h"
#include "cores/VideoPlayer/VideoRenderers/RenderManager.h"
#include "ServiceBroker.h"
#include "utils/AMLUtils.h"
#include "windowing/amlogic/DisplayState.h"
#include "windowing/amlogic/SettingsMirror.h"
#include "utils/HDRCapabilities.h"
#include "utils/log.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/Thread.h"
#include "windowing/WinSystem.h"

#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

extern "C"
{
#include <libavutil/hdr_dynamic_metadata.h>
}

#define __MODULE_NAME__ "DVDVideoCodecAmlogic"

namespace
{
// BL/EL pairing slack on the demuxer dts, in DVD_TIME units. One frame at
// 23.976fps is ~41708, so this is a quarter frame - wide enough to absorb the
// sub-millisecond rounding between the two layers' timestamps, far too narrow
// to let neighbouring frames pair.
constexpr double DL_PAIR_DTS_TOLERANCE = 10000.0;

// How far ahead of an incoming packet a QUEUED packet of the other layer may be
// and still plausibly be waiting for its partner. Legitimate BL/EL arrival skew
// is a demuxer interleave artefact measured in frames; a queued packet seconds
// ahead is not waiting, it is left over from the clip that just ended, whose raw
// timeline restarts backwards at a seamless branch (60.0s on M3GAN 2.0
// 00801.mpls). Comfortably above any real skew, far below any real restart.
constexpr double DL_STALE_QUEUE_LEAD = 2.0 * DVD_TIME_BASE;

// Display's DV VSVDB target max luminance in nits, for the Smart CMv4.0
// bypass default. Delegates to AMLUtils' injection-aware parser (the local
// duplicate read dv_cap directly, which reports the INJECTED block while a
// max-lum override is live - review finding F15). 0 = unavailable, caller
// keeps the manual override behaviour.
int GetDisplayVsvdbMaxNits()
{
  return aml_display_vsvdb_max_nits();
}
// The h264_mvc driver finds a picture's pts by a stream position that can be up to 256 bytes low
// and allows for that by looking 256 bytes further on. A picture must be larger than that plus the
// headers before its first slice, or the next one's pts is found. Zero bytes may follow a NAL unit.
void PadMvcUnit(std::vector<uint8_t>& unit)
{
  constexpr size_t minSize = 1024;
  if (unit.size() < minSize)
    unit.resize(minSize, 0);
}
} // namespace

CAMLVideoBufferPool::~CAMLVideoBufferPool()
{
  CLog::Log(LOGDEBUG, "CAMLVideoBufferPool::~CAMLVideoBufferPool: Deleting {:d} buffers", static_cast<unsigned int>(m_videoBuffers.size()) );
  for (auto buffer : m_videoBuffers)
    delete buffer;
}

CVideoBuffer* CAMLVideoBufferPool::Get()
{
  std::unique_lock<CCriticalSection> lock(m_criticalSection);

  if (m_freeBuffers.empty())
  {
    m_freeBuffers.push_back(m_videoBuffers.size());
    m_videoBuffers.push_back(new CAMLVideoBuffer(static_cast<int>(m_videoBuffers.size())));
  }
  int bufferIdx(m_freeBuffers.back());
  m_freeBuffers.pop_back();
  // ISS27-D3 (log only): the decoder frames Kodi holds
  PRESENTATION::StallDiag().poolInUse.store(
      static_cast<int>(m_videoBuffers.size() - m_freeBuffers.size()), std::memory_order_relaxed);
  PRESENTATION::StallDiag().poolSize.store(static_cast<int>(m_videoBuffers.size()),
                                           std::memory_order_relaxed);

  m_videoBuffers[bufferIdx]->Acquire(shared_from_this());

  return m_videoBuffers[bufferIdx];
}

void CAMLVideoBufferPool::Return(int id)
{
  std::unique_lock<CCriticalSection> lock(m_criticalSection);
  if (m_videoBuffers[id]->m_amlCodec)
  {
    m_videoBuffers[id]->m_amlCodec->ReleaseFrame(m_videoBuffers[id]->m_bufferIndex, true,
                                                 m_videoBuffers[id]->m_sessionGen);
    m_videoBuffers[id]->m_amlCodec = nullptr;
  }
  m_freeBuffers.push_back(id);
  PRESENTATION::StallDiag().poolInUse.store(
      static_cast<int>(m_videoBuffers.size() - m_freeBuffers.size()), std::memory_order_relaxed);
}

/***************************************************************************/

CDVDVideoCodecAmlogic::CDVDVideoCodecAmlogic(CProcessInfo &processInfo)
  : CDVDVideoCodec(processInfo)
  , m_pFormatName("amcodec")
  , m_opened(false)
  , m_codecControlFlags(0)
  , m_framerate(0.0)
  , m_video_rate(0)
  , m_mpeg2_sequence(NULL)
  , m_h264_sequence(NULL)
  , m_has_keyframe(false)
  , m_bitparser(NULL)
  , m_bitstream(NULL)
{
}

CDVDVideoCodecAmlogic::~CDVDVideoCodecAmlogic()
{
  Close();
}

std::unique_ptr<CDVDVideoCodec> CDVDVideoCodecAmlogic::Create(CProcessInfo& processInfo)
{
  return std::make_unique<CDVDVideoCodecAmlogic>(processInfo);
}

bool CDVDVideoCodecAmlogic::Register()
{
  CDVDFactoryCodec::RegisterHWVideoCodec("amlogic_dec", CDVDVideoCodecAmlogic::Create);
  return true;
}

bool CDVDVideoCodecAmlogic::Open(CDVDStreamInfo &hints, CDVDCodecOptions &options)
{
  if (!OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_VIDEOPLAYER_USEAMCODEC))
    return false;
  if ((hints.stills && hints.fpsrate == 0) || hints.width == 0)
    return false;

  // close open decoder if necessary
  if (m_opened)
    Close();

  // fresh stream: forget the previous stream's timeout/reopen history
  m_timeoutFlushCount = 0;
  m_reopenCount = 0;
  m_lastTimeoutFlush = {};

  m_hints = hints;
  m_hints.pClock = hints.pClock;

  m_nalLengthSize = 0;
  m_streamMeta = {};
  m_stripHdr10Plus = false;
  m_metadataSequencer.Reset();
  m_decodeOrderPts = {};

  CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::Opening: codec {:d} profile:{:d} extra_size:{:d}", m_hints.codec, hints.profile, hints.extradata.GetSize());

  switch(m_hints.codec)
  {
    case AV_CODEC_ID_MJPEG:
      m_pFormatName = "am-mjpeg";
      break;
    case AV_CODEC_ID_MPEG1VIDEO:
    case AV_CODEC_ID_MPEG2VIDEO:
      if (m_hints.width <= OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECMPEG2))
        goto FAIL;

      switch(m_hints.profile)
      {
        case AV_PROFILE_MPEG2_422:
          CLog::Log(LOGDEBUG, "{}: MPEG2 unsupported hints.profile({:d})", __MODULE_NAME__, m_hints.profile);
          goto FAIL;
      }

      // if we have SD PAL content assume it is widescreen
      // correct aspect ratio will be detected later anyway
      if ((m_hints.width == 720 || m_hints.width == 544 || m_hints.width == 480) && m_hints.height == 576 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;

      m_mpeg2_sequence_pts = 0;
      m_mpeg2_sequence = new mpeg2_sequence;
      m_mpeg2_sequence->width  = m_hints.width;
      m_mpeg2_sequence->height = m_hints.height;
      m_mpeg2_sequence->ratio  = m_hints.aspect;
      m_mpeg2_sequence->fps_rate  = m_hints.fpsrate;
      m_mpeg2_sequence->fps_scale  = m_hints.fpsscale;
      m_pFormatName = "am-mpeg2";
      break;
    case AV_CODEC_ID_H264:
      if (m_hints.width <= OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECH264))
      {
        CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::h264 size check failed {:d}",OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECH264));
        goto FAIL;
      }
      switch(hints.profile)
      {
        case AV_PROFILE_H264_HIGH_10:
        case AV_PROFILE_H264_HIGH_10_INTRA:
        case AV_PROFILE_H264_HIGH_422:
        case AV_PROFILE_H264_HIGH_422_INTRA:
        case AV_PROFILE_H264_HIGH_444_PREDICTIVE:
        case AV_PROFILE_H264_HIGH_444_INTRA:
        case AV_PROFILE_H264_CAVLC_444:
          CLog::Log(LOGDEBUG, "{}: H264 unsupported hints.profile({:d})", __MODULE_NAME__, m_hints.profile);
          goto FAIL;
      }
      if ((aml_support_h264_4k2k() == AML_NO_H264_4K2K) && ((m_hints.width > 1920) || (m_hints.height > 1088)))
      {
        CLog::Log(LOGDEBUG, "{}::{} - 4K H264 is supported only on Amlogic S802 and S812 chips or newer", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }

      if (m_hints.aspect == 0.0)
      {
        m_h264_sequence_pts = 0;
        m_h264_sequence = new h264_sequence;
        m_h264_sequence->width  = m_hints.width;
        m_h264_sequence->height = m_hints.height;
        m_h264_sequence->ratio  = m_hints.aspect;
      }

      // convert h264-avcC to h264-annex-b as h264-avcC
      // under streamers can have issues when seeking.
      if (m_hints.extradata && m_hints.extradata.GetData()[0] == 1)
      {
        // length-prefix size from the original avcC
        if (m_hints.extradata.GetSize() > 4)
          m_nalLengthSize = (m_hints.extradata.GetData()[4] & 0x3) + 1;

        m_bitstream = new CBitstreamConverter;
        m_bitstream->Open(m_hints.codec, m_hints.extradata.GetData(), m_hints.extradata.GetSize(), true);
        m_bitstream->ResetStartDecode();
        // make sure we do not leak the existing m_hints.extradata
        m_hints.extradata = {};
        m_hints.extradata = FFmpegExtraData(m_bitstream->GetExtraSize());
        memcpy(m_hints.extradata.GetData(), m_bitstream->GetExtraData(), m_hints.extradata.GetSize());
      }
      else
      {
        m_bitparser = new CBitstreamParser();
        m_bitparser->Open();
      }

      // MVC: the firmware corrupts the dependent view when frame_num wraps around,
      // rewrite the Annex-B stream (header and packets) to 16 bit frame_num.
      // The subtitle depth comes from the stream's offset metadata.
      if (m_hints.codec_tag == MKTAG('A', 'M', 'V', 'C') ||
          m_hints.codec_tag == MKTAG('M', 'V', 'C', '1'))
      {
        m_pFormatName = "am-h264mvc";
        m_frameNumRewriter = std::make_unique<CMVCFrameNumRewriter>();
        m_mvcOffsets = std::make_unique<CMVCOffsetMetadata>();
        if (m_hints.extradata && m_frameNumRewriter->ProcessAnnexB(m_hints.extradata.GetData(),
                                                                   m_hints.extradata.GetSize(),
                                                                   m_frameNumBuffer))
        {
          m_hints.extradata = FFmpegExtraData(m_frameNumBuffer.size());
          memcpy(m_hints.extradata.GetData(), m_frameNumBuffer.data(), m_frameNumBuffer.size());
        }
        CLog::Log(LOGDEBUG, "{}: MVC frame_num rewrite enabled", __MODULE_NAME__);
      }
      else
        m_pFormatName = "am-h264";

      // if we have SD PAL content assume it is widescreen
      // correct aspect ratio will be detected later anyway
      if (m_hints.width == 720 && m_hints.height == 576 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;

      // assume widescreen for "HD Lite" channels
      // correct aspect ratio will be detected later anyway
      if ((m_hints.width == 1440 || m_hints.width ==1280) && m_hints.height == 1080 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;;

      break;
    case AV_CODEC_ID_MPEG4:
    case AV_CODEC_ID_MSMPEG4V2:
    case AV_CODEC_ID_MSMPEG4V3:
      if (m_hints.width <= OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECMPEG4))
        goto FAIL;
      m_pFormatName = "am-mpeg4";
      break;
    case AV_CODEC_ID_H263:
    case AV_CODEC_ID_H263P:
    case AV_CODEC_ID_H263I:
      // amcodec can't handle h263
      CLog::Log(LOGDEBUG, "{}::{} - amcodec does not support H263", __MODULE_NAME__, __FUNCTION__);
      goto FAIL;
//    case AV_CODEC_ID_FLV1:
//      m_pFormatName = "am-flv1";
//      break;
    case AV_CODEC_ID_RV10:
    case AV_CODEC_ID_RV20:
    case AV_CODEC_ID_RV30:
    case AV_CODEC_ID_RV40:
      // m_pFormatName = "am-rv";
      // rmvb is not handled well by amcodec
      CLog::Log(LOGDEBUG, "{}::{} - amcodec does not support RMVB", __MODULE_NAME__, __FUNCTION__);
      goto FAIL;
    case AV_CODEC_ID_VC1:
      m_pFormatName = "am-vc1";
      break;
    case AV_CODEC_ID_WMV3:
      m_pFormatName = "am-wmv3";
      break;
    case AV_CODEC_ID_AVS:
    case AV_CODEC_ID_CAVS:
      m_pFormatName = "am-avs";
      break;
    case AV_CODEC_ID_AVS2:
      if (!aml_support_avs2())
      {
        CLog::Log(LOGDEBUG, "{}::{} - AVS2 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-avs2";
      break;
    case AV_CODEC_ID_AVS3:
      if (!aml_support_avs3())
      {
        CLog::Log(LOGDEBUG, "{}::{} - AVS3 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-avs3";
      break;
    case AV_CODEC_ID_VP9:
      if (!aml_support_vp9())
      {
        CLog::Log(LOGDEBUG, "{}::{} - VP9 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-vp9";
      break;
    case AV_CODEC_ID_AV1:
      if (!aml_support_av1())
      {
        CLog::Log(LOGDEBUG, "{}::{} - AV1 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-av1";
      break;
    case AV_CODEC_ID_HEVC:
      if (aml_support_hevc()) {
        if (!aml_support_hevc_8k4k() && ((m_hints.width > 4096) || (m_hints.height > 2176)) &&
            !(aml_support_hevc_oversize_dw() && m_hints.width <= 8192 && m_hints.height <= 4608 &&
              m_hints.width * m_hints.height > 4096 * 2304 &&
              m_hints.width * m_hints.height <= 2 * 4096 * 2304))
        {
          CLog::Log(LOGDEBUG, "{}::{} - 8K HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
          goto FAIL;
        } else if (!aml_support_hevc_4k2k() && ((m_hints.width > 1920) || (m_hints.height > 1088)))
        {
          CLog::Log(LOGDEBUG, "{}::{} - 4K HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
          goto FAIL;
        }
      } else {
        CLog::Log(LOGDEBUG, "{}::{} - HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      if ((hints.profile == AV_PROFILE_HEVC_MAIN_10) && !aml_support_hevc_10bit())
      {
        CLog::Log(LOGDEBUG, "{}::{} - HEVC 10-bit hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-h265";
      if (m_hints.stereo_mode == "block_lr")
        m_hevcMvPairDoubleWrite =
            aml_hevc_mv_pair_double_write(m_hints, aml_display_support_3d());
      m_bitstream = new CBitstreamConverter();
      m_bitstream->SetKeepHevcLayers(m_hevcMvPairDoubleWrite != 0);
      m_bitstream->Open(m_hints.codec, m_hints.extradata.GetData(), m_hints.extradata.GetSize(), true);
      if (!m_bitstream->NeedConvert())
        m_bitstream->ResetStartDecode();

      // length-prefix size from the original hvcC, read before the extradata
      // below becomes Annex-B. Stays 0 for Annex-B input
      if (m_hints.extradata.GetSize() > 21 && m_hints.extradata.GetData()[0] == 1)
        m_nalLengthSize = (m_hints.extradata.GetData()[21] & 0x3) + 1;

      // check for hevc-hvcC and convert to h265-annex-b
      if (m_hints.extradata && !m_hints.cryptoSession)
      {
        if (aml_support_dolby_vision())
        {
          bool user_dv_disable = OUTPUT::CSettingsMirror::Get().GetBool(
              CSettings::SETTING_COREELEC_AMLOGIC_DV_DISABLE);

          // Dolby Vision L5 active-area (letterbox) mode: Source / Zero / Auto-
          // detect. Applies in both LED modes (the DV core masks bars from the RPU
          // L5 regardless), only for a real DV RPU stream (profile 5/7/8).
          //  - Hard-cropped (non-16:9 coded frame, e.g. 3840x1600): the display
          //    scaler adds bars the source RPU L5 can't describe. Derive them
          //    geometrically and inject them - in Source AND Auto (not Zero).
          //  - 16:9 coded frame + Auto: background luma-scan for baked-in bars.
          if (!user_dv_disable)
          {
            const auto& dvsettings = OUTPUT::CSettingsMirror::Get();
            const int l5mode = dvsettings.GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_L5_MODE);
            m_bitstream->SetDoviL5Mode(l5mode);
            // keep upstream's side-data flag meaningful under our 3-mode setting
            if (l5mode == DOVI_L5_ZERO)
              m_streamMeta.flags.push_back("l5-zeroed");
            m_bitstream->SetDoviL5OsdUnmask(
                dvsettings.GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_L5_OSD_UNMASK));
            const bool realDV = (m_hints.dovi.dv_profile == 5 || m_hints.dovi.dv_profile == 7 ||
                                 m_hints.dovi.dv_profile == 8);
            // Run the RPU processing (L5 / CMv4.0 append) on already-annex-b
            // input (TS/M2TS) too - the hvcC and dual-layer disc paths always
            // process, but the annex-b path used to require the S5-only
            // profile-7 -> 8.1 conversion flag and silently skipped it.
            m_bitstream->SetProcessDoviRpu(realDV);
            const int cw = m_hints.width, ch = m_hints.height;
            const bool preCropped = realDV && cw > 0 && ch > 0 &&
                                    ((cw * 9 / 16 > ch + 40) || (ch * 16 / 9 > cw + 40));
            if (l5mode != 1 /*Zero*/ && preCropped)
            {
              aml_dv_detect_active_area_stop();          // no scan needed
              aml_dv_set_geometric_active_area(cw, ch);  // synchronous geometric offsets
              m_bitstream->SetDoviL5Geometric(true, cw, ch);
            }
            else
            {
              m_bitstream->SetDoviL5Geometric(false, cw, ch);
              if (l5mode == 2 /*Auto*/ && realDV)
                aml_dv_detect_active_area_start();
              else
                aml_dv_detect_active_area_stop();
            }
          }

          if ((m_hints.dovi.dv_profile == 4 || m_hints.dovi.dv_profile == 7) && !user_dv_disable &&
               aml_get_cpufamily_id() == AML_S5)
          {
            CLog::Log(LOGINFO, "{}::{} - HEVC bitstream profile {} will be converted to profile 8.1", __MODULE_NAME__, __FUNCTION__,
              m_hints.dovi.dv_profile);

            m_hints.dovi.dv_profile = 8;
            m_hints.dovi.el_present_flag = false;
            m_bitstream->SetConvertDovi(true);
            m_streamMeta.flags.push_back("converted");
          }

          // Smart CMv4.0 append: push mode + smart-bypass inputs to the
          // bitstream. Re-applied live from AddData when the settings change.
          if (!user_dv_disable)
          {
            m_cmv40Configured = true;
            ApplyCmv40Settings();
          }
        }
      }

      // make sure we do not leak the existing m_hints.extradata
      m_hints.extradata = {};
      m_hints.extradata = FFmpegExtraData(m_bitstream->GetExtraSize());
      memcpy(m_hints.extradata.GetData(), m_bitstream->GetExtraData(), m_hints.extradata.GetSize());

      if (m_hevcMvPairDoubleWrite)
      {
        m_hevcBaseExtraData = FFmpegExtraData(hints.extradata.GetData(), hints.extradata.GetSize());
        m_mvRewriter = std::make_unique<CHevcMultiviewRewriter>();
        if (m_mvRewriter->Open(m_hints.extradata.GetData(), m_hints.extradata.GetSize(),
                               m_mvBuffer))
        {
          m_mvRewriter->ParseHvcC(hints.extradata.GetData(), hints.extradata.GetSize());
          m_hints.extradata = FFmpegExtraData(m_mvBuffer.data(), m_mvBuffer.size());
          CLog::Log(LOGINFO, "{}::{} - MV-HEVC views are packed as frame packing", __MODULE_NAME__,
                    __FUNCTION__);
        }
        else
        {
          CLog::Log(LOGWARNING, "{}::{} - MV-HEVC stream not supported, playing the base view",
                    __MODULE_NAME__, __FUNCTION__);
          PlayHevcBaseView();
        }
      }
      break;
    case AV_CODEC_ID_VVC:
      if (!aml_support_h266())
      {
        CLog::Log(LOGDEBUG, "{}::{} - H266 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-h266";
      m_bitstream = new CBitstreamConverter();
      m_bitstream->Open(m_hints.codec, m_hints.extradata.GetData(), m_hints.extradata.GetSize(), true);
      if (m_hints.extradata.GetSize() == 0)
        m_bitstream->ResetStartDecode();
      break;
    default:
      CLog::Log(LOGDEBUG, "{}: Unknown hints.codec({:d})", __MODULE_NAME__, m_hints.codec);
      goto FAIL;
  }

  m_aspect_ratio = m_hints.aspect;

  m_Codec = std::shared_ptr<CAMLCodec>(new CAMLCodec(m_processInfo));
  m_Codec->SetNonBlocking(m_nonBlocking);
  if (!m_Codec)
  {
    CLog::Log(LOGERROR, "{}: Failed to create Amlogic Codec", __MODULE_NAME__);
    goto FAIL;
  }
  m_Codec->SetHevcMvPair(m_hevcMvPairDoubleWrite,
                         m_mvRewriter ? m_mvRewriter->GetViewPocOffset() : 0);

  // allocate a dummy VideoPicture buffer.
  m_videobuffer.Reset();

  m_videobuffer.iWidth  = m_hints.width;
  m_videobuffer.iHeight = m_hints.height;

  m_videobuffer.iDisplayWidth  = m_videobuffer.iWidth;
  m_videobuffer.iDisplayHeight = m_videobuffer.iHeight;
  if (m_hints.aspect > 0.0 && !m_hints.forced_aspect)
  {
    m_videobuffer.iDisplayWidth  = ((int)lrint(m_videobuffer.iHeight * m_hints.aspect)) & ~3;
    if (m_videobuffer.iDisplayWidth > m_videobuffer.iWidth)
    {
      m_videobuffer.iDisplayWidth  = m_videobuffer.iWidth;
      m_videobuffer.iDisplayHeight = ((int)lrint(m_videobuffer.iWidth / m_hints.aspect)) & ~3;
    }
  }

  m_videobuffer.hdrType = m_hints.hdrType;
  m_videobuffer.color_space = m_hints.colorSpace;
  m_videobuffer.color_primaries = m_hints.colorPrimaries;
  m_videobuffer.color_transfer = m_hints.colorTransferCharacteristic;

  m_processInfo.SetVideoDecoderName(m_pFormatName, true);
  m_processInfo.SetVideoDimensions(m_hints.width, m_hints.height);
  m_processInfo.SetVideoDeintMethod("hardware");
  m_processInfo.SetVideoDAR(m_hints.aspect);

  m_has_keyframe = false;

  if (m_bitstream)
  {
    const CHDRCapabilities caps =
        DISPLAYSTATE::HdrCaps(CServiceBroker::GetWinSystem()->GetDisplayHDRCapabilities());
    const auto& dvsettings = OUTPUT::CSettingsMirror::Get();

    // HDR10+ -> Dolby Vision profile 8.1 conversion. When enabled on a DV display,
    // CBitstreamConverter synthesizes a DV 8.1 RPU from the stream's HDR10+ dynamic
    // metadata. HDR10+ can't be confirmed until the bitstream is parsed, so ARM the
    // converter here for any HDR10-family source (files present as plain hdr10 at
    // open; discs may already be STN-promoted to hdr10plus) and DEFER the DV-8.1
    // hint synthesis / core engage to AddData, once GetIsHdrPlus() is known -- if no
    // HDR10+ is actually found the stream just opens as HDR10 (no false DV).
    m_hdr10plusToDvCandidate = false;
    // phase 5 step 5.E1b (log only)
    const bool candidateShadow = aml_dv_hdr10plus_candidate(
        aml_support_dolby_vision(), aml_display_support_dv(), m_hints.dovi.dv_profile,
        m_hints.hdrType, dvsettings.GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT));
    if (aml_support_dolby_vision() && aml_display_support_dv() &&
        m_hints.dovi.dv_profile == 0 &&
        (m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
         m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS) &&
        dvsettings.GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT))
    {
      m_hdr10plusToDvCandidate = true;
      m_bitstream->SetConvertHdr10Plus(true);
      // Peak-brightness source is hardcoded to HistogramPlus: the percentile-
      // weighted metric is the only one that drives the rich per-scene avg_pq and
      // is the clear best choice, matching pannal/avdvplus. No user selection.
      m_bitstream->SetConvertHdr10PlusPeakBrightnessSource(PeakBrightnessSource::HistogramPlus);
      m_bitstream->SetRemoveHdr10Plus(false);
      m_bitstream->SetRemoveDovi(false);
      CLog::Log(LOGINFO, "{}: HDR10+ -> Dolby Vision profile 8.1 conversion armed "
                         "(peak brightness source histogram-plus) - confirming HDR10+ from bitstream",
                __MODULE_NAME__);
    }
    CLog::Log(LOGINFO, "RESOLVE hdr10+ candidate shadow: {} {}/{}",
              candidateShadow == m_hdr10plusToDvCandidate ? "MATCH" : "DIFF", candidateShadow,
              m_hdr10plusToDvCandidate);

    if (!m_hdr10plusToDvCandidate)
    {
      if (!caps.SupportsHDR10Plus())
      {
        m_bitstream->SetRemoveHdr10Plus(true);
        // the flag waits until the converter proves the stream carries HDR10+
        m_stripHdr10Plus = true;
      }
      // Strip the DoVi RPU only when the DV core will NOT process this stream.
      // When VS10 engages the core on a non-DV display (aml_dv_core_active()), the
      // RPU must survive so the core can reconstruct FEL and tone-map to HDR10/SDR.
      if (caps.SupportsDolbyVision() == DolbyVisionFormat::DOLBYVISION_TYPE_NONE &&
          m_hints.dovi.dv_profile != 5 &&
          !(m_hints.dovi.dv_profile == 20 && m_hints.dovi.dv_bl_signal_compatibility_id == 0) &&
          !aml_dv_core_active())
      {
        m_bitstream->SetRemoveDovi(true);
        if (m_hints.dovi.dv_profile > 0)
          m_streamMeta.flags.push_back("rpu-removed");
      }

      // Non-DV source routed through the VS10 engine (dv_profile == 0): strip
      // HDR10+ dynamic metadata (VS10 consumes only static HDR10) and any stray
      // DoVi RPU so they can't conflict with the forced VS10 conversion. Native DV
      // streams (dv_profile != 0) are untouched.
      if (m_hints.dovi.dv_profile == 0 &&
          aml_dv_get_vs10_pending() != DOLBY_VISION_OUTPUT_MODE_BYPASS)
      {
        // Note: this discards HDR10+ dynamic metadata. It only fires when a VS10
        // per-source mode is set to non-bypass; the shipped defaults are bypass so
        // HDR10+ passes through untouched unless the user opts in.
        CLog::Log(LOGINFO, "{}: VS10 engaged (pending mode {}) on non-DV source - "
                           "stripping HDR10+/DoVi dynamic metadata", __MODULE_NAME__,
                  aml_dv_get_vs10_pending());
        m_bitstream->SetRemoveHdr10Plus(true);
        m_bitstream->SetRemoveDovi(true);
      }
    }
  }

  if (m_hints.contentLightMetadata)
    m_streamMeta.hdrCll = AMLSerializeContentLight(*m_hints.contentLightMetadata);
  if (m_hints.masteringMetadata &&
      (m_hints.masteringMetadata->has_primaries || m_hints.masteringMetadata->has_luminance))
    m_streamMeta.hdrMdcv = AMLSerializeMastering(*m_hints.masteringMetadata);
  // config record and EL presence from hints, not m_hints, which the P7 to P8
  // conversion above has already rewritten
  if (hints.dovi.dv_profile > 0)
    m_streamMeta.doviConfig = AMLSerializeDoviConfig(hints.dovi);
  m_dualLayer = hints.dovi.el_present_flag;
  m_dvMergeLatchOn = aml_presentation_validated();

  m_pendingMeta = m_streamMeta;
  m_lastMeta = std::make_shared<const AMLFrameMetadata>(m_streamMeta);
  m_frameMeta = nullptr;
  m_lastInserted = nullptr;
  m_frameSeq = 0;
  m_seedPending = false;
  m_metaLogOn = aml_test_hook("framemeta_log");
  m_metaInserts = m_metaPrunes = m_metaNoptsSkipped = 0;
  m_metaMaxMap = 0;
  m_metadataToken = CAMLFrameMetadataStore::GetInstance().Register(m_metaLogOn);
  CAMLFrameMetadataStore::GetInstance().SetStreamMeta(m_metadataToken, m_lastMeta);
  // Player Information view: the stream as demuxed (hints, not m_hints).
  m_playerInfoToken = aml_player_info_open(hints, m_pFormatName, m_playerInfoCmv40);

  CLog::Log(LOGINFO, "{}: Opened Amlogic Codec", __MODULE_NAME__);
  return true;
FAIL:
  Close();
  return false;
}

void CDVDVideoCodecAmlogic::Close(void)
{
  CLog::Log(LOGDEBUG, "{}::{}", __MODULE_NAME__, __FUNCTION__);

  aml_player_info_close(m_playerInfoToken);
  m_playerInfoToken = 0;
  m_playerInfoCmv40 = -1;

  // a successor codec may already own the store, so Unregister only clears our own values
  if (m_metadataToken)
  {
    if (m_metaLogOn)
      LogMetadataSummary();
    CAMLFrameMetadataStore::GetInstance().Unregister(m_metadataToken);
    m_metadataToken = 0;
  }

  // Stop any in-flight L5 active-area detection thread.
  aml_dv_detect_active_area_stop();

  // Any BL/EL packets still awaiting a partner are ours to free, through
  // PopPackageFront so m_packagesBytes ends at 0 (Open() calls Close() on a
  // reused codec, and the 64 MB guard counts from it).
  while (!m_packages.empty())
  {
    PopPackageFront();
  }
  m_packagesOverflowLogged = false;
  m_restartDemuxDts = DVD_NOPTS_VALUE;
  m_flushReplayReset = false;
  m_dvMerge = -1;
  m_dvMergeLive = -1;

  m_videoBufferPool = nullptr;

  if (m_Codec)
    m_Codec->CloseDecoder(), m_Codec = nullptr;

  m_videobuffer.iFlags = 0;
  m_dropRanges.clear();

  if (m_mpeg2_sequence)
    delete m_mpeg2_sequence, m_mpeg2_sequence = NULL;
  if (m_h264_sequence)
    delete m_h264_sequence, m_h264_sequence = NULL;

  if (m_bitstream)
    delete m_bitstream, m_bitstream = NULL;

  if (m_bitparser)
    delete m_bitparser, m_bitparser = NULL;

  m_mvRewriter.reset();
  m_mvRewriterFailed = false;
  m_mvStartRejected = false;
  m_hevcMvPairDoubleWrite = 0;

  m_opened = false;
}

void CDVDVideoCodecAmlogic::ApplyCmv40Settings()
{
  if (!m_bitstream)
    return;

  // Snapshot the generation BEFORE reading the values: a change landing between
  // the two reads then just re-applies on the next packet, rather than being
  // swallowed by a generation we never actually consumed.
  m_cmv40SettingsGen = aml_dv_cmv40_settings_generation();

  const auto& settings = OUTPUT::CSettingsMirror::Get();
  int cmv40 = settings.GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_APPEND);
  // Smart is per-frame by design, and a mid-stream CM2.9<->4.0 change rewrites the
  // RPU's block set (L3/L9/L254/L11). On player-led DV output the sink re-acquires
  // Dolby Vision on that change - a visible black frame plus the TV's DV banner,
  // several times a minute. Pin Smart to plain append there; the setting still
  // behaves per-frame for TV-led DV and for VS10 HDR10/SDR output, where the CM
  // version never reaches the wire.
  if (static_cast<DOVICMv40Mode>(cmv40) == CMV40_SMART && aml_dv_lldv_output_active())
  {
    if (!m_cmv40SmartPinnedLogged)
    {
      CLog::Log(LOGINFO, "CDVDVideoCodecAmlogic::{} - CMv4.0 Smart is not available on "
                         "player-led (low-latency) Dolby Vision output - using append "
                         "instead; per-frame switching would re-latch the display",
                __FUNCTION__);
      m_cmv40SmartPinnedLogged = true;
    }
    cmv40 = CMV40_ALWAYS;
  }
  // Strip only reaches a display on TV-led DV output: there the sink parses the
  // RPU, so removing CMv4.0 is what lets a CMv2.9-only set lock on. On
  // player-led or VS10 output the box is the tonemapper and the raw RPU never
  // hits the wire - stripping there would only take the CMv4.0 grade (L8 trims
  // included) away from our own DM for nothing.
  if (static_cast<DOVICMv40Mode>(cmv40) == CMV40_STRIP && !aml_dv_tvled_output_active())
  {
    if (!m_cmv40StripSkippedLogged)
    {
      CLog::Log(LOGINFO, "CDVDVideoCodecAmlogic::{} - CMv4.0 strip-to-CMv2.9 only applies to "
                         "TV-led Dolby Vision output - not stripping",
                __FUNCTION__);
      m_cmv40StripSkippedLogged = true;
    }
    cmv40 = CMV40_NONE;
  }
  if (static_cast<DOVICMv40Mode>(cmv40) == CMV40_AUTO)
    m_bitstream->SetCMv40AutoTrigger(static_cast<DOVICMv40AutoTrigger>(
        settings.GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO_TRIGGER)));
  // Auto's SOURCE trigger compares the display peak to the title's mastering
  // peak, so it needs the same resolved nits Smart does.
  if (static_cast<DOVICMv40Mode>(cmv40) == CMV40_SMART ||
      static_cast<DOVICMv40Mode>(cmv40) == CMV40_AUTO)
  {
    // Display peak nits for the Smart bypass threshold. The same display.maxnits
    // value also drives the VSVDB force-inject (see aml_dv_apply_vsvdb); because
    // that setting live-applies, the Smart threshold has to follow it here or the
    // two silently diverge mid-playback. 0 = auto-read the display's real VSVDB
    // (EDID) max luminance.
    //
    // The auto-read value is used LOCALLY and deliberately NOT written back into
    // the setting. It used to be persisted, which silently turned a Dolby Vision
    // EDID number into a user-looking value that aml_dv_apply_target_overrides
    // then handed to the kernel as the VS10 HDR10 DM tone-mapping target - a peak
    // from the wrong domain (VSVDB describes the player-led DV contract, not what
    // an HDR10 output should be mapped for), applied without the user ever having
    // chosen it, and carried between boxes by a cloned userdata. Keeping the
    // setting at 0 means "no explicit peak": the Smart threshold still auto-
    // detects here, while the DM keeps its own built-in target unless the user
    // deliberately enters a value.
    int nits = settings.GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_MAXNITS);
    if (nits <= 0)
      nits = GetDisplayVsvdbMaxNits();
    // set the bypass inputs BEFORE the mode (SetAppendCMv40 resets the sentinels)
    m_bitstream->SetSmartBypassDisplayNits(nits);
    m_bitstream->SetSmartBypassThresholdPct(
        settings.GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_SMART_THRESHOLD));
  }
  m_bitstream->SetAppendCMv40(static_cast<DOVICMv40Mode>(cmv40));
  m_playerInfoCmv40 = cmv40;
  aml_player_info_set_cmv40(m_playerInfoToken, cmv40);
}

bool CDVDVideoCodecAmlogic::AddData(const DemuxPacket &packet)
{
  // Handle Input, add demuxer packet to input queue, we must accept it or
  // it will be discarded as VideoPlayerVideo has no concept of "try again".

  // a stream worker's decoder still writing a unit it took in part refuses the
  // next one before any of its side effects (HDR10+ checkin, pairing)
  if (m_nonBlocking && m_Codec && m_Codec->InputBlocked())
    return false;

  PublishPairing();
  if (PRESENTATION::StallDiagLine())
    GRAPHICSTICK::GTLogFC(
        LOGDEBUG, LOGREALPLAYER,
        "STALLDIAG decoder in: {} dts {:.3f} pts {:.3f} | pairing {} queued, head "
        "{} dts {:.3f} | decoder in {:.3f} out {:.3f}",
        packet.isELPackage ? "EL" : (m_dualLayer ? "BL" : "AU"), packet.dts / DVD_TIME_BASE,
        packet.pts / DVD_TIME_BASE, m_packages.size(),
        m_packages.empty() ? "-" : (std::get<2>(m_packages.front()) ? "EL" : "BL"),
        m_packages.empty() ? 0.0 : std::get<3>(m_packages.front()) / DVD_TIME_BASE,
        PRESENTATION::StallDiag().decoderInPts.load() / DVD_TIME_BASE,
        PRESENTATION::StallDiag().decoderOutPts.load() / DVD_TIME_BASE);

  // Latch on arrival, once per JUMP rather than once per delivery. The
  // transport re-delivers the identical packet - on every AddData retry
  // (measured ~12x per access unit while the decoder buffer sits at 93-97%) and
  // on the 30-packet VC_FLUSHED/VC_REOPEN replay - so acting on a flag would
  // re-flush the decoder on each one. Comparing against the highest sequence
  // seen makes the jump, not the delivery, the thing acted on. Latching here
  // rather than at the feed also lets it survive the BL/EL pairing wait, since
  // the stamp rides the base layer and the merged access unit is only fed once
  // its enhancement layer lands.
  // Seed from the first packet seen. CVideoPlayer's counter is never reset, so a
  // codec created mid-title starts at 0 and would read the first packet's live
  // sequence number as a restart that already happened.
  if (!m_timelineRestartSeqSeeded)
  {
    m_timelineRestartSeqSeeded = true;
    m_lastTimelineRestartSeq = packet.timelineRestartSeq;
  }
  else if (packet.timelineRestartSeq > m_lastTimelineRestartSeq)
  {
    m_lastTimelineRestartSeq = packet.timelineRestartSeq;
    m_pendingTimelineRestart = true;
    CLog::Log(LOGINFO, "{}::{} - timeline restart #{} reached the decoder",
              __MODULE_NAME__, __FUNCTION__, packet.timelineRestartSeq);

    // Drop any OUTGOING clip packet still waiting for a partner. The pairing
    // key is the demuxer's dts, which is monotonic within a clip but restarts
    // backwards here - that restart is the entire reason the player carries
    // m_offset_pts. A straggler from the clip that just ended would therefore
    // compare as ~59s in the future (M3GAN 2.0 00801.mpls) for as long as it
    // sat at the head of the queue, and the "queued is ahead, so drop the
    // incoming packet" branch below would discard EVERY packet of the opposite
    // layer until playback caught back up to it. This is the one moment we can
    // still tell the two clips apart, so resolve it here.
    //
    // The margin has to be the RESTART's size, not the pairing tolerance. The
    // enhancement layer runs AHEAD of the base layer in arrival order - up to 21
    // packets at this very seam - so a clip's early EL, the one that legitimately
    // precedes its first BL, also has a demux dts greater than the restart
    // packet's. Against a quarter-frame tolerance every one of those would be
    // dropped, which is the incoming keyframe's own partner and exactly the
    // blind-pairing corruption this is meant to prevent. CheckContinuity only
    // calls a backward jump a restart when it exceeds 1000ms (VideoPlayer.cpp,
    // "resync backward"), so a straggler from the outgoing clip is at least that
    // far ahead and anything nearer belongs to the incoming clip and is kept.
    const double restartDts =
        packet.demuxDts != DVD_NOPTS_VALUE ? packet.demuxDts : packet.dts;
    m_restartDemuxDts = restartDts;
    while (restartDts != DVD_NOPTS_VALUE && !m_packages.empty())
    {
      const double queuedDts = std::get<5>(m_packages.front());
      if (queuedDts == DVD_NOPTS_VALUE || queuedDts <= restartDts + DVD_MSEC_TO_TIME(1000))
        break;
      GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO,
                "CDVDVideoCodecAmlogic::{}: timeline restart - dropping outgoing clip's {} "
                "package with demux dts: {:.3f} (incoming demux dts: {:.3f})",
                __FUNCTION__, std::get<2>(m_packages.front()) ? "EL" : "BL",
                queuedDts / DVD_TIME_BASE, restartDts / DVD_TIME_BASE);
      PopPackageFront();
    }
  }

  uint8_t *pData(packet.pData);
  uint32_t iSize(packet.iSize);
  bool doviIsFEL = false;
  bool IsHdr10Plus = false;
  int data_added = false;
  bool dual_layer_converted = false;

  // Timestamps of the merged access unit. Always the BASE LAYER's: only the BL
  // passes through CheckContinuity, so at a timeline restart the EL still
  // carries the correction that was current when it was read - measured 60s
  // stale at a seam, which put the incoming keyframe that far behind the clock
  // and starved the renderer for five seconds. Taking the layer the player
  // actually corrected keeps the merged unit on the player's timeline, NOPTS
  // included when that is what the player decided.
  double mergedDts = packet.dts;
  double mergedPts = packet.pts;

  if (pData)
  {
    // named by how the EL arrives; a track pair can open with solo packets, so
    // dt-dl may correct an early st-dl
    if (m_dualLayer && m_streamMeta.structure != "dt-dl")
    {
      m_streamMeta.structure = packet.isDualStream ? "dt-dl" : "st-dl";
      m_pendingMeta.structure = m_streamMeta.structure;
    }

    // latch from the original demuxer payload, before Convert() can strip or
    // rewrite it. Dual-track streams are latched from the base layer at pair
    // completion: the EL carries its own static SEIs with different values
    if (!packet.isDualStream && m_hints.hdrType != StreamHdrType::HDR_TYPE_NONE)
    {
      switch(m_hints.codec)
      {
        case AV_CODEC_ID_HEVC:
          AMLLatchHevcDoviRpu(pData, iSize, m_nalLengthSize, m_pendingMeta);
          AMLLatchHevcSei(pData, iSize, m_nalLengthSize, m_pendingMeta);
          // the statics repeat rarely, so they persist where a skip cannot drop them
          if (!m_pendingMeta.hdrMdcv.empty())
            m_streamMeta.hdrMdcv = m_pendingMeta.hdrMdcv;
          if (!m_pendingMeta.hdrCll.empty())
            m_streamMeta.hdrCll = m_pendingMeta.hdrCll;
          break;
        case AV_CODEC_ID_AV1:
          AMLLatchAv1Metadata(pData, iSize, m_pendingMeta);
          break;
        default:
          break;
      }
    }

    if (m_bitstream)
    {
      // Push the latest detected L5 active-area offsets to the bitstream; the
      // background detector may finish a few seconds into playback. Only DOVI_L5_
      // DETECT mode consumes them (cheap atomic reads otherwise).
      {
        uint16_t l5t, l5b, l5l, l5r;
        const bool l5valid = aml_dv_detect_active_area_get(l5t, l5b, l5l, l5r);
        m_bitstream->SetDoviL5DetectedOffsets(l5valid, l5t, l5b, l5l, l5r);
        // osdst: refresh overlay (OSD/subtitle) visibility for the L5 un-mask.
        m_bitstream->SetDoviL5OverlayVisible(aml_dv_l5_overlay_visible());
      }

      // CMv4.0 append settings changed while this stream is decoding: re-push
      // them so the mode / Smart threshold / display peak take effect now
      // instead of at the next stream open. Gated on the generation counter
      // because re-pushing the mode resets the per-decision logging sentinels.
      if (m_cmv40Configured && aml_dv_cmv40_settings_generation() != m_cmv40SettingsGen)
      {
        CLog::Log(LOGINFO, "CDVDVideoCodecAmlogic::{} - CMv4.0 append settings changed - "
                           "re-applying to the live stream", __FUNCTION__);
        ApplyCmv40Settings();
      }

      // Merge BL+EL whenever the DV core will actually run -- including the VS10
      // path on a non-DV display, so profile 7 FEL titles are reconstructed
      // (BL+EL+RPU) and tone-mapped by VS10 rather than played base-layer-only.
      // Once the decoder is open, the decoder's own answer: CAMLCodec::OpenDecoder
      // decided there whether it takes the EL (dv_enable), and a display caps or
      // VS10-pending change mid-title must not split the stream between the merge
      // and a base decoder opened the other way.
      bool dvMerge = false;
      if (packet.isDualStream)
      {
        const bool live = aml_dv_core_active();
        dvMerge = live;
        if (m_dvMergeLatchOn && m_dvMerge >= 0)
        {
          dvMerge = m_dvMerge == 1;
          if (m_dvMergeLive != static_cast<int>(live))
          {
            // the first read after the open is logged only when it disagrees
            if (m_dvMergeLive >= 0 || live != dvMerge)
              GRAPHICSTICK::GTLogF(LOGINFO,
                                   "DVMERGE kept {} for this decoder open: the DV core read "
                                   "now says {}",
                                   dvMerge ? "on" : "off", live ? "on" : "off");
            m_dvMergeLive = live;
          }
        }
      }
      if (dvMerge)
      {
        GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: {} package with dts: {:.3f}, pts: {:.3f} and size {} arrived, list {} empty", __FUNCTION__,
          packet.isELPackage ? "EL" : "BL", packet.dts/DVD_TIME_BASE, packet.pts/DVD_TIME_BASE, iSize, m_packages.empty() ? "is" : "is not");

        // Pair BL and EL strictly by the DEMUXER's dts: both layers of a frame
        // carry the same one. Never compare packet.dts here - that is the
        // player's timeline, and the two layers do not share it. CheckContinuity
        // blanks the base layer's timestamps while a discontinuity is
        // unconfirmed and then shifts it by the new correction, but the
        // enhancement layer never enters CheckContinuity at all (ProcessPacket
        // routes it straight to the video player). At a seamless playitem
        // boundary that left every EL read inside the ~136ms confirmation window
        // stamped on the OUTGOING clip's timeline while the BL had already moved
        // to the incoming one, so the two layers of the same frame compared ~59s
        // apart and 20 consecutive BL frames were dropped to burn through the
        // stale EL queue - a 0.8s hole in the video at every branch.
        //
        // A packet whose partner never arrives (windowed playitem entries and
        // seeks legitimately deliver an EL access unit ahead of the first BL,
        // and can orphan packets of either layer) must be dropped, not paired
        // with a neighbour - one blind mispair shifts the merge phase for the
        // rest of the session.
        // Fall back to the player dts only for a packet that never passed
        // through CVideoPlayer::ReadPacket and so carries no demuxDts; every
        // packet on the disc/file path does.
        const double pairDts =
            packet.demuxDts != DVD_NOPTS_VALUE ? packet.demuxDts : packet.dts;

        while (!dual_layer_converted && !m_packages.empty())
        {
          // convert bl and el package to single package
          DLDemuxPacket dual_layer_packet = m_packages.front();
          uint8_t *pDataBackup = std::get<0>(dual_layer_packet);
          uint32_t iSizeBackup = std::get<1>(dual_layer_packet);
          bool isELPackageBackup = std::get<2>(dual_layer_packet);
          double dtsBackup = std::get<3>(dual_layer_packet);
          double ptsBackup = std::get<4>(dual_layer_packet);
          double demuxDtsBackup = std::get<5>(dual_layer_packet);

          if (isELPackageBackup == packet.isELPackage)
            break; // same layer: queue behind it, keep arrival order

          const bool dtsKnown =
              demuxDtsBackup != DVD_NOPTS_VALUE && pairDts != DVD_NOPTS_VALUE;
          // Seconds apart across a timeline restart, one of the two belongs to
          // the clip that ended: the one farther from the restart. An outgoing
          // enhancement layer delivered after the restart otherwise reads as
          // the newest packet and the incoming base layers queued before it -
          // the incoming keyframe first - are dropped as unpaired (M3GAN 2.0
          // 00801 playitem 26: keyframe lost, decoder reset, 2.47 s frozen).
          if (dtsKnown && m_restartDemuxDts != DVD_NOPTS_VALUE &&
              std::abs(demuxDtsBackup - pairDts) > DL_STALE_QUEUE_LEAD &&
              std::min(std::abs(pairDts - m_restartDemuxDts),
                       std::abs(demuxDtsBackup - m_restartDemuxDts)) < 3.0 * DVD_TIME_BASE &&
              std::abs(pairDts - m_restartDemuxDts) > std::abs(demuxDtsBackup - m_restartDemuxDts))
          {
            CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::{}: dropping incoming {} package with demux "
                                "dts: {:.3f} - the clip before the timeline restart at {:.3f}",
                      __FUNCTION__, packet.isELPackage ? "EL" : "BL", pairDts / DVD_TIME_BASE,
                      m_restartDemuxDts / DVD_TIME_BASE);
            return true;
          }
          if (dtsKnown && demuxDtsBackup < pairDts - DL_PAIR_DTS_TOLERANCE)
          {
            GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: dropping unpaired {} package with demux dts: {:.3f} (incoming {} demux dts: {:.3f})", __FUNCTION__,
              isELPackageBackup ? "EL" : "BL", demuxDtsBackup/DVD_TIME_BASE,
              packet.isELPackage ? "EL" : "BL", pairDts/DVD_TIME_BASE);
            PopPackageFront();
            continue;
          }
          if (dtsKnown && demuxDtsBackup > pairDts + DL_PAIR_DTS_TOLERANCE)
          {
            // Seconds ahead is not a pairing wait, it is the clip that ended.
            // The restart purge cannot catch all of these on its own: it runs
            // when the stamped base-layer packet arrives, and an outgoing
            // enhancement layer can still be delivered AFTER that. Measured on
            // M3GAN 2.0 00801.mpls - purge drops outgoing BL 659.893, then EL
            // 659.893 arrives one packet later, parks at the head of the queue
            // and blocks every incoming BL from then on: 5753 base-layer frames
            // discarded and video never recovers. Evict here too, where any
            // straggler must eventually present itself.
            if (demuxDtsBackup > pairDts + DL_STALE_QUEUE_LEAD)
            {
              GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: dropping stale queued {} package with demux dts: {:.3f} ({:.3f}s ahead of incoming {} - previous clip)", __FUNCTION__,
                isELPackageBackup ? "EL" : "BL", demuxDtsBackup/DVD_TIME_BASE,
                (demuxDtsBackup - pairDts)/DVD_TIME_BASE, packet.isELPackage ? "EL" : "BL");
              PopPackageFront();
              continue;
            }
            GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: dropping unpaired incoming {} package with demux dts: {:.3f} (queued {} demux dts: {:.3f})", __FUNCTION__,
              packet.isELPackage ? "EL" : "BL", pairDts/DVD_TIME_BASE,
              isELPackageBackup ? "EL" : "BL", demuxDtsBackup/DVD_TIME_BASE);
            return true;
          }

          if (!packet.isELPackage)
          {
            GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: found EL package with dts: {:.3f}, pts: {:.3f} and size {} in list", __FUNCTION__,
              packet.dts/DVD_TIME_BASE, packet.pts/DVD_TIME_BASE, iSizeBackup);
            dual_layer_converted = m_bitstream->Convert(pData, iSize, pDataBackup, iSizeBackup);
            if (dual_layer_converted)
            {
              // incoming packet is the BL
              mergedDts = packet.dts;
              mergedPts = packet.pts;
              m_pendingMeta = m_streamMeta;
              AMLLatchHevcDoviRpu(pDataBackup, iSizeBackup, m_nalLengthSize, m_pendingMeta);
              AMLLatchHevcSei(pData, iSize, m_nalLengthSize, m_pendingMeta);
            }
          }
          else
          {
            GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: found BL package with dts: {:.3f}, pts: {:.3f} and size {} in list", __FUNCTION__,
              packet.dts/DVD_TIME_BASE, packet.pts/DVD_TIME_BASE, iSizeBackup);
            dual_layer_converted = m_bitstream->Convert(pDataBackup, iSizeBackup, pData, iSize);
            if (dual_layer_converted)
            {
              // queued packet is the BL
              mergedDts = dtsBackup;
              mergedPts = ptsBackup;
              m_pendingMeta = m_streamMeta;
              AMLLatchHevcDoviRpu(packet.pData, packet.iSize, m_nalLengthSize, m_pendingMeta);
              AMLLatchHevcSei(pDataBackup, iSizeBackup, m_nalLengthSize, m_pendingMeta);
            }
          }
          break;
        }

        if (!dual_layer_converted)
        {
          // Guard against unbounded growth. If pairing stops working at all -
          // a mis-tagged stream, a malformed file - this list otherwise grows
          // until the process is OOM-killed; measured at ~450MB per 33s on a
          // 4K60 title, with zero frames decoded. Drop the OLDEST entries, not
          // the incoming one, so a late partner can still pair. Never feed an
          // unpaired packet to the decoder instead: the single-argument
          // Convert() does not wrap EL NALs as HEVC_NAL_UNSPEC63, so an orphan
          // EL would arrive as native nuh_layer_id=1 slices.
          constexpr size_t maxPackagesBytes = 64 * 1024 * 1024;
          if (m_packagesBytes > maxPackagesBytes)
          {
            if (!m_packagesOverflowLogged)
            {
              CLog::Log(LOGERROR, "{}::{} - BL/EL pairing is not converging ({} packets, {} MB "
                                  "queued) - dropping the oldest. Expect missing video.",
                        __MODULE_NAME__, __FUNCTION__, m_packages.size(),
                        m_packagesBytes / (1024 * 1024));
              m_packagesOverflowLogged = true;
            }
            while (m_packagesBytes > maxPackagesBytes / 2 && !m_packages.empty())
              PopPackageFront();
          }

          // backup package and don't send to decoder yet
          uint8_t *pDataBackup = static_cast<uint8_t*>(KODI::MEMORY::AlignedMalloc(packet.iSize + AV_INPUT_BUFFER_PADDING_SIZE, 16));
          memcpy(pDataBackup, packet.pData, packet.iSize);
          m_packages.push_back(std::make_tuple(pDataBackup, iSize, packet.isELPackage, packet.dts,
                                              packet.pts, pairDts));
          m_packagesBytes += iSize;
          PublishPairing();
          GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: did add {} package with dts: {:.3f}, pts: {:.3f} and size {} in list", __FUNCTION__,
            packet.isELPackage ? "EL" : "BL", packet.dts/DVD_TIME_BASE, packet.pts/DVD_TIME_BASE, packet.iSize);

          return true;
        }
      }
      else if (packet.isDualStream && packet.isELPackage && m_dvMergeLatchOn)
      {
        // no merge: the EL never reaches the base decoder (its own VPS/SPS/PPS
        // and slices are not the base layer's, see the overflow guard above)
        m_pendingMeta = m_streamMeta;
        return true;
      }
      else
      {
        if (!m_bitstream->Convert(pData, iSize))
        {
          m_pendingMeta = m_streamMeta;
          return true;
        }
      }

      if (!m_bitstream->CanStartDecode())
      {
        CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::{}: waiting for keyframe (bitstream)", __FUNCTION__);
        m_pendingMeta = m_streamMeta;
        return true;
      }
      pData = m_bitstream->GetConvertBuffer();
      iSize = m_bitstream->GetConvertSize();
      doviIsFEL = m_bitstream->GetDoviIsFEL();
      // The converter may only recognise a full enhancement layer partway into a
      // title - a decoder opened mid-GOP sees no residual in its first RPU - so
      // the copy CAMLCodec took at OpenDecoder can go stale. Push the change
      // across rather than let the two padding gates disagree.
      if (doviIsFEL != m_felIdrPaddingPushed)
      {
        m_felIdrPaddingPushed = doviIsFEL;
        aml_player_info_set_fel(m_playerInfoToken, doviIsFEL);
        if (m_Codec)
          m_Codec->SetFelIdrPadding(doviIsFEL);
        CLog::Log(LOGINFO,
                  "{}::{} - enhancement layer now reported as {} - tiny-IDR padding gate updated",
                  __MODULE_NAME__, __FUNCTION__, doviIsFEL ? "FEL" : "MEL");
      }
      IsHdr10Plus = m_bitstream->GetIsHdrPlus();
      if (IsHdr10Plus && m_stripHdr10Plus &&
          std::find(m_streamMeta.flags.begin(), m_streamMeta.flags.end(), "hdr10plus-removed") ==
              m_streamMeta.flags.end())
      {
        m_streamMeta.flags.push_back("hdr10plus-removed");
        m_pendingMeta.flags = m_streamMeta.flags;
      }
    }
    else if (!m_has_keyframe && m_bitparser)
    {
      if (!m_bitparser->CanStartDecode(pData, iSize))
      {
        CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::{}: waiting for keyframe (bitparser)", __FUNCTION__);
        m_pendingMeta = m_streamMeta;
        return true;
      }
      else
        m_has_keyframe = true;
    }

    if (m_mvcOffsets)
    {
      m_mvcOffsets->Parse(pData, iSize);
      m_subtitlePlane = packet.subtitlePlane;
    }

    if (m_frameNumRewriter && iSize > 0)
    {
      if (!m_frameNumRewriter->ProcessAnnexB(pData, iSize, m_frameNumBuffer))
        m_frameNumBuffer.assign(pData, pData + iSize);
      else if (m_frameNumBuffer.empty())
      {
        // leading picture after an inserted IDR, drop it
        if (m_mvcOffsets)
          m_mvcOffsets->Commit(m_hints.ptsinvalid ? DVD_NOPTS_VALUE : packet.pts);

        m_pendingMeta = m_streamMeta;
        return true;
      }
      PadMvcUnit(m_frameNumBuffer);
      pData = m_frameNumBuffer.data();
      iSize = static_cast<int>(m_frameNumBuffer.size());
    }

    if (m_mvRewriter)
    {
      if (!m_mvRewriter->ProcessAnnexB(pData, iSize, m_mvBuffer))
      {
        if (!m_opened)
        {
          if (m_mvRewriter->HasUnsupportedLayout() ||
              (m_mvStartRejected && m_mvRewriter->LastAuIsIrap()))
          {
            CLog::Log(LOGWARNING, "CDVDVideoCodecAmlogic::{}: MV-HEVC stream not supported, playing the base view",
                      __FUNCTION__);
            PlayHevcBaseView();
            m_Codec->SetHevcMvPair(0, 0);
            return AddData(packet);
          }
          if (!m_mvStartRejected)
            CLog::Log(LOGWARNING, "CDVDVideoCodecAmlogic::{}: MV-HEVC access unit not supported, waiting for the next keyframe",
                      __FUNCTION__);
          m_mvStartRejected = true;
          m_mvRewriter->ResetState();
          m_pendingMeta = m_streamMeta;
          return true;
        }
        if (!m_mvRewriterFailed)
          CLog::Log(LOGERROR, "CDVDVideoCodecAmlogic::{}: MV-HEVC access unit not supported",
                    __FUNCTION__);
        m_mvRewriterFailed = true;
        m_pendingMeta = m_streamMeta;
        return true;
      }
      if (!m_opened && m_mvStartRejected && !m_mvRewriter->LastAuIsIrap())
      {
        m_mvRewriter->ResetState();
        m_pendingMeta = m_streamMeta;
        return true;
      }
      if (const auto baseLeft = m_mvRewriter->BaseViewIsLeft())
        m_Codec->SetHevcMvPairBaseLeft(*baseLeft);
      pData = m_mvBuffer.data();
      iSize = static_cast<int>(m_mvBuffer.size());
    }

    FrameRateTracking( pData, iSize, packet.dts, packet.pts);

    if (!m_opened)
    {
      if (packet.pts == DVD_NOPTS_VALUE)
        m_hints.ptsinvalid = true;

      m_processInfo.SetDoviIsFEL(doviIsFEL);
      m_processInfo.SetIsHdr10Plus(IsHdr10Plus);
      m_processInfo.SetVideoInterlaced(m_hints.interlaced);

      // HDR10+ -> DV 8.1: the bitstream has now been parsed, so HDR10+ presence is
      // known. If confirmed, present the stream to the DV core as profile 8.1
      // (BL-compatible) so it consumes the RPU the converter injects; if not (plain
      // HDR10), disable the converter and open as HDR10 - a safe fallback with no
      // false DV declaration.
      const bool hdr10plusToDv = m_hdr10plusToDvCandidate && IsHdr10Plus;
      if (m_hdr10plusToDvCandidate)
      {
        // phase 5 step 5.E1b (log only)
        const AmlHdrFirstFrameDecision frameShadow = aml_dv_resolve_first_frame(
            IsHdr10Plus, aml_vs10_by_hdrtype(m_hints.hdrType, m_hints.bitdepth),
            aml_convert_to_dv_by_vs_engine(m_hints.hdrType));
        AmlHdrFirstFrameDecision frameActual;
        if (IsHdr10Plus)
        {
          frameActual.toProfile81 = true;
          m_hints.hdrType = StreamHdrType::HDR_TYPE_DOLBYVISION;
          m_videobuffer.hdrType = m_hints.hdrType;
          m_hints.dovi.dv_version_major = 1;
          m_hints.dovi.dv_version_minor = 0;
          m_hints.dovi.dv_profile = 8;
          m_hints.dovi.dv_level = 6;
          m_hints.dovi.rpu_present_flag = 1;
          m_hints.dovi.el_present_flag = 0;
          m_hints.dovi.bl_present_flag = 1;
          m_hints.dovi.dv_bl_signal_compatibility_id = 1;
          CLog::Log(LOGINFO, "CDVDVideoCodecAmlogic::{}: HDR10+ -> Dolby Vision profile 8.1 conversion engaged", __FUNCTION__);
        }
        else
        {
          m_bitstream->SetConvertHdr10Plus(false);
          // Plain HDR10 (not HDR10+): VideoPlayer deferred the VS10/HDR2DV decision
          // to us (pending cleared, hint left native) so the HDR10+ converter got
          // first refusal. It isn't HDR10+, so honour the user's VS10 HDR10->DV (or
          // legacy HDR2DV) mapping now - re-fake to DV + restore the pending so
          // CAMLCodec::OpenDecoder runs the VS10 conversion, exactly as it would
          // have without the HDR10+ deferral.
          unsigned int vs10Mode = aml_vs10_by_hdrtype(m_hints.hdrType, m_hints.bitdepth);
          if (aml_convert_to_dv_by_vs_engine(m_hints.hdrType) ||
              vs10Mode != DOLBY_VISION_OUTPUT_MODE_BYPASS)
          {
            aml_dv_set_vs10_pending(vs10Mode);
            frameActual.toVs10 = true;
            frameActual.vs10Pending = vs10Mode;
            m_hints.hdrType = StreamHdrType::HDR_TYPE_DOLBYVISION;
            m_videobuffer.hdrType = m_hints.hdrType;
            CLog::Log(LOGINFO, "CDVDVideoCodecAmlogic::{}: no HDR10+ metadata found - opening as HDR10 via VS10 HDR10->DV", __FUNCTION__);
          }
          else
            CLog::Log(LOGINFO, "CDVDVideoCodecAmlogic::{}: HDR10+ conversion armed but no HDR10+ metadata found - opening as HDR10", __FUNCTION__);
        }
        m_hdr10plusToDvCandidate = false;
        CLog::Log(LOGINFO, "RESOLVE hdr first-frame shadow: {} 8.1 {}/{} vs10 {}/{} pending {}/{}",
                  frameShadow.toProfile81 == frameActual.toProfile81 &&
                          frameShadow.toVs10 == frameActual.toVs10 &&
                          frameShadow.vs10Pending == frameActual.vs10Pending
                      ? "MATCH"
                      : "DIFF",
                  frameShadow.toProfile81, frameActual.toProfile81, frameShadow.toVs10,
                  frameActual.toVs10, frameShadow.vs10Pending, frameActual.vs10Pending);
      }

      CLog::Log(LOGINFO, "CDVDVideoCodecAmlogic::{}: Open decoder: fps:{:d}/{:d}", __FUNCTION__, m_hints.fpsrate, m_hints.fpsscale);
      if (m_Codec)
        m_Codec->SetDvSourceNative(!hdr10plusToDv);
      if (m_Codec && !m_Codec->OpenDecoder(m_hints, doviIsFEL, packet.isDualStream))
        CLog::Log(LOGERROR, "CDVDVideoCodecAmlogic::{}: Failed to open Amlogic Codec", __FUNCTION__);
      else if (m_Codec && m_dvMergeLatchOn)
      {
        // the event that settles the merge: from here the EL goes to the
        // decoder exactly when the decoder was opened to take it
        m_dvMerge = m_Codec->DvDecodeEnabled() ? 1 : 0;
        m_dvMergeLive = -1;
        if (packet.isDualStream)
          CLog::Log(LOGINFO, "DVMERGE {} for this decoder open (the opening unit {})",
                    m_dvMerge == 1 ? "on" : "off",
                    dual_layer_converted ? "merged" : "base layer only");
      }
      aml_player_info_started(m_playerInfoToken, doviIsFEL, IsHdr10Plus, hdr10plusToDv,
                              packet.isDualStream, m_hints.dovi.dv_profile);

      m_videoBufferPool = std::shared_ptr<CAMLVideoBufferPool>(new CAMLVideoBufferPool());

      m_opened = true;
    }
  }

  if (packet.pSideData && packet.iSideDataElems > 0)
  {
    const AVPacketSideData* sideData = av_packet_side_data_get(static_cast<AVPacketSideData*>(packet.pSideData),
                                                               packet.iSideDataElems,
                                                               AV_PKT_DATA_DYNAMIC_HDR10_PLUS);

    if (sideData && sideData->size >= sizeof(AVDynamicHDRPlus))
    {
      // mkv block additions arrive parsed since ffmpeg 9, so the raw T.35 the
      // kernel ioctl expects is rebuilt behind the 6 header bytes ffmpeg's
      // serializer leaves out
      uint8_t t35[6 + AV_HDR_PLUS_MAX_PAYLOAD_SIZE] = {0xb5, 0x00, 0x3c, 0x00, 0x01, 0x04};
      uint8_t* payload = t35 + 6;
      size_t payloadSize = sizeof(t35) - 6;
      if (av_dynamic_hdr_plus_to_t35(reinterpret_cast<const AVDynamicHDRPlus*>(sideData->data),
                                   &payload, &payloadSize) >= 0)
      {
        const size_t t35Size = payloadSize + 6;
        AMLLatchHdr10PlusT35(t35, t35Size, m_pendingMeta);
        if (m_Codec->AddHDR10PData(t35, t35Size) < 0)
          CLog::Log(LOGWARNING, "CDVDVideoCodecAmlogic::{}: failed to set hdr10p data with size {}", __FUNCTION__,
            t35Size);
      }
    }
  }
  // No decoder reset when the incoming clip starts on an IRAP - which a seamless
  // Blu-ray branch is authored to do, and which is what resets decoder references.
  // The reset is not free there: the decoder still holds ~2s of the OUTGOING
  // clip's frames, already delivered and still owed to the viewer, so resetting
  // guarantees a freeze of exactly that length. Measured on M3GAN 2.0 00801.mpls
  // (profile-7 FEL) at the first branch: the original GENERAL_RESET, which landed
  // AFTER the incoming keyframe, cost 2.573s / 2.651s of video output.
  //
  // Reset only when the boundary access unit carries no IRAP, which is the
  // narrower gate fe013d3743 prescribed for itself and did not build ("the answer
  // is a narrower gate - reset only when no IRAP was seen at the boundary - not
  // the unconditional reset"). On this disc the condition is false, so the reset
  // does not run; on a disc that really does branch mid-GOP the old behaviour is
  // still there rather than a log line and corrupt video with no recovery path.
  //
  // "Unknown" is not "no IRAP": only the dual-layer conversion classifies the
  // access unit, so an unclassified one must not trigger a reset.
  if (m_pendingTimelineRestart && pData)
  {
    m_pendingTimelineRestart = false;
    bool irapKnown = false;
    const bool sawIrap = m_bitstream ? m_bitstream->GetLastAuIsIrap(irapKnown) : false;
    if (m_bitstream && m_bitstream->GetDoviIsFEL() && irapKnown && !sawIrap)
    {
      CLog::Log(LOGINFO,
                "{}::{} - timeline restart - incoming clip's first access unit carries no IRAP; "
                "resetting the decoder so its references do not survive the branch",
                __MODULE_NAME__, __FUNCTION__);
      m_Codec->Reset();
    }
  }

  data_added = m_Codec->AddData(pData, iSize, mergedDts,
                                m_hints.ptsinvalid ? DVD_NOPTS_VALUE : mergedPts);

  if (data_added)
  {
    PRESENTATION::StallDiag().decoderInPts.store(mergedPts, std::memory_order_relaxed);
    if (!m_hints.ptsinvalid)
      m_decodeOrderPts.Put(mergedPts);
  }
  if (data_added && packet.pData)
  {
    if (m_mvcOffsets)
      m_mvcOffsets->Commit(m_hints.ptsinvalid ? DVD_NOPTS_VALUE : mergedPts);

    // pictures leave the decoder long after their packets, and CAMLCodec clears the flags of
    // each picture it dequeues, so a drop request (an accurate seek's packets before its
    // target, an EDL cut) reaches them through the dts range of the packets added under it
    // (upstream 6cdc04715e)
    const double dropDts = mergedDts != DVD_NOPTS_VALUE ? mergedDts : mergedPts;
    if (dropDts != DVD_NOPTS_VALUE)
    {
      const bool open = !m_dropRanges.empty() && m_dropRanges.back().endDts == DVD_NOPTS_VALUE;
      if (m_codecControlFlags & DVD_CODEC_CTRL_DROP)
      {
        if (!open)
        {
          m_dropRanges.push_back({dropDts, DVD_NOPTS_VALUE});
          CLog::Log(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: drop from dts {:.3f}",
                    __FUNCTION__, dropDts / DVD_TIME_BASE);
        }
      }
      else if (open)
      {
        m_dropRanges.back().endDts = dropDts;
        CLog::Log(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: drop until dts {:.3f}",
                  __FUNCTION__, dropDts / DVD_TIME_BASE);
      }
    }

    m_pendingMeta.Inherit(*m_lastMeta);
    // consecutive frames with equal values share one copy
    if (!(m_pendingMeta == *m_lastMeta))
      m_lastMeta = std::make_shared<const AMLFrameMetadata>(m_pendingMeta);
    // mergedPts, not packet.pts: when the EL completes a dual-layer pair,
    // packet is the EL, whose pts can be NOPTS or far stale while the BL's is
    // the timestamp the decoder was actually given (and the one the picture
    // will come out with).
    if (m_hints.ptsinvalid)
      CAMLFrameMetadataStore::GetInstance().SetStreamMeta(m_metadataToken, m_lastMeta);
    else if (mergedPts != DVD_NOPTS_VALUE)
      m_metadataSequencer.Commit(mergedPts, m_lastMeta);
    else
    {
      // a lone NOPTS packet (a BD seam blanks the BL's timestamps) has no
      // picture to key on; the next committed entry inherits its values
      ++m_metaNoptsSkipped;
      if (m_metaLogOn)
        CLog::Log(LOGINFO, "FRAMEMETA nopts skip dts {:.3f}", mergedDts / DVD_TIME_BASE);
    }
    m_pendingMeta = m_streamMeta;
  }

  // pop package only from list if hardware decoder did accept the data
  if (data_added && dual_layer_converted)
  {
    PopPackageFront();
  }

  return data_added;
}

void CDVDVideoCodecAmlogic::LogMetadataSummary()
{
  CLog::Log(LOGINFO, "FRAMEMETA inserts {} prunes {} max map {} nopts skipped {}", m_metaInserts,
            m_metaPrunes, m_metaMaxMap, m_metaNoptsSkipped);
}

void CDVDVideoCodecAmlogic::PublishPairing()
{
  // ISS27-D2 (log only): the BL/EL pairing state, for the still entry's line
  PRESENTATION::SStallDiag& diag = PRESENTATION::StallDiag();
  diag.pairQueued.store(static_cast<int>(m_packages.size()), std::memory_order_relaxed);
  diag.pairHead.store(m_packages.empty() ? -1 : (std::get<2>(m_packages.front()) ? 1 : 0),
                      std::memory_order_relaxed);
  diag.pairHeadDts.store(m_packages.empty() ? 0.0 : std::get<3>(m_packages.front()),
                         std::memory_order_relaxed);
}

void CDVDVideoCodecAmlogic::PopPackageFront()
{
  if (m_packages.empty())
    return;

  const DLDemuxPacket& pkt = m_packages.front();
  KODI::MEMORY::AlignedFree(std::get<0>(pkt));
  const size_t bytes = std::get<1>(pkt);
  m_packagesBytes -= std::min(m_packagesBytes, bytes);
  m_packages.pop_front();
  PublishPairing();
}

void CDVDVideoCodecAmlogic::Abort()
{
  if (m_Codec)
    m_Codec->Abort();
}

// drop the multiview rewrite and decode only the base view of the stream
void CDVDVideoCodecAmlogic::PlayHevcBaseView()
{
  m_mvRewriter.reset();
  m_hevcMvPairDoubleWrite = 0;
  m_bitstream->Close();
  m_bitstream->SetKeepHevcLayers(false);
  m_bitstream->Open(m_hints.codec, m_hevcBaseExtraData.GetData(), m_hevcBaseExtraData.GetSize(),
                    true);
  if (!m_bitstream->NeedConvert())
    m_bitstream->ResetStartDecode();
  m_hints.extradata = FFmpegExtraData(m_bitstream->GetExtraData(), m_bitstream->GetExtraSize());
}

void CDVDVideoCodecAmlogic::Reset(void)
{
  m_Codec->Reset();

  m_pendingTimelineRestart = false;
  // a seek or a flush leaves the restart's clip behind; the VC_FLUSHED replay re-sends packets
  // of the restart's window and keeps it
  if (!m_flushReplayReset)
    m_restartDemuxDts = DVD_NOPTS_VALUE;
  m_flushReplayReset = false;

  while (!m_packages.empty())
  {
    PopPackageFront();
  }
  m_packagesOverflowLogged = false;

  m_mpeg2_sequence_pts = 0;
  m_has_keyframe = false;
  if (m_mvcOffsets)
    m_mvcOffsets->Reset();
  if (m_frameNumRewriter)
    m_frameNumRewriter->ResetState();
  if (m_mvRewriter)
    m_mvRewriter->ResetState();
  m_metadataSequencer.Reset();
  m_decodeOrderPts.Flush();
  m_pendingMeta = m_streamMeta;
  m_seedPending = true;
  m_dropRanges.clear();
  if (m_bitstream)
  {
    switch(m_hints.codec)
    {
      case AV_CODEC_ID_VVC:
        if (m_hints.extradata.GetSize() > 0)
          break;
        [[fallthrough]];
      case AV_CODEC_ID_H264:
        m_bitstream->ResetStartDecode();
        break;
      case AV_CODEC_ID_HEVC:
        if (!m_bitstream->NeedConvert())
          m_bitstream->ResetStartDecode();
        m_bitstream->RestartEnhancementLayer();
        break;
      default:
        break;
    }
  }
  // NOTE: m_timeoutFlushCount deliberately NOT cleared here - Reset() runs
  // after every VC_FLUSHED, so clearing it would defeat the consecutive-
  // timeout escalation in GetPicture(). It clears on VC_PICTURE and Reopen().
}

void CDVDVideoCodecAmlogic::ResetSegmentState(void)
{
  // Seamless Blu-ray playitem boundary. The metadata sequencer keeps its
  // entries: the outgoing clip's pictures are still to come out and consume
  // theirs, and a real backward jump clears it on the next commit.
  //
  // m_packages is deliberately NOT cleared. Where this message lands relative to
  // the packets depends on the seam: on a held seam it follows the packet that
  // opens the restart, on a glided seam it is posted at the seam event, ahead of
  // the incoming clip's packets and possibly behind the outgoing clip's last
  // frame (the demuxer reads in 6144-byte units). Either way the queue can hold
  // one layer of an access unit - of either clip - waiting for its partner; the
  // layers alternate which arrives first. Clearing here freed that layer (at a
  // held seam, the incoming keyframe) and left the next access unit to pair
  // blind, which is the stall this exists to stop.
  m_pendingMeta = m_streamMeta;
  if (m_metaLogOn)
    CLog::Log(LOGINFO, "FRAMEMETA seam ord {}", m_metadataSequencer.NextOrdinal());

  // The decoder flush is NOT done here. This message cannot be ordered against
  // the keyframe it must not destroy - see the discontinuity test in AddData,
  // which drives the flush from the stream instead.
}

void CDVDVideoCodecAmlogic::Reopen(void)
{
  // A flush-only Reset() cannot recover a wedged decode session: a Dolby
  // Vision dual-layer decoder that stopped delivering frames (e.g. after a
  // mid-menu DV engage on a BD-J disc) keeps starving through any number of
  // codec_reset cycles, because the DV/EL enable sequence only runs on a full
  // decoder open. Close the decoder and clear m_opened so the next AddData()
  // re-opens it from scratch with the usual FEL/dual-stream detection.
  CLog::Log(LOGWARNING, "{}::{} - full decoder reopen to recover a stalled session",
            __MODULE_NAME__, __FUNCTION__);

  if (m_Codec)
    m_Codec->CloseDecoder();
  m_opened = false;
  m_pendingTimelineRestart = false;
  // the replay that follows is still inside the restart's window: m_restartDemuxDts stays
  m_flushReplayReset = false;
  // the next open decides dv_enable again, and the merge with it
  m_dvMerge = -1;
  m_dvMergeLive = -1;

  while (!m_packages.empty())
  {
    PopPackageFront();
  }

  m_mpeg2_sequence_pts = 0;
  m_has_keyframe = false;
  if (m_frameNumRewriter)
    m_frameNumRewriter->ResetState();
  m_metadataSequencer.Reset();
  m_decodeOrderPts.Flush();
  m_pendingMeta = m_streamMeta;
  m_seedPending = true;
  m_dropRanges.clear();
  if (m_bitstream)
  {
    switch(m_hints.codec)
    {
      case AV_CODEC_ID_VVC:
        if (m_hints.extradata.GetSize() > 0)
          break;
        [[fallthrough]];
      case AV_CODEC_ID_H264:
        m_bitstream->ResetStartDecode();
        break;
      case AV_CODEC_ID_HEVC:
        if (!m_bitstream->NeedConvert())
          m_bitstream->ResetStartDecode();
        m_bitstream->RestartEnhancementLayer();
        break;
      default:
        break;
    }
  }

  m_timeoutFlushCount = 0;
}

void CDVDVideoCodecAmlogic::NumberPicture()
{
  CAMLFrameMetadataStore& store = CAMLFrameMetadataStore::GetInstance();
  if (m_seedPending)
  {
    // a Consume miss after a flush holds what is on screen, never a flushed
    // entry decoded before it
    m_seedPending = false;
    m_frameMeta = store.Shown(m_metadataToken);
    m_lastInserted = nullptr;
  }
  ++m_frameSeq;

  const double pts = static_cast<double>(m_Codec->GetOMXPts());
  double key = 0.0;
  uint64_t ordinal = 0;
  const bool hit = m_metadataSequencer.Consume(pts, m_frameMeta, key, ordinal);
  if (m_metaLogOn)
    CLog::Log(LOGINFO, "FRAMEMETA consume pts {:.3f} key {:.3f} ord {} hit {}",
              pts / DVD_TIME_BASE, hit ? key / DVD_TIME_BASE : 0.0,
              hit ? static_cast<int64_t>(ordinal) : -1, hit);

  if (m_hints.ptsinvalid || !m_frameMeta || m_frameMeta == m_lastInserted)
    return;

  store.Insert(m_metadataToken, m_frameSeq, m_frameMeta);
  m_lastInserted = m_frameMeta;
  ++m_metaInserts;
  if (m_metaLogOn)
    CLog::Log(LOGINFO, "FRAMEMETA insert seq {} pts {:.3f}", m_frameSeq, pts / DVD_TIME_BASE);
}

CDVDVideoCodec::VCReturn CDVDVideoCodecAmlogic::GetPicture(VideoPicture* pVideoPicture)
{
  if (!m_Codec)
    return VC_ERROR;

  // a dropped picture is never rendered, and at the end of the stream no next picture releases it
  if (pVideoPicture->videoBuffer && (pVideoPicture->iFlags & DVP_FLAG_DROPPED))
  {
    pVideoPicture->videoBuffer->Release();
    pVideoPicture->videoBuffer = nullptr;
  }

  VCReturn retVal = m_Codec->GetPicture(&m_videobuffer);

  // A starved decoder returns VC_FLUSHED once per decoder-timeout period and
  // the resulting flush-only Reset() may never recover it (see Reopen()).
  // Escalate the second consecutive timeout to a full reopen - but bounded:
  // undecodable content (VC-1/MVC starve class) previously cycled full
  // CloseDecoder/OpenDecoder forever, each cycle rewriting the vfm map,
  // toggling DV enable and blocking the video thread on dv_video_on
  // (review finding A6). After the cap the failure is surfaced as VC_ERROR.
  if (retVal == VC_FLUSHED)
  {
    m_flushReplayReset = true;
    const auto now = std::chrono::steady_clock::now();
    // "consecutive" means within ~3 timeout periods: a stale count parked
    // from before a seek/segment change must not make the first NEW timeout
    // escalate straight to reopen (review finding F10). Derived from the
    // configured decoder timeout - a fixed 15s window silently killed the
    // escalation for decodertimeout >= ~8s (judge finding).
    const auto staleWindow = std::chrono::seconds(
        3 * std::max(1, CServiceBroker::GetSettingsComponent()
                            ->GetAdvancedSettings()
                            ->m_videoDecoderTimeout));
    if (m_lastTimeoutFlush.time_since_epoch().count() != 0 &&
        now - m_lastTimeoutFlush > staleWindow)
      m_timeoutFlushCount = 0;
    m_lastTimeoutFlush = now;

    if (++m_timeoutFlushCount >= 2)
    {
      m_timeoutFlushCount = 0;
      if (++m_reopenCount > 3)
      {
        if (m_reopenCount == 4)
          CLog::Log(LOGERROR,
                    "{}::{} - decoder still starved after {} full reopens - "
                    "giving up on this stream (undecodable content?)",
                    __MODULE_NAME__, __FUNCTION__, m_reopenCount - 1);
        return VC_ERROR;
      }
      CLog::Log(LOGWARNING,
                "{}::{} - consecutive decoder timeout flushes, requesting full reopen ({}/3)",
                __MODULE_NAME__, __FUNCTION__, m_reopenCount);
      return VC_REOPEN;
    }
  }

  if (retVal == VC_PICTURE)
  {
    m_timeoutFlushCount = 0;
    m_reopenCount = 0;
    if (pVideoPicture->videoBuffer)
      pVideoPicture->videoBuffer->Release();
    pVideoPicture->videoBuffer = nullptr;
    pVideoPicture->SetParams(m_videobuffer);
    const bool repairing = m_decodeOrderPts.Repairing();
    pVideoPicture->pts = m_decodeOrderPts.Take(pVideoPicture->pts);
    if (!repairing && m_decodeOrderPts.Repairing())
      CLog::Log(LOGINFO, "CDVDVideoCodecAmlogic::{}: pts are in decode order, sorting them",
                __FUNCTION__);
    pVideoPicture->m_3dSubtitleDepth =
        m_mvcOffsets ? m_mvcOffsets->GetDepth(static_cast<double>(m_Codec->GetOMXPts()),
                                              m_subtitlePlane)
                     : 0;

    if (!m_dropRanges.empty() && pVideoPicture->pts != DVD_NOPTS_VALUE)
    {
      // amlvideo may rebuild the pts from 90 kHz, up to one tick below the packet pts
      constexpr double PTS_90KHZ_TICK = DVD_TIME_BASE / 90000.0;
      const double pts = pVideoPicture->pts + PTS_90KHZ_TICK;
      std::erase_if(m_dropRanges, [pts](const DropRange& range)
                    { return range.endDts != DVD_NOPTS_VALUE && pts >= range.endDts; });
      if (std::ranges::any_of(m_dropRanges,
                              [pts](const DropRange& range) { return pts >= range.startDts; }))
        pVideoPicture->iFlags |= DVP_FLAG_DROPPED;
    }

    NumberPicture();

    pVideoPicture->videoBuffer = m_videoBufferPool->Get();
    static_cast<CAMLVideoBuffer*>(pVideoPicture->videoBuffer)->Set(this, m_Codec,
     m_Codec->GetOMXPts(), m_Codec->GetAmlDuration(), m_Codec->GetBufferIndex(),
     m_Codec->GetSessionGeneration(), m_metadataToken, m_frameSeq, m_metaLogOn);

    size_t mapSize = 0;
    m_metaPrunes += CAMLFrameMetadataStore::GetInstance().Prune(m_metadataToken, mapSize);
    m_metaMaxMap = std::max(m_metaMaxMap, mapSize);
  }

  if (retVal != VC_PICTURE)
    return retVal;

  // check for mpeg2 aspect ratio changes
  if (m_mpeg2_sequence && pVideoPicture->pts >= m_mpeg2_sequence_pts)
    m_aspect_ratio = m_mpeg2_sequence->ratio;

  // check for h264 aspect ratio changes
  if (m_h264_sequence && pVideoPicture->pts >= m_h264_sequence_pts)
    m_aspect_ratio = m_h264_sequence->ratio;

  pVideoPicture->iDisplayWidth  = pVideoPicture->iWidth;
  pVideoPicture->iDisplayHeight = pVideoPicture->iHeight;
  if (m_aspect_ratio > 1.0f && !m_hints.forced_aspect)
  {
    pVideoPicture->iDisplayWidth  = ((int)lrint(pVideoPicture->iHeight * m_aspect_ratio)) & ~3;
    if (pVideoPicture->iDisplayWidth > pVideoPicture->iWidth)
    {
      pVideoPicture->iDisplayWidth  = pVideoPicture->iWidth;
      pVideoPicture->iDisplayHeight = ((int)lrint(pVideoPicture->iWidth / m_aspect_ratio)) & ~3;
    }
  }

  if (retVal == VC_PICTURE)
  {
    PRESENTATION::StallDiag().decoderOutPts.store(pVideoPicture->pts, std::memory_order_relaxed);
    if (PRESENTATION::StallDiagLine())
      GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGREALPLAYER,
                            "STALLDIAG decoder out: pts {:.3f} | decoder in {:.3f}",
                            pVideoPicture->pts / DVD_TIME_BASE,
                            PRESENTATION::StallDiag().decoderInPts.load() / DVD_TIME_BASE);
  }
  return retVal;
}

void CDVDVideoCodecAmlogic::SetCodecControl(int flags)
{
  if (m_codecControlFlags != flags)
  {
    CLog::Log(LOGDEBUG, LOGVIDEO, "{} {:x}->{:x}",  __func__, m_codecControlFlags, flags);
    m_codecControlFlags = flags;

    if (m_Codec)
      m_Codec->SetDrain((flags & DVD_CODEC_CTRL_DRAIN) != 0,
                        (flags & DVD_CODEC_CTRL_DRAIN_EOS) != 0,
                        (flags & DVD_CODEC_CTRL_INPUT_END) != 0);
  }
}

bool CDVDVideoCodecAmlogic::SetNonBlocking(bool on)
{
  m_nonBlocking = on;
  if (m_Codec)
    m_Codec->SetNonBlocking(on);
  return true;
}

std::chrono::microseconds CDVDVideoCodecAmlogic::GetNextPoll(bool paused)
{
  return m_Codec ? m_Codec->GetNextPoll(paused) : std::chrono::milliseconds(40);
}

bool CDVDVideoCodecAmlogic::ServiceInput()
{
  return m_Codec && m_Codec->ServiceInput();
}

void CDVDVideoCodecAmlogic::SetDecoderSideOnV(bool on)
{
  if (m_Codec)
    m_Codec->SetDecoderSideOnV(on);
}

void CDVDVideoCodecAmlogic::ApplyDecoderSideOnV()
{
  if (m_Codec)
    m_Codec->ApplyDecoderSideOnV();
}

int CDVDVideoCodecAmlogic::GetPictureWakeFd()
{
  return m_Codec ? m_Codec->GetPictureWakeFd() : -1;
}

int CDVDVideoCodecAmlogic::GetDataLevel() const
{
  if (m_Codec)
  {
    int data_len, free_len, size;
    return static_cast<int>(m_Codec->GetBufferLevel(0, data_len, free_len, size));
  }

  return 0;
}

bool CDVDVideoCodecAmlogic::SupportsExtention()
{
  return aml_support_h264mvc();
}

void CDVDVideoCodecAmlogic::SetSpeed(int iSpeed)
{

  if (m_Codec)
    m_Codec->SetSpeed(iSpeed);
}

void CDVDVideoCodecAmlogic::FrameRateTracking(uint8_t *pData, int iSize, double dts, double pts)
{
  // mpeg2 handling
  if (m_mpeg2_sequence)
  {
    // probe demux for sequence_header_code NAL and
    // decode aspect ratio and frame rate.
    if (CBitstreamConverter::mpeg2_sequence_header(pData, iSize, m_mpeg2_sequence) &&
       (m_mpeg2_sequence->fps_rate > 0) && (m_mpeg2_sequence->fps_scale > 0))
    {
      if (!m_mpeg2_sequence->fps_scale || !m_mpeg2_sequence->fps_scale)
        return;

      m_mpeg2_sequence_pts = pts;
      if (m_mpeg2_sequence_pts == DVD_NOPTS_VALUE)
        m_mpeg2_sequence_pts = dts;

      // The demuxer's rate wins when it flagged the stream interlaced: an
      // interlaced MPEG-2 sequence header reports the FIELD rate, so adopting
      // it here silently halves the picture rate the decoder is clocked at.
      // This gate was on CODEC_INTERLACED and was lost with that symbol in the
      // 2026-08-10 rebase; re-expressed against upstream's probed flag.
      if (!m_hints.interlaced)
      {
        m_hints.fpsrate = m_mpeg2_sequence->fps_rate;
        m_hints.fpsscale = m_mpeg2_sequence->fps_scale;
      }
      if (m_hints.fpsrate && m_hints.fpsscale)
      {
        m_framerate = static_cast<float>(m_hints.fpsrate) / m_hints.fpsscale;
        m_video_rate = (int)(0.5 + (96000.0 / m_framerate));
      }

      m_hints.width    = m_mpeg2_sequence->width;
      m_hints.height   = m_mpeg2_sequence->height;
      m_hints.aspect   = m_mpeg2_sequence->ratio;

      m_processInfo.SetVideoFps(m_framerate);
      m_processInfo.SetVideoDAR(m_hints.aspect);
    }
    return;
  }

  // h264 aspect ratio handling
  if (m_h264_sequence)
  {
    // probe demux for SPS NAL and decode aspect ratio
    if (CBitstreamConverter::h264_sequence_header(pData, iSize, m_h264_sequence))
    {
      m_h264_sequence_pts = pts;
      if (m_h264_sequence_pts == DVD_NOPTS_VALUE)
          m_h264_sequence_pts = dts;

      CLog::Log(LOGDEBUG, "{}: detected h264 aspect ratio({:f})",
        __MODULE_NAME__, m_h264_sequence->ratio);
      m_hints.width    = m_h264_sequence->width;
      m_hints.height   = m_h264_sequence->height;
      m_hints.aspect   = m_h264_sequence->ratio;
    }
  }
}
