/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDDemuxers/DVDDemux.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/dovi_meta.h>
}
#include "DVDClock.h"

#include <cstdint>
#include <string>

#define CODEC_FORCE_SOFTWARE 0x01
#define CODEC_ALLOW_FALLBACK 0x02

class CDemuxStream;
struct DemuxCryptoSession;

// Static HDR mastering-display / content-light-level metadata, accumulated from
// HEVC SEI. Feeds the HDR10+ -> Dolby Vision profile 8.1 RPU synthesis
// (see utils/HDR10PlusConvert.cpp).
struct HDRStaticMetadataInfo
{
  bool has_mdcv_metadata = false;
  uint32_t max_lum = 0;
  uint32_t min_lum = 0;
  std::string colour_primaries = "";

  bool has_cll_metadata = false;
  uint16_t max_cll = 0;
  uint16_t max_fall = 0;
};

class CDVDStreamInfo
{
public:
  CDVDStreamInfo();
  CDVDStreamInfo(const CDVDStreamInfo &right, bool withextradata = true);
  CDVDStreamInfo(const CDemuxStream &right, bool withextradata = true);

  ~CDVDStreamInfo();

  void Clear(); // clears current information
  bool Equal(const CDVDStreamInfo& right, int compare);
  bool Equal(const CDemuxStream &right, bool withextradata);
  //! the fields Equal(right, compare) finds different, for logging
  std::string Differences(const CDVDStreamInfo& right, int compare) const;

  void Assign(const CDVDStreamInfo &right, bool withextradata);
  void Assign(const CDemuxStream &right, bool withextradata);

  enum
  {
    COMPARE_EXTRADATA = 1,
    COMPARE_ID = 2,
    COMPARE_ALL = 3,
  };

  AVCodecID codec;
  StreamType type;
  int uniqueId;
  int demuxerId = -1;
  int source{STREAM_SOURCE_NONE};
  int flags;
  std::string filename;
  bool dvd;
  int codecOptions;

  // VIDEO
  int fpsscale; // scale of 1001 and a rate of 60000 will result in 59.94 fps
  int fpsrate;
  bool interlaced;
  int height; // height of the stream reported by the demuxer
  int width; // width of the stream reported by the demuxer
  double aspect; // display aspect as reported by demuxer
  bool vfr; // variable framerate
  bool stills; // there may be odd still frames in video
  // the open may re-clock the display for a 1000/1001 rate difference (a content start);
  // not part of Equal()
  bool reclockEligible;
  // Blu-ray: the playlist declares PQ-authored graphics (HDR10/DV video in the
  // STN table), so PG palettes are BT.2020 PQ and drawn as HDR overlays.
  // Stamped by CVideoPlayer from CDVDInputStreamBluray; part of Equal() so a
  // playlist that changes regime reopens the subtitle codec.
  bool pqAuthoredGraphics;
  int level; // encoder level of the stream reported by the decoder. used to qualify hw decoders.
  int profile; // encoder profile of the stream reported by the decoder. used to qualify hw decoders.
  bool ptsinvalid;  // pts cannot be trusted (avi's).
  bool softTelecine; // VC-1 progressive film flagged 3:2 in an interlaced sequence
  bool forced_aspect; // aspect is forced from container
  int orientation; // orientation of the video in degrees counter clockwise
  int bitsperpixel;
  int bitdepth;
  StreamHdrType hdrType;
  AVColorSpace colorSpace;
  AVColorRange colorRange;
  AVColorPrimaries colorPrimaries;
  AVColorTransferCharacteristic colorTransferCharacteristic;
  AVChromaLocation chromaLocation; // not part of Equal(): never forces a decoder reopen
  std::shared_ptr<AVMasteringDisplayMetadata> masteringMetadata;
  std::shared_ptr<AVContentLightMetadata> contentLightMetadata;
  std::string stereo_mode; // stereoscopic 3d mode
  AVDOVIDecoderConfigurationRecord dovi{};
  CDVDClock *pClock;

  // AUDIO
  int channels;
  int samplerate;
  int bitrate;
  int blockalign;
  int bitspersample;
  uint64_t channellayout;

  // SUBTITLE
  int m_3dSubtitlePlane;

  // CODEC EXTRADATA
  FFmpegExtraData extradata; // extra data for codec to use
  unsigned int codec_tag; // extra identifier hints for decoding

  // Crypto initialization Data
  std::shared_ptr<DemuxCryptoSession> cryptoSession;
  std::shared_ptr<ADDON::IAddonProvider> externalInterfaces;

  bool operator==(const CDVDStreamInfo& right) { return Equal(right, COMPARE_ALL); }
  bool operator!=(const CDVDStreamInfo& right) { return !Equal(right, COMPARE_ALL); }

  CDVDStreamInfo& operator=(const CDVDStreamInfo& right)
  {
    if (this != &right)
      Assign(right, true);

    return *this;
  }

  bool operator==(const CDemuxStream& right)
  {
    return Equal(CDVDStreamInfo(right, true), COMPARE_ALL);
  }
  bool operator!=(const CDemuxStream& right)
  {
    return !Equal(CDVDStreamInfo(right, true), COMPARE_ALL);
  }

  CDVDStreamInfo& operator=(const CDemuxStream& right)
  {
    Assign(right, true);
    return *this;
  }
};
