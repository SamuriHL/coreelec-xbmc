/*
 *  Copyright (C) 2005-2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DVDDemuxFFmpeg.h"
#include "windowing/amlogic/SettingsMirror.h"

#include "DVDDemuxUtils.h"
#include "DVDInputStreams/DVDInputStream.h"
#ifdef HAVE_LIBBLURAY
#include "DVDInputStreams/DVDInputStreamBluray.h"
#endif
#include "DVDInputStreams/DVDInputStreamFFmpeg.h"
#include "ServiceBroker.h"
#include "URL.h"
#include "Util.h"
#include "commons/Exception.h"
#include "cores/FFmpeg.h"
#include "cores/MenuType.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h" // for DVD_TIME_BASE
#include "DVDCodecs/DVDCodecUtils.h"
#include "DemuxMVC.h"
#include "filesystem/CurlFile.h"
#include "filesystem/Directory.h"
#include "filesystem/File.h"
#include "libavutil/intreadwrite.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/SystemClock.h"
#include "utils/AMLUtils.h"
#include "utils/BitstreamConverter.h"
#include "utils/FontUtils.h"
#include "utils/LanguageTag.h"
#include "utils/StreamUtils.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/XTimeUtils.h"
#include "utils/log.h"
#include "windowing/amlogic/DisplayState.h"
#include "windowing/amlogic/ThreadRole.h"
#include "windowing/amlogic/WinSystemAmlogic.h"

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <tuple>
#include <utility>
#include <vector>

#ifdef TARGET_POSIX
#include <stdint.h>
#endif

extern "C"
{
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/display.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

using namespace KODI::UTILS;
using namespace std::chrono_literals;

struct StereoModeConversionMap
{
  const char*          name;
  const char*          mode;
};

// we internally use the matroska string representation of stereoscopic modes.
// This struct is a conversion map to convert stereoscopic mode values
// from asf/wmv to the internally used matroska ones
static const struct StereoModeConversionMap WmvToInternalStereoModeMap[] =
{
  { "SideBySideRF",             "right_left" },
  { "SideBySideLF",             "left_right" },
  { "OverUnderRT",              "bottom_top" },
  { "OverUnderLT",              "top_bottom" },
  {}
};

namespace
{
struct Vc1Headers
{
  int film = -1; // sequence header: -1 none, 1 Advanced Profile with INTERLACE and PULLDOWN
  int fcm = -1; // first picture header: -1 none, 0 progressive, 1 frame, 2 field interlace
};

// The headers sit at the start of a VC-1 access unit; FCM is only coded when the
// sequence has INTERLACE set.
Vc1Headers ParseVc1Headers(const uint8_t* data, int size)
{
  Vc1Headers h;
  if (!data)
    return h;
  const int end = std::min(size, 512);
  for (int i = 0; i + 4 < end; ++i)
  {
    if (data[i] || data[i + 1] || data[i + 2] != 1)
      continue;
    const uint8_t code = data[i + 3];
    const uint8_t* p = data + i + 4;
    const int left = end - i - 4;
    if (code == 0x0F)
    {
      uint64_t bits = 0;
      int n = 0;
      int zeros = 0;
      for (int j = 0; j < left && n < 6; ++j)
      {
        if (zeros >= 2 && p[j] == 3)
        {
          zeros = 0;
          continue;
        }
        zeros = p[j] ? 0 : zeros + 1;
        bits = (bits << 8) | p[j];
        ++n;
      }
      if (n == 6)
      {
        // PROFILE(2) LEVEL(3) COLORDIFF(2) FRMRTQ(3) BITRTQ(5) POSTPROC(1)
        // MAX_CODED_WIDTH(12) MAX_CODED_HEIGHT(12) PULLDOWN(1) INTERLACE(1)
        const bool advanced = ((bits >> 46) & 3) == 3;
        const bool pulldown = (bits >> 7) & 1;
        const bool interlace = (bits >> 6) & 1;
        h.film = advanced && pulldown && interlace ? 1 : 0;
      }
    }
    else if (code == 0x0D && left > 0)
    {
      h.fcm = !(p[0] & 0x80) ? 0 : !(p[0] & 0x40) ? 1 : 2;
      break;
    }
    i += 3;
  }
  return h;
}

const std::vector<std::string> font_mimetypes = {"application/x-truetype-font",
                                                 "application/vnd.ms-opentype",
                                                 "application/x-font-ttf",
                                                 "application/x-font", // probably incorrect
                                                 "application/font-sfnt",
                                                 "font/collection",
                                                 "font/otf",
                                                 "font/sfnt",
                                                 "font/ttf"};

bool AttachmentIsFont(const AVDictionaryEntry* dict)
{
  if (dict)
  {
    const std::string mimeType = dict->value;
    return std::find_if(font_mimetypes.begin(), font_mimetypes.end(),
                        [&mimeType](const std::string& str) { return str == mimeType; }) !=
           font_mimetypes.end();
  }
  return false;
}
} // namespace

std::string CDemuxStreamAudioFFmpeg::GetStreamName()
{
  if (!m_stream)
    return "";
  if (!m_description.empty())
    return m_description;
  else
    return CDemuxStream::GetStreamName();
}

std::string CDemuxStreamSubtitleFFmpeg::GetStreamName()
{
  if (!m_stream)
    return "";
  if (!m_description.empty())
    return m_description;
  else
    return CDemuxStream::GetStreamName();
}

std::string CDemuxStreamVideoFFmpeg::GetStreamName()
{
  if (!m_stream)
    return "";
  if (!m_description.empty())
    return m_description;
  else
    return CDemuxStream::GetStreamName();
}

CDemuxParserFFmpeg::~CDemuxParserFFmpeg()
{
  if (m_codecCtx)
    avcodec_free_context(&m_codecCtx);
  if (m_parserCtx)
  {
    av_parser_close(m_parserCtx);
    m_parserCtx = nullptr;
  }
}

static int interrupt_cb(void* ctx)
{
  CDVDDemuxFFmpeg* demuxer = static_cast<CDVDDemuxFFmpeg*>(ctx);
  if (demuxer && demuxer->Aborted())
    return 1;
  return 0;
}


////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////
/*
static int dvd_file_open(URLContext* h, const char* filename, int flags)
{
  return -1;
}
*/

static int dvd_file_read(void* h, uint8_t* buf, int size)
{
  if (interrupt_cb(h))
    return AVERROR_EXIT;

  CDVDDemuxFFmpeg* demuxer = static_cast<CDVDDemuxFFmpeg*>(h);

  // Once the source has been judged broken, report EOF so ffmpeg and the player
  // unwind normally rather than being fed more of it.
  if (demuxer->m_brokenFileDetected)
    return AVERROR_EOF;

  std::shared_ptr<CDVDInputStream> pInputStream = demuxer->m_pInput;
  // the AVIO is not seekable: its pos counts the bytes read, the domain of AVPacket.pos
  const int64_t ioPos = demuxer->ReadIoPos();
  // ISS27-D3: during the packet read, the time the source holds this read does not count
  const bool hold = demuxer->m_timeoutHeldInSource;
  const std::chrono::milliseconds left = hold ? demuxer->ReadTimeoutLeft() : 0ms;
  const auto readStart = std::chrono::steady_clock::now();
  int len = pInputStream->Read(buf, size);
  if (hold)
    demuxer->HoldTimeoutForSourceRead(
        left, std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - readStart)
                  .count());
  if (len == 0)
    return AVERROR_EOF;
  if (len > 0)
  {
    demuxer->m_sourceReadBytes += len;
    demuxer->NoteReadAnchor(ioPos);
  }
  return len;
}

int64_t CDVDDemuxFFmpeg::ReadIoPos() const
{
  return m_ioContext ? m_ioContext->pos : -1;
}

void CDVDDemuxFFmpeg::NoteReadAnchor(int64_t ioPos)
{
  int64_t bytePos = -1;
  uint32_t gen = 0;
  if (ioPos < 0 || !m_pInput->GetLastReadAnchor(bytePos, gen))
    return;
  if (!m_readAnchors.empty() && m_readAnchors.back().gen == gen &&
      m_readAnchors.back().ioPos - m_readAnchors.back().bytePos == ioPos - bytePos)
    return;
  m_readAnchors.push_back({ioPos, bytePos, gen});
  // far more than the packets ffmpeg can hold back between reads
  while (m_readAnchors.size() > 64)
    m_readAnchors.pop_front();
}

bool CDVDDemuxFFmpeg::TitleBytePos(int64_t ioPos, int64_t& pos, uint32_t& gen) const
{
  if (ioPos < 0)
    return false;
  for (auto it = m_readAnchors.rbegin(); it != m_readAnchors.rend(); ++it)
  {
    if (it->ioPos <= ioPos)
    {
      pos = ioPos - it->ioPos + it->bytePos;
      gen = it->gen;
      return true;
    }
  }
  return false;
}

bool CDVDDemuxFFmpeg::ParserReturnsLate(const AVStream* st)
{
  // parsers that find a frame's end only at the next frame's start, so the frame they return
  // while reading a PES is the one before it (D5); the others (TrueHD's, LPCM, PGS: none)
  // return the PES's own frame
  if (!st || !av_stream_get_parser(st))
    return false;
  switch (st->codecpar->codec_id)
  {
    case AV_CODEC_ID_HEVC:
    case AV_CODEC_ID_H264:
    case AV_CODEC_ID_H264_MVC:
    case AV_CODEC_ID_MPEG1VIDEO:
    case AV_CODEC_ID_VC1:
    case AV_CODEC_ID_MPEG2VIDEO:
    case AV_CODEC_ID_AC3:
    case AV_CODEC_ID_EAC3:
    case AV_CODEC_ID_DTS:
      return true;
    default:
      return false;
  }
}

bool CDVDDemuxFFmpeg::CutByGlidedSeam(int64_t startIoPos, const CorruptPes& pes) const
{
  int64_t start;
  uint32_t gen;
  // unplaceable: judged corrupt, as before D5
  if (pes.end < 0 || !TitleBytePos(startIoPos, start, gen) || gen != pes.gen)
    return false;
  return m_pInput->GlidedSeamWithin(start, pes.end, gen);
}

void CDVDDemuxFFmpeg::MarkBroken()
{
  m_brokenFileDetected = true;
}
/*
static int dvd_file_write(URLContext* h, uint8_t* buf, int size)
{
  return -1;
}
*/
static int64_t dvd_file_seek(void* h, int64_t pos, int whence)
{
  if (interrupt_cb(h))
    return AVERROR_EXIT;

  CDVDDemuxFFmpeg* demuxer = static_cast<CDVDDemuxFFmpeg*>(h);
  std::shared_ptr<CDVDInputStream> pInputStream = demuxer->m_pInput;
  if (whence == AVSEEK_SIZE)
    return pInputStream->GetLength();
  // ISS27-D3: a seek inside the packet read (a demuxer's resync) is the source's time, as a read
  const bool hold = demuxer->m_timeoutHeldInSource;
  const std::chrono::milliseconds left = hold ? demuxer->ReadTimeoutLeft() : 0ms;
  const auto seekStart = std::chrono::steady_clock::now();
  const int64_t ret = pInputStream->Seek(pos, whence & ~AVSEEK_FORCE);
  if (hold)
    demuxer->HoldTimeoutForSourceRead(
        left, std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - seekStart)
                  .count());
  return ret;
}

////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////

CDVDDemuxFFmpeg::CDVDDemuxFFmpeg() : CDVDDemux()
{
  m_pFormatContext = NULL;
  m_ioContext = NULL;
  m_currentPts = DVD_NOPTS_VALUE;
  m_bMatroska = false;
  m_bAVI = false;
  m_bSup = false;
  m_pSSIF = nullptr;
  m_speed = DVD_PLAYSPEED_NORMAL;
  m_program = UINT_MAX;
  m_pkt.result = -1;
  memset(&m_pkt.pkt, 0, sizeof(AVPacket));
  m_streaminfo = true; /* set to true if we want to look for streams before playback */
  m_checkTransportStream = false;
  m_dtsAtDisplayTime = DVD_NOPTS_VALUE;
}

CDVDDemuxFFmpeg::~CDVDDemuxFFmpeg()
{
  Dispose();
  ff_flush_avutil_log_buffers();
}

std::chrono::milliseconds CDVDDemuxFFmpeg::ReadTimeoutLeft() const
{
  return m_timeout.GetTimeLeft();
}

void CDVDDemuxFFmpeg::HoldTimeoutForSourceRead(std::chrono::milliseconds left, int64_t heldMs)
{
  // the time left before the source's read: the demuxer's own work is all the timeout bounds
  m_timeout.Set(left);
  if (heldMs >= 1000)
    CLog::Log(LOGINFO,
              "CDVDDemuxFFmpeg::Read - a source read or seek took {} ms; the packet read's "
              "timeout keeps its {} ms left (ISS27-D3)",
              heldMs, left.count());
}

bool CDVDDemuxFFmpeg::Aborted()
{
  if (m_abortRequested.load(std::memory_order_relaxed))
    return true;

  if (m_timeout.IsTimePast())
    return true;

  return m_pInput && m_pInput->Aborted();
}

bool CDVDDemuxFFmpeg::IsStreaming() const
{
  if (m_pInput && m_pInput->IsStreaming())
    return true;

  if (m_pFormatContext && m_pFormatContext->iformat)
  {
    auto names = StringUtils::Split(m_pFormatContext->iformat->name, ",");
    return std::ranges::any_of(names,
                               [](const std::string& name)
                               {
                                 return name == "hls" || name == "applehttp" || name == "dash" ||
                                        name == "rtsp" || name == "live_flv";
                               });
  }

  return false;
}

bool CDVDDemuxFFmpeg::Open(const std::shared_ptr<CDVDInputStream>& pInput, bool streaminfo, bool fileinfo)
{
  const AVInputFormat* iformat = nullptr;
  std::string strFile;
  m_streaminfo = streaminfo;
  m_currentPts = DVD_NOPTS_VALUE;
  m_speed = DVD_PLAYSPEED_NORMAL;
  m_program = UINT_MAX;
  m_seekToKeyFrame = false;
  // Reset() is Dispose() + Open() on the SAME object, so these must be cleared
  // here and not only in the constructor. A stale m_dv_dual_stream makes the
  // next non-DV title fall into the discard branch in AddStream and lose its
  // only video stream - playback with no video at all.
  m_dv_dual_stream = false;
  m_dv_preferred_video_stream = -1;

  const AVIOInterruptCB int_cb = { interrupt_cb, this };

  if (!pInput)
    return false;

  m_pInput = pInput;
  m_pesBackstop = !XFILE::CFile::Exists("special://profile/pesbackstop_off");
  if (!m_pesBackstop)
    CLog::Log(LOGINFO, "CDVDDemuxFFmpeg::Open - pesbackstop_off: BD corrupt flags judged on the "
                       "packet that carries them (the pre-D5 backstop)");
  m_corruptPes.clear();
  strFile = m_pInput->GetFileName();

  if (!m_pInput->GetContent().empty())
  {
    std::string content = m_pInput->GetContent();
    StringUtils::ToLower(content);

    /* check if we can get a hint from content */
    if (content.compare("video/x-vobsub") == 0)
      iformat = av_find_input_format("mpeg");
    else if (content.compare("video/x-dvd-mpeg") == 0)
      iformat = av_find_input_format("mpeg");
    else if (content.compare("video/mp2t") == 0)
      iformat = av_find_input_format("mpegts");
    else if (content.compare("multipart/x-mixed-replace") == 0)
      iformat = av_find_input_format("mjpeg");
  }

  // open the demuxer
  m_pFormatContext  = avformat_alloc_context();
  m_pFormatContext->interrupt_callback = int_cb;

  // try to abort after 30 seconds
  m_timeout.Set(30s);
  m_abortRequested = false;

  m_brokenFileDetected = false;
  m_sourceReadBytes = 0;

  CURL url = m_pInput->GetURL();
  if (m_pInput->IsStreamType(DVDSTREAM_TYPE_FFMPEG))
  {
    // special stream type that makes avformat handle file opening
    // allows internal ffmpeg protocols to be used
    AVDictionary* options = GetFFMpegOptionsFromInput();

    int result = -1;
    if (url.IsProtocol("mms"))
    {
      // try mmsh, then mmst
      url.SetProtocol("mmsh");
      url.SetProtocolOptions("");
      result = avformat_open_input(&m_pFormatContext, url.Get().c_str(), iformat, &options);
      if (result < 0)
      {
        url.SetProtocol("mmst");
        strFile = url.Get();
      }
    }
    else if (url.IsProtocol("tcp"))
    {
      // tcp streams cannot handle multiple connection attempts, so exit early on failure
      // rather than falling through to the retry logic below
      result = avformat_open_input(&m_pFormatContext, url.Get().c_str(), iformat, &options);
      if (result < 0)
      {
        CLog::Log(LOGDEBUG, "Error, could not open file {}", CURL::GetRedacted(url.Get()));
        Dispose();
        av_dict_free(&options);
        return false;
      }
      strFile = url.Get();
    }
    else if (url.IsProtocol("udp") || url.IsProtocol("rtp"))
    {
      std::string strURL = url.Get();
      CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::Open() UDP/RTP Original URL '{}'", strURL);
      size_t found = strURL.find("://");
      if (found != std::string::npos)
      {
        size_t start = found + 3;
        found = strURL.find('@');

        if (found != std::string::npos && found > start)
        {
          // sourceip found
          std::string strSourceIp = strURL.substr(start, found - start);

          strFile = strURL.substr(0, start);
          strFile += strURL.substr(found);
          if (strFile.back() == '/')
            strFile.pop_back();
          strFile += "?sources=";
          strFile += strSourceIp;
          CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::Open() UDP/RTP URL '{}'", strFile);
        }
      }
    }
    if (result < 0)
    {
      // Only download the HLS variant HLSSelectProgram() would pick
      const int64_t maxBandwidth =
          static_cast<int64_t>(CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
              CSettings::SETTING_NETWORK_BANDWIDTH)) *
          1000;
      av_dict_set_int(&options, "load_all_variants", 0, AV_OPT_SEARCH_CHILDREN);
      av_dict_set_int(&options, "max_bandwidth", maxBandwidth, AV_OPT_SEARCH_CHILDREN);
      result = avformat_open_input(&m_pFormatContext, strFile.c_str(), iformat, &options);
      if (result < 0 && result != AVERROR_EXIT)
      {
        // The selected variant may fail where the others work
        av_dict_set_int(&options, "load_all_variants", 1, AV_OPT_SEARCH_CHILDREN);
        m_pFormatContext = avformat_alloc_context();
        m_pFormatContext->interrupt_callback = int_cb;
        result = avformat_open_input(&m_pFormatContext, strFile.c_str(), iformat, &options);
      }
      if (result < 0)
      {
        CLog::Log(LOGDEBUG, "Error, could not open file {}", CURL::GetRedacted(strFile));
        Dispose();
        av_dict_free(&options);
        return false;
      }
    }
    av_dict_free(&options);
  }
  else
  {
    bool seekable = true;
    if (m_pInput->Seek(0, DVDSTREAM_SEEK_POSSIBLE) == 0)
    {
      seekable = false;
    }
    int bufferSize = 4096;
    int blockSize = m_pInput->GetBlockSize();

    if (blockSize > 1 && seekable) // non seakable input streams are not supposed to set block size
      bufferSize = blockSize;

    unsigned char* buffer = (unsigned char*)av_malloc(bufferSize);
    m_ioContext = avio_alloc_context(buffer, bufferSize, 0, this, dvd_file_read, NULL, dvd_file_seek);

    if (blockSize > 1 && seekable)
      m_ioContext->max_packet_size = bufferSize;

    if (!seekable)
      m_ioContext->seekable = 0;

    std::string content = m_pInput->GetContent();
    StringUtils::ToLower(content);
    if (StringUtils::StartsWith(content, "audio/l16"))
      iformat = av_find_input_format("s16be");

    if (iformat == nullptr)
    {
      // let ffmpeg decide which demuxer we have to open
      av_probe_input_buffer(m_ioContext, &iformat, strFile.c_str(), NULL, 0, 0);

      if (!iformat)
      {
        std::string content = m_pInput->GetContent();

        /* check if we can get a hint from content */
        if (content.compare("audio/aacp") == 0)
          iformat = av_find_input_format("aac");
        else if (content.compare("audio/aac") == 0)
          iformat = av_find_input_format("aac");
        else if (content.compare("video/flv") == 0)
          iformat = av_find_input_format("flv");
        else if (content.compare("video/x-flv") == 0)
          iformat = av_find_input_format("flv");
      }

      if (!iformat)
      {
        CLog::Log(LOGERROR, "{} - error probing input format, {}", __FUNCTION__,
                  CURL::GetRedacted(strFile));
        // E210-9: Reset() keeps reading this object: never leave an unopened context
        Dispose();
        return false;
      }
      else
      {
        if (iformat->name)
          CLog::Log(LOGDEBUG, "{} - probing detected format [{}]", __FUNCTION__, iformat->name);
        else
          CLog::Log(LOGDEBUG, "{} - probing detected unnamed format", __FUNCTION__);
      }
    }


    m_pFormatContext->pb = m_ioContext;

    AVDictionary* options = NULL;
    // ffmpeg's mpegts demuxer stops after the first PMT by default; force a full scan
    // so the requested program is available to the scoping loop below.
    CVariant earlyProgramProp(pInput->GetProperty("program"));
    if (!earlyProgramProp.isNull())
    {
      av_dict_set(&options, "scan_all_pmts", "1", 0);
    }

    if (iformat->name && (strcmp(iformat->name, "mp3") == 0 || strcmp(iformat->name, "mp2") == 0))
    {
      CLog::Log(LOGDEBUG, "{} - setting usetoc to 0 for accurate VBR MP3 seek", __FUNCTION__);
      av_dict_set(&options, "usetoc", "0", 0);
    }

    if (StringUtils::StartsWith(content, "audio/l16"))
    {
      int channels = 2;
      int samplerate = 44100;
      GetL16Parameters(channels, samplerate);
      av_dict_set_int(&options, "channels", channels, 0);
      av_dict_set_int(&options, "sample_rate", samplerate, 0);
    }

    if (avformat_open_input(&m_pFormatContext, strFile.c_str(), iformat, &options) < 0)
    {
      CLog::Log(LOGERROR, "{} - Error, could not open file {}", __FUNCTION__,
                CURL::GetRedacted(strFile));
      Dispose();
      av_dict_free(&options);
      return false;
    }
    av_dict_free(&options);
  }

  // Avoid detecting framerate if advancedsettings.xml says so
  if (CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoFpsDetect == 0)
      m_pFormatContext->fps_probe_size = 0;

  if (m_pFormatContext->nb_chapters && m_pFormatContext->chapters != nullptr)
  {
    m_chapters = CDVDDemuxUtils::LoadChapters(
        std::span<AVChapter*>{m_pFormatContext->chapters, m_pFormatContext->nb_chapters});
  }

  // analyse very short to speed up mjpeg playback start
  if (iformat && (strcmp(iformat->name, "mjpeg") == 0) && m_ioContext->seekable == 0)
    av_opt_set_int(m_pFormatContext, "analyzeduration", 500000, 0);

  bool skipCreateStreams = false;
  bool isBluray = pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY);

  // increase probesize for mpegts streams only
  if (iformat && strcmp(iformat->name, "mpegts") == 0)
    av_opt_set_int(m_pFormatContext, "probesize", 10000000, 0); // double ffmpeg default

  // DVD pts jump back at title and cell changes, which ffmpeg would take for a 33-bit wrap
  if (pInput->IsStreamType(DVDSTREAM_TYPE_DVD))
    av_opt_set_int(m_pFormatContext, "correct_ts_overflow", 0, 0);

  // this should never happen. Log it to inform about the error.
  if (m_pFormatContext->nb_streams > 0 && m_pFormatContext->streams == nullptr)
  {
    CLog::LogF(LOGERROR, "Detected number of streams is greater than zero but AVStream array is "
                         "empty. Please report this bug.");
  }

  // These codecs need full analysis: HEVC/VVC params break on reopen or a truncated
  // probe; DTS/TrueHD channel and extension detection is unreliable at a short probe.
  bool skipTsOptimization = false;
  bool isMpegTs = iformat && strcmp(iformat->name, "mpegts") == 0;
  bool isMpegTsWithStreams =
      isMpegTs && m_pFormatContext->nb_streams > 0 && m_pFormatContext->streams != nullptr;
  if (isMpegTsWithStreams)
  {
    std::vector<unsigned int> streamIndexesToCheck;
    bool requestedProgramUnresolved = false;
    CVariant programProp(pInput->GetProperty("program"));
    if (!programProp.isNull())
    {
      int wantedProgramNum = static_cast<int>(programProp.asInteger());
      bool foundProgram = false;
      for (unsigned int p = 0; p < m_pFormatContext->nb_programs; p++)
      {
        if (m_pFormatContext->programs[p]->program_num == wantedProgramNum)
        {
          foundProgram = true;
          for (unsigned int j = 0; j < m_pFormatContext->programs[p]->nb_stream_indexes; j++)
            streamIndexesToCheck.push_back(m_pFormatContext->programs[p]->stream_index[j]);
          break;
        }
      }
      // Requested PMT not parsed yet: don't substitute another program's streams.
      if (!foundProgram || streamIndexesToCheck.empty())
        requestedProgramUnresolved = true;
    }
    else
    {
      for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
        streamIndexesToCheck.push_back(i);
    }

    if (requestedProgramUnresolved)
    {
      skipTsOptimization = true;
    }
    else
    {
      static constexpr int kHdAudioStreamTypes[] = {0x82, 0x83, 0x85, 0x86, 0xA2};
      for (unsigned int idx : streamIndexesToCheck)
      {
        const AVCodecParameters* codecpar = m_pFormatContext->streams[idx]->codecpar;
        if (codecpar->codec_id == AV_CODEC_ID_HEVC || codecpar->codec_id == AV_CODEC_ID_VVC ||
            codecpar->codec_id == AV_CODEC_ID_DTS || codecpar->codec_id == AV_CODEC_ID_TRUEHD)
        {
          skipTsOptimization = true;
          break;
        }
        if (codecpar->codec_id == AV_CODEC_ID_NONE && codecpar->codec_type != AVMEDIA_TYPE_VIDEO &&
            std::find(std::begin(kHdAudioStreamTypes), std::end(kHdAudioStreamTypes),
                      static_cast<int>(codecpar->codec_tag)) != std::end(kHdAudioStreamTypes))
        {
          skipTsOptimization = true;
          break;
        }
      }
    }
  }

  // Live/realtime excluded: the full probe would stall playback start by seconds.
  bool forceFullAnalysis = skipTsOptimization && !pInput->IsRealtime();

  if (isMpegTsWithStreams && !url.IsProtocol("tcp") && !fileinfo && !isBluray && !forceFullAnalysis)
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
    {
      if (m_pFormatContext->streams[i])
      {
        if (m_pFormatContext->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
            m_pFormatContext->streams[i]->codecpar->codec_id != AV_CODEC_ID_HEVC)
        {
          av_opt_set_int(m_pFormatContext, "analyzeduration", 2000000, 0);
          m_checkTransportStream = true;
          skipCreateStreams = true;
          break;
        }
      }
    }
  }
  else if (!isMpegTs || forceFullAnalysis)
  {
    m_streaminfo = true;
  }
  else if ((strcmp(iformat->name, "mpegts") == 0) && m_pFormatContext->nb_streams > 0)
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
    {
      if (m_pFormatContext->streams[i])
      {
        if (m_pFormatContext->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
            m_pFormatContext->streams[i]->codecpar->codec_id == AV_CODEC_ID_HEVC)
        {
          m_streaminfo = true;
          break;
        }
      }
    }
  }

  // we need to know if this is matroska, avi or sup later
  m_bMatroska = strncmp(m_pFormatContext->iformat->name, "matroska", 8) == 0;	// for "matroska.webm"
  m_bAVI = strcmp(m_pFormatContext->iformat->name, "avi") == 0;
  m_bSup = strcmp(m_pFormatContext->iformat->name, "sup") == 0;

  if (m_streaminfo)
  {
    /* to speed up dvd switches, only analyse very short */
    if (m_pInput->IsStreamType(DVDSTREAM_TYPE_DVD))
      av_opt_set_int(m_pFormatContext, "analyzeduration", 500000, 0);

    CLog::Log(LOGDEBUG, "{} - avformat_find_stream_info starting", __FUNCTION__);
    int iErr = avformat_find_stream_info(m_pFormatContext, NULL);
    if (iErr < 0)
    {
      CLog::Log(LOGWARNING, "could not find codec parameters for {}", CURL::GetRedacted(strFile));
      if (m_pInput->IsStreamType(DVDSTREAM_TYPE_DVD) ||
          m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY) ||
          (m_pFormatContext->nb_streams == 1 &&
           m_pFormatContext->streams[0]->codecpar->codec_id == AV_CODEC_ID_AC3) ||
          m_checkTransportStream)
      {
        // special case, our codecs can still handle it.
      }
      else
      {
        Dispose();
        return false;
      }
    }
    CLog::Log(LOGDEBUG, "{} - avformat_find_stream_info finished", __FUNCTION__);

    // print some extra information
    av_dump_format(m_pFormatContext, 0, CURL::GetRedacted(strFile).c_str(), 0);

    if (m_checkTransportStream)
    {
      // make sure we start video with an i-frame
      ResetVideoStreams();
    }
  }
  else
  {
    m_program = 0;
    m_checkTransportStream = true;
    skipCreateStreams = true;
  }

  // reset any timeout
  m_timeout.SetInfinite();

  // if format can be nonblocking, let's use that
  m_pFormatContext->flags |= AVFMT_FLAG_NONBLOCK;

  // select the correct program if requested
  m_initialProgramNumber = UINT_MAX;
  CVariant programProp(pInput->GetProperty("program"));
  if (!programProp.isNull())
    m_initialProgramNumber = static_cast<int>(programProp.asInteger());

  // The transport stream re-open below skips avformat_find_stream_info(), so put back what the
  // first probe established before the streams are built from it.
  RestoreProbedStreamParameters();

  // in case of mpegts and we have not seen pat/pmt, defer creation of streams
  if (!skipCreateStreams || m_pFormatContext->nb_programs > 0)
  {
    unsigned int nProgram = UINT_MAX;
    if (m_pFormatContext->nb_programs > 0)
    {
      // select the correct program if requested
      if (m_initialProgramNumber != UINT_MAX)
      {
        for (unsigned int i = 0; i < m_pFormatContext->nb_programs; ++i)
        {
          if (m_pFormatContext->programs[i]->program_num == static_cast<int>(m_initialProgramNumber))
          {
            nProgram = i;
            m_initialProgramNumber = UINT_MAX;
            break;
          }
        }
      }
      else if (m_pFormatContext->iformat && strcmp(m_pFormatContext->iformat->name, "hls") == 0)
      {
        nProgram = HLSSelectProgram();
      }
      else
      {
        // skip programs without or empty audio/video streams
        for (unsigned int i = 0; nProgram == UINT_MAX && i < m_pFormatContext->nb_programs; i++)
        {
          for (unsigned int j = 0; j < m_pFormatContext->programs[i]->nb_stream_indexes; j++)
          {
            int idx = m_pFormatContext->programs[i]->stream_index[j];
            AVStream* st = m_pFormatContext->streams[idx];
            // Related to https://patchwork.ffmpeg.org/project/ffmpeg/patch/20210429143825.53040-1-jamrial@gmail.com/
            // has been replaced with AVSTREAM_EVENT_FLAG_NEW_PACKETS.
            if ((st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                 (st->event_flags & AVSTREAM_EVENT_FLAG_NEW_PACKETS)) ||
                (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && st->codecpar->sample_rate > 0))
            {
              nProgram = i;
              break;
            }
          }
        }
      }
    }
    CreateStreams(nProgram);
  }

  m_newProgram = m_program;

  // allow IsProgramChange to return true
  if (skipCreateStreams && GetNrOfStreams() == 0)
    m_program = 0;

  m_displayTime = 0;
  m_dtsAtDisplayTime = DVD_NOPTS_VALUE;
  m_startTime = 0;
  m_seekStream = -1;

  if (m_checkTransportStream && m_streaminfo)
  {
    int64_t duration = m_pFormatContext->duration;
    SaveProbedStreamParameters();
    std::shared_ptr<CDVDInputStream> pInputStream = m_pInput;
    Dispose();
    const bool opened = Open(pInputStream, false);
    ClearProbedStreamParameters();
    if (!opened)
      return false;
    m_pFormatContext->duration = duration;
  }

  if (streaminfo && !fileinfo)
    ProbeSoftTelecine();

  return true;
}

void CDVDDemuxFFmpeg::ClearPreRead()
{
  for (AVPacket* pkt : m_preRead)
    av_packet_free(&pkt);
  m_preRead.clear();
}

// 24p film soft-telecined into 1080i29.97 (every picture progressive, 3:2 by
// RFF) plays as 23.976 progressive. That has to be in the hints before the
// player picks the display mode, so read the first pictures here.
void CDVDDemuxFFmpeg::ProbeSoftTelecine()
{
  if (!m_pFormatContext || m_pSSIF || !m_pInput || m_pInput->IsRealtime() ||
      !aml_presentation_validated())
    return;

  struct Probe
  {
    int film = -1;
    int progressive = 0;
    bool interlaced = false;
  };
  std::map<int, Probe> probes;
  for (const auto& [idx, stream] : m_streams)
  {
    if (stream->type != StreamType::VIDEO || stream->codec != AV_CODEC_ID_VC1)
      continue;
    const auto* st = static_cast<const CDemuxStreamVideo*>(stream);
    if (st->iFpsRate <= 0 || st->iFpsScale <= 0)
      continue;
    const double fps = static_cast<double>(st->iFpsRate) / st->iFpsScale;
    if (std::abs(fps - 30000.0 / 1001) > 0.01 && std::abs(fps - 60000.0 / 1001) > 0.01)
      continue;
    const AVCodecParameters* par = m_pFormatContext->streams[idx]->codecpar;
    Probe probe;
    probe.film = ParseVc1Headers(par->extradata, par->extradata_size).film;
    if (probe.film != 0)
      probes[idx] = probe;
  }
  if (probes.empty())
    return;

  constexpr int PICTURES = 12;
  constexpr size_t MAX_PACKETS = 400;
  constexpr size_t MAX_BYTES = 8 * 1024 * 1024;
  size_t bytes = 0;
  int retries = 0;
  const auto pending = [&probes]()
  {
    return std::any_of(probes.begin(), probes.end(), [](const auto& p)
                       { return p.second.film != 0 && !p.second.interlaced &&
                                p.second.progressive < PICTURES; });
  };
  while (pending() && m_preRead.size() < MAX_PACKETS && bytes < MAX_BYTES)
  {
    AVPacket* pkt = av_packet_alloc();
    if (!pkt)
      break;
    m_timeout.Set(20s);
    m_timeoutHeldInSource = true;
    const int ret = av_read_frame(m_pFormatContext, pkt);
    m_timeoutHeldInSource = false;
    m_timeout.SetInfinite();
    if (ret < 0)
    {
      av_packet_free(&pkt);
      if ((ret == AVERROR(EAGAIN) || ret == AVERROR(EINTR)) && ++retries < 100)
        continue;
      break;
    }
    bytes += pkt->size;
    m_preRead.push_back(pkt);
    const auto it = probes.find(pkt->stream_index);
    if (it == probes.end())
      continue;
    const Vc1Headers h = ParseVc1Headers(pkt->data, pkt->size);
    if (h.film >= 0)
      it->second.film = h.film;
    if (it->second.film == 1 && h.fcm >= 0)
    {
      if (h.fcm)
        it->second.interlaced = true;
      else
        it->second.progressive++;
    }
  }

  for (const auto& [idx, probe] : probes)
  {
    const bool film = probe.film == 1 && !probe.interlaced && probe.progressive >= PICTURES / 2;
    CLog::Log(LOGINFO,
              "CDVDDemuxFFmpeg::ProbeSoftTelecine - stream {}: VC-1 sequence {}, {} progressive "
              "pictures, interlaced {}, {} packets read: {}",
              idx, probe.film == 1 ? "interlaced+pulldown" : probe.film == 0 ? "other" : "unseen",
              probe.progressive, probe.interlaced, m_preRead.size(),
              film ? "film, 23.976 progressive" : "unchanged");
    if (!film)
      continue;
    const auto stream = m_streams.find(idx);
    if (stream == m_streams.end())
      continue;
    m_softTelecine[idx] = {};
    ApplySoftTelecine(idx, static_cast<CDemuxStreamVideo*>(stream->second));
  }
}

void CDVDDemuxFFmpeg::ApplySoftTelecine(int streamIdx, CDemuxStreamVideo* st)
{
  const auto it = m_softTelecine.find(streamIdx);
  if (it == m_softTelecine.end())
    return;
  it->second = {st->iFpsRate, st->iFpsScale, st->interlaced};
  st->iFpsRate = 24000;
  st->iFpsScale = 1001;
  st->interlaced = false;
  st->softTelecine = true;
}

// An interlaced picture in a stream judged film: back to the field hints, which
// reopens the video stream.
void CDVDDemuxFFmpeg::CheckSoftTelecine(const AVPacket& pkt)
{
  const auto it = m_softTelecine.find(pkt.stream_index);
  if (it == m_softTelecine.end())
    return;
  // a new sequence without INTERLACE and PULLDOWN codes no FCM
  const Vc1Headers h = ParseVc1Headers(pkt.data, pkt.size);
  if (h.film != 0 && h.fcm <= 0)
    return;
  const auto stream = m_streams.find(pkt.stream_index);
  if (stream != m_streams.end() && stream->second->type == StreamType::VIDEO)
  {
    auto* st = static_cast<CDemuxStreamVideo*>(stream->second);
    st->iFpsRate = it->second.fpsRate;
    st->iFpsScale = it->second.fpsScale;
    st->interlaced = it->second.interlaced;
    st->softTelecine = false;
    st->changes++;
  }
  CLog::Log(LOGINFO,
            "CDVDDemuxFFmpeg::CheckSoftTelecine - stream {}: {}, back to the stream's hints",
            pkt.stream_index, h.film == 0 ? "new sequence not film" : "interlaced picture");
  m_softTelecine.erase(it);
}

void CDVDDemuxFFmpeg::Dispose()
{
  CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::Dispose - demuxer {} ({})", GetDemuxerId(),
            fmt::ptr(this));
  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);
  m_readAnchors.clear();
  m_corruptPes.clear();
  ClearPreRead();
  m_softTelecine.clear();

  delete m_pSSIF;
  m_pSSIF = nullptr;

  if (m_pFormatContext)
  {
    if (m_ioContext && m_pFormatContext->pb && m_pFormatContext->pb != m_ioContext)
    {
      CLog::Log(LOGWARNING, "CDVDDemuxFFmpeg::Dispose - demuxer changed our byte context behind our back, possible memleak");
      m_ioContext = m_pFormatContext->pb;
    }
    avformat_close_input(&m_pFormatContext);
  }

  if (m_ioContext)
  {
    av_free(m_ioContext->buffer);
    av_free(m_ioContext);
  }

  m_ioContext = NULL;
  m_pFormatContext = NULL;
  m_speed = DVD_PLAYSPEED_NORMAL;

  DisposeStreams();

  m_pInput = NULL;
}

bool CDVDDemuxFFmpeg::Reset()
{
  std::shared_ptr<CDVDInputStream> pInputStream = m_pInput;
  Dispose();
  return Open(pInputStream, m_streaminfo);
}

void CDVDDemuxFFmpeg::Flush()
{
  if (m_pFormatContext)
  {
    if (m_pFormatContext->pb)
    {
      avio_flush(m_pFormatContext->pb);
      // A Blu-ray input (non-seekable) moves without ffmpeg: what follows
      // doesn't continue the last read. The mpegts demuxer drops the PES it
      // holds only when the position moved, which a drained buffer doesn't
      // show; a multiple of every TS packet size (188, 192, 204) keeps the
      // packet alignment.
      if (m_pFormatContext->pb == m_ioContext && !m_ioContext->seekable && m_pInput &&
          m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY))
        m_ioContext->pos += 153408;
    }
    avformat_flush(m_pFormatContext);
  }

  m_currentPts = DVD_NOPTS_VALUE;
  m_flushGen++;
  // the parsers' held frames die with avformat_flush
  m_corruptPes.clear();
  ClearPreRead();

  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);

  m_displayTime = 0;
  m_dtsAtDisplayTime = DVD_NOPTS_VALUE;
  m_seekToKeyFrame = false;

  if (m_pSSIF)
    m_pSSIF->Flush();
}

void CDVDDemuxFFmpeg::Abort()
{
  m_abortRequested.store(true, std::memory_order_relaxed);
  m_timeout.SetExpired();
}

void CDVDDemuxFFmpeg::SetSpeed(int iSpeed)
{
  if (!m_pFormatContext)
    return;

  if (m_speed == iSpeed)
    return;

  if (m_speed != DVD_PLAYSPEED_PAUSE && iSpeed == DVD_PLAYSPEED_PAUSE)
    av_read_pause(m_pFormatContext);
  else if (m_speed == DVD_PLAYSPEED_PAUSE && iSpeed != DVD_PLAYSPEED_PAUSE)
    av_read_play(m_pFormatContext);
  m_speed = iSpeed;

  int maxSmoothFF = 4;
  if (auto comp = CServiceBroker::GetSettingsComponent(); comp != nullptr)
    if (auto settings = comp->GetSettings(); settings != nullptr)
      maxSmoothFF = OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_VIDEOPLAYER_MAX_SMOOTH_FF_SPEED);

  AVDiscard discard = AVDISCARD_NONE;
  if (m_speed > maxSmoothFF * DVD_PLAYSPEED_NORMAL)
    discard = AVDISCARD_NONKEY;
  else if (m_speed > 2 * DVD_PLAYSPEED_NORMAL)
    discard = AVDISCARD_BIDIR;
  else if (m_speed < DVD_PLAYSPEED_PAUSE)
    discard = AVDISCARD_NONKEY;


  for(unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
  {
    if (m_pFormatContext->streams[i])
    {
      if (m_pFormatContext->streams[i]->discard != AVDISCARD_ALL)
        m_pFormatContext->streams[i]->discard = discard;
    }
  }
}

AVDictionary* CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput()
{
  const std::shared_ptr<CDVDInputStreamFFmpeg> input =
    std::dynamic_pointer_cast<CDVDInputStreamFFmpeg>(m_pInput);

  CURL url = m_pInput->GetURL();
  AVDictionary* options = nullptr;

  // For a local file we need the following protocol whitelist
  if (url.GetProtocol().empty() || url.IsProtocol("file"))
    av_dict_set(&options, "protocol_whitelist", "file,http,https,tcp,tls,crypto", 0);

  if (url.IsProtocol("http") || url.IsProtocol("https"))
  {
    std::map<std::string, std::string> protocolOptions;
    url.GetProtocolOptions(protocolOptions);
    std::string headers;
    bool hasUserAgent = false;
    bool hasCookies = false;
    for(std::map<std::string, std::string>::const_iterator it = protocolOptions.begin(); it != protocolOptions.end(); ++it)
    {
      std::string name = it->first;
      StringUtils::ToLower(name);
      const std::string &value = it->second;

      // set any of these ffmpeg options
      if (name == "seekable" || name == "reconnect" || name == "reconnect_at_eof" ||
          name == "reconnect_streamed" || name == "reconnect_delay_max" ||
          name == "icy" || name == "icy_metadata_headers" || name == "icy_metadata_packet")
      {
        CLog::Log(LOGDEBUG,
                  "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding ffmpeg option '{}: {}'",
                  it->first, value);
        av_dict_set(&options, name.c_str(), value.c_str(), 0);
      }
      // map some standard http headers to the ffmpeg related options
      else if (name == "user-agent")
      {
        av_dict_set(&options, "user_agent", value.c_str(), 0);
        CLog::Log(
            LOGDEBUG,
            "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding ffmpeg option 'user_agent: {}'",
            value);
        hasUserAgent = true;
      }
      else if (name == "cookies")
      {
        // in the plural option expect multiple Set-Cookie values. They are passed \n delimited to FFMPEG
        av_dict_set(&options, "cookies", value.c_str(), 0);
        CLog::Log(LOGDEBUG,
                  "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding ffmpeg option 'cookies: {}'",
                  value);
        hasCookies = true;
      }
      else if (name == "cookie")
      {
        CLog::Log(
            LOGDEBUG,
            "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding ffmpeg header value 'cookie: {}'",
            value);
        headers.append(it->first).append(": ").append(value).append("\r\n");
        hasCookies = true;
      }
      // other standard headers (see https://en.wikipedia.org/wiki/List_of_HTTP_header_fields) are appended as actual headers
      else if (name == "accept" || name == "accept-language" || name == "accept-datetime" ||
               name == "authorization" || name == "cache-control" || name == "connection" || name == "content-md5" ||
               name == "date" || name == "expect" || name == "forwarded" || name == "from" || name == "if-match" ||
               name == "if-modified-since" || name == "if-none-match" || name == "if-range" || name == "if-unmodified-since" ||
               name == "max-forwards" || name == "origin" || name == "pragma" || name == "range" || name == "referer" ||
               name == "te" || name == "upgrade" || name == "via" || name == "warning" || name == "x-requested-with" ||
               name == "dnt" || name == "x-forwarded-for" || name == "x-forwarded-host" || name == "x-forwarded-proto" ||
               name == "front-end-https" || name == "x-http-method-override" || name == "x-att-deviceid" ||
               name == "x-wap-profile" || name == "x-uidh" || name == "x-csrf-token" || name == "x-request-id" ||
               name == "x-correlation-id")
      {
        if (name == "authorization")
        {
          CLog::Log(LOGDEBUG,
                    "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding custom header option '{}: "
                    "***********'",
                    it->first);
        }
        else
        {
          CLog::Log(
              LOGDEBUG,
              "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding custom header option '{}: {}'",
              it->first, value);
        }
        headers.append(it->first).append(": ").append(value).append("\r\n");
      }
      // Any other headers that need to be sent would be user defined and should be prefixed
      // by a `!`. We mask these values so we don't log anything we shouldn't
      else if (!name.empty() && name[0] == '!')
      {
        CLog::Log(LOGDEBUG,
                  "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding user custom header option "
                  "'{}: ***********'",
                  it->first);
        headers.append(it->first.substr(1)).append(": ").append(value).append("\r\n");
      }
      // for everything else we ignore the headers options if not specified above
      else
      {
        CLog::Log(LOGDEBUG,
                  "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() ignoring header option '{}'",
                  it->first);
      }
    }
    if (!hasUserAgent)
    {
      // set default xbmc user-agent.
      av_dict_set(&options, "user_agent", CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_userAgent.c_str(), 0);
    }

    if (!headers.empty())
      av_dict_set(&options, "headers", headers.c_str(), 0);

    if (!hasCookies)
    {
      std::string cookies;
      if (XFILE::CCurlFile::GetCookies(url, cookies))
        av_dict_set(&options, "cookies", cookies.c_str(), 0);
    }
  }

  if (input)
  {
    const std::string host = input->GetProxyHost();
    if (!host.empty() && input->GetProxyType() == "http")
    {
      std::ostringstream urlStream;

      const uint16_t port = input->GetProxyPort();
      const std::string user = input->GetProxyUser();
      const std::string password = input->GetProxyPassword();

      urlStream << "http://";

      if (!user.empty()) {
        urlStream << user;
        if (!password.empty())
          urlStream << ":" << password;
        urlStream << "@";
      }

      urlStream << host << ':' << port;

      av_dict_set(&options, "http_proxy", urlStream.str().c_str(), 0);
    }

    // rtsp options
    if (url.IsProtocol("rtsp"))
    {
      CVariant transportProp{m_pInput->GetProperty("rtsp_transport")};
      if (!transportProp.isNull() &&
          (transportProp == "tcp" || transportProp == "udp" || transportProp == "udp_multicast"))
      {
        CLog::LogF(LOGDEBUG, "Forcing rtsp transport protocol to '{}'", transportProp.asString());
        av_dict_set(&options, "rtsp_transport", transportProp.asString().c_str(), 0);
      }
    }

    // rtmp options
    if (url.IsProtocol("rtmp")  || url.IsProtocol("rtmpt")  ||
        url.IsProtocol("rtmpe") || url.IsProtocol("rtmpte") ||
        url.IsProtocol("rtmps"))
    {
      static const std::map<std::string,std::string> optionmap =
      {{{"SWFPlayer", "rtmp_swfurl"},
        {"swfplayer", "rtmp_swfurl"},
        {"PageURL", "rtmp_pageurl"},
        {"pageurl", "rtmp_pageurl"},
        {"PlayPath", "rtmp_playpath"},
        {"playpath", "rtmp_playpath"},
        {"TcUrl",    "rtmp_tcurl"},
        {"tcurl",    "rtmp_tcurl"},
        {"IsLive",   "rtmp_live"},
        {"islive",   "rtmp_live"},
        {"swfurl",   "rtmp_swfurl"},
        {"swfvfy",   "rtmp_swfverify"},
      }};

      for (const auto& it : optionmap)
      {
        if (input->GetItem().HasProperty(it.first))
        {
          av_dict_set(&options, it.second.c_str(),
                      input->GetItem().GetProperty(it.first).asString().c_str(),0);
        }
      }

      CURL tmpUrl = url;
      std::vector<std::string> opts = StringUtils::Split(tmpUrl.Get(), " ");
      if (opts.size() > 1) // inline rtmp options
      {
        std::string swfurl;
        bool swfvfy=false;
        for (size_t i = 1; i < opts.size(); ++i)
        {
          std::vector<std::string> value = StringUtils::Split(opts[i], "=", 2);
          StringUtils::ToLower(value[0]);
          auto it = optionmap.find(value[0]);
          if (it != optionmap.end())
          {
            if (value[0] == "swfurl" || value[0] == "SWFPlayer")
              swfurl = value[1];
            if (value[0] == "swfvfy" && (value[1] == "true" || value[1] == "1"))
              swfvfy = true;
            else
              av_dict_set(&options, it->second.c_str(), value[1].c_str(), 0);
          }
          if (swfvfy)
            av_dict_set(&options, "rtmp_swfverify", swfurl.c_str(), 0);
        }
        tmpUrl = CURL(opts.front());
      }
    }
  }

  return options;
}

double CDVDDemuxFFmpeg::ConvertTimestamp(int64_t pts, int den, int num)
{
  if (pts == (int64_t)AV_NOPTS_VALUE)
    return DVD_NOPTS_VALUE;

  // do calculations in floats as they can easily overflow otherwise
  // we don't care for having a completely exact timestamp anyway
  double timestamp = (double)pts * num / den;
  double starttime = 0.0;

  const std::shared_ptr<CDVDInputStream::IMenus> menuInterface =
      std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInput);
  if ((!menuInterface || menuInterface->GetSupportedMenuType() != MenuType::NATIVE) &&
      m_pFormatContext->start_time != static_cast<int64_t>(AV_NOPTS_VALUE))
  {
    starttime = static_cast<double>(m_pFormatContext->start_time) / AV_TIME_BASE;
  }

  if (m_checkTransportStream)
    starttime = m_startTime;

  if (!m_bSup)
  {
    if (timestamp > starttime || m_checkTransportStream)
      timestamp -= starttime;
    // allow for largest possible difference in pts and dts for a single packet
    else if (timestamp + 0.5 > starttime)
      timestamp = 0;
  }

  return timestamp * DVD_TIME_BASE;
}

DemuxPacket* CDVDDemuxFFmpeg::ReadInternal(bool keep)
{
  DemuxPacket* pPacket = NULL;
  // on some cases where the received packet is invalid we will need to return an empty packet (0 length) otherwise the main loop (in CVideoPlayer)
  // would consider this the end of stream and stop.
  bool bReturnEmpty = false;
  bool corruptDropped = false;
  // only a timed out read returns an empty packet without dropping input
  bool timedOut = false;

  if (m_brokenFileDetected)
    return nullptr;

  {
    std::unique_lock lock(m_critSection); // open lock scope
    if (m_pFormatContext)
    {
      // assume we are not eof
      if (m_pFormatContext->pb)
        m_pFormatContext->pb->eof_reached = 0;

      // check for saved packet after a program change
      if (m_pkt.result < 0)
      {
        // keep track if ffmpeg doesn't always set these
        m_pkt.pkt.size = 0;
        m_pkt.pkt.data = NULL;

        if (!m_preRead.empty())
        {
          AVPacket* queued = m_preRead.front();
          m_preRead.pop_front();
          av_packet_move_ref(&m_pkt.pkt, queued);
          av_packet_free(&queued);
          m_pkt.result = 0;
        }
        else
        {
          // timeout reads after 100ms
          m_timeout.Set(20s);
          // ISS27-D3: not for a realtime input (live TV, PVR): there the timeout stays the
          // wall-clock bound that hands the player loop back during a signal loss, as today
          m_timeoutHeldInSource = m_pInput && !m_pInput->IsRealtime();
          m_pkt.result = av_read_frame(m_pFormatContext, &m_pkt.pkt);
          m_timeoutHeldInSource = false;
          m_timeout.SetInfinite();
        }

        // BD glued playitem seams: a corrupt PES is the outgoing clip's
        // truncated tail (cc=1 authoring permits mid-body truncation; ffmpeg's
        // eof-flush emits the fragment when the boundary hold ends the read).
        // The seam flush in the player normally drops these unemitted - anything
        // that slips through is garbage the decoders would error-conceal, so
        // surface it and drop it here rather than deliver it (defect C backstop).
        // The drop must cost exactly this one packet: falling into the generic
        // result<0 Flush() below discarded adjacent good PES of ALL streams per
        // corrupt packet (review finding A3).
        if (m_pkt.result >= 0 && m_pInput && m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY))
        {
          const int idx = m_pkt.pkt.stream_index;
          const bool flagged = m_pkt.pkt.flags & AV_PKT_FLAG_CORRUPT;
          bool drop = false;
          if (!m_pesBackstop)
            drop = flagged;
          else
          {
            // D5: the frame of a flagged PES, returned one packet late by its parser
            if (auto it = m_corruptPes.find(idx); it != m_corruptPes.end())
            {
              // only the frame that starts inside the flagged PES is its frame: a stream whose
              // next packet provably starts after that PES (a later generation, or past its end)
              // never got it. Anything unplaceable, or older (a PES cut by a title-byte jump), is
              // judged, as before D5.
              int64_t start;
              uint32_t gen;
              const bool stale = it->second.end >= 0 && TitleBytePos(m_pkt.pkt.pos, start, gen) &&
                                 (gen > it->second.gen || (gen == it->second.gen && start > it->second.end));
              if (!stale)
              {
                drop = !CutByGlidedSeam(m_pkt.pkt.pos, it->second);
                if (!drop)
                  CLog::Log(LOGDEBUG,
                            "CDVDDemuxFFmpeg::Read - corrupt flag from a glided seam's "
                            "continuity restart, kept: stream:{} dts:{} (flag reached on dts:{})",
                            idx, m_pkt.pkt.dts, it->second.flaggedDts);
              }
              m_corruptPes.erase(it);
            }
            // a packet can both be a flagged PES's frame (judged above) and carry the next flag
            if (flagged)
            {
              if (idx >= 0 && static_cast<unsigned int>(idx) < m_pFormatContext->nb_streams &&
                  ParserReturnsLate(m_pFormatContext->streams[idx]))
              {
                CorruptPes pes{-1, 0, m_pkt.pkt.dts};
                // ffmpeg's read position now: the flagged PES ends before it
                TitleBytePos(m_ioContext ? avio_tell(m_ioContext) : -1, pes.end, pes.gen);
                m_corruptPes[idx] = pes; // this frame precedes the flagged PES: delivered
              }
              else
                drop = true; // the flag is on its own PES (no parser, or one that is not late)
            }
          }
          if (drop)
          {
            CLog::Log(LOGWARNING,
                      "CDVDDemuxFFmpeg::Read - dropping corrupt PES at BD splice: "
                      "stream:{} dts:{} size:{}",
                      idx, m_pkt.pkt.dts, m_pkt.pkt.size);
            m_pkt.result = -1;
            av_packet_unref(&m_pkt.pkt);
            bReturnEmpty = true;
            corruptDropped = true;
          }
        }
      }

      if (m_pkt.result == AVERROR(EINTR) || m_pkt.result == AVERROR(EAGAIN))
      {
        // timeout, probably no real error, return empty packet
        bReturnEmpty = true;
        timedOut = true;
      }
      else if (m_pkt.result == AVERROR_EOF)
      {
      }
      else if (m_pkt.result < 0)
      {
        if (!corruptDropped)
          Flush();
      }
      // check size and stream index for being in a valid range
      else if (m_pkt.pkt.size < 0 || m_pkt.pkt.stream_index < 0 ||
               m_pkt.pkt.stream_index >= (int)m_pFormatContext->nb_streams)
      {
        // XXX, in some cases ffmpeg returns a negative packet size
        if (m_pFormatContext->pb && !m_pFormatContext->pb->eof_reached)
        {
          CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::Read() no valid packet");
          bReturnEmpty = true;
          Flush();
        }
        else
          CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::Read() returned invalid packet and eof reached");

        m_pkt.result = -1;
        av_packet_unref(&m_pkt.pkt);
      }
      else
      {
        ParsePacket(&m_pkt.pkt);

        if (IsProgramChange())
        {
          CLog::Log(LOGINFO, "CDVDDemuxFFmpeg::Read() stream change");
          av_dump_format(m_pFormatContext, 0, CURL::GetRedacted(m_pInput->GetFileName()).c_str(),
                         0);

          // update streams
          CreateStreams(m_program);

          pPacket = CDVDDemuxUtils::AllocateDemuxPacket(0);
          pPacket->iStreamId = DMX_SPECIALID_STREAMCHANGE;
          pPacket->demuxerId = GetDemuxerId();

          return pPacket;
        }

        AVStream* stream = m_pFormatContext->streams[m_pkt.pkt.stream_index];

        if (IsTransportStreamReady())
        {
          // libavformat is confused by the interleaved SSIF.
          if ((!m_pSSIF || m_pSSIF->IsBluRay()) && m_program != UINT_MAX)
          {
            /* check so packet belongs to selected program */
            for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes;
                 i++)
            {
              if (m_pkt.pkt.stream_index ==
                  (int)m_pFormatContext->programs[m_program]->stream_index[i])
              {
                pPacket = CDVDDemuxUtils::AllocateDemuxPacket(m_pkt.pkt.size);
                break;
              }
            }

            if (!pPacket)
              bReturnEmpty = true;
          }
          else
            pPacket = CDVDDemuxUtils::AllocateDemuxPacket(m_pkt.pkt.size);
        }
        else
          bReturnEmpty = true;

        if (pPacket)
        {
          if (m_bAVI && stream->codecpar && stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
          {
            // AVI's always have borked pts, specially if m_pFormatContext->flags includes
            // AVFMT_FLAG_GENPTS so always use dts
            m_pkt.pkt.pts = AV_NOPTS_VALUE;
          }

          // copy contents into our own packet
          pPacket->iSize = m_pkt.pkt.size;

          // maybe we can avoid a memcpy here by detecting where pkt.destruct is pointing too?
          if (m_pkt.pkt.data)
            memcpy(pPacket->pData, m_pkt.pkt.data, pPacket->iSize);

          pPacket->pts =
              ConvertTimestamp(m_pkt.pkt.pts, stream->time_base.den, stream->time_base.num);
          pPacket->dts =
              ConvertTimestamp(m_pkt.pkt.dts, stream->time_base.den, stream->time_base.num);
          if (m_pkt.pkt.dts != AV_NOPTS_VALUE && stream->time_base.num == 1 &&
              stream->time_base.den == 90000)
            pPacket->rawDts = m_pkt.pkt.dts;
          pPacket->duration = DVD_SEC_TO_TIME((double)m_pkt.pkt.duration * stream->time_base.num /
                                              stream->time_base.den);

          CDVDDemuxUtils::StoreSideData(pPacket, &m_pkt.pkt);

          CDVDInputStream::IDisplayTime* inputStream = m_pInput->GetIDisplayTime();
          if (inputStream)
          {
            int dispTime = inputStream->GetTime();
            if (m_displayTime != dispTime)
            {
              m_displayTime = dispTime;
              if (pPacket->dts != DVD_NOPTS_VALUE)
              {
                m_dtsAtDisplayTime = pPacket->dts;
              }
            }
            if (m_dtsAtDisplayTime != DVD_NOPTS_VALUE && pPacket->dts != DVD_NOPTS_VALUE)
            {
              pPacket->dispTime = m_displayTime;
              pPacket->dispTime += DVD_TIME_TO_MSEC(pPacket->dts - m_dtsAtDisplayTime);
            }
          }

          // used to guess streamlength
          if (pPacket->dts != DVD_NOPTS_VALUE &&
              (pPacket->dts > m_currentPts || m_currentPts == DVD_NOPTS_VALUE))
            m_currentPts = pPacket->dts;
          else if (pPacket->pts != DVD_NOPTS_VALUE &&
              (pPacket->pts > m_currentPts || m_currentPts == DVD_NOPTS_VALUE))
            m_currentPts = pPacket->pts;

          // store internal id until we know the continuous id presented to player
          // the stream might not have been created yet
          pPacket->iStreamId = m_pkt.pkt.stream_index;
          pPacket->filePos = m_pkt.pkt.pos;
          if (!m_softTelecine.empty())
            CheckSoftTelecine(m_pkt.pkt);
          int64_t streamPos;
          uint32_t streamGen;
          if (TitleBytePos(m_pkt.pkt.pos, streamPos, streamGen))
          {
            pPacket->streamPos = streamPos;
            pPacket->streamGen = streamGen;
          }
        }
        if (!keep)
        {
          m_pkt.result = -1;
          av_packet_unref(&m_pkt.pkt);
        }
      }
    }
  } // end of lock scope
  if (bReturnEmpty && !pPacket)
  {
    pPacket = CDVDDemuxUtils::AllocateDemuxPacket(0);
    pPacket->m_inputDropped = !timedOut;
  }

  if (!pPacket)
    return nullptr;

  // check streams, can we make this a bit more simple?
  if (pPacket->iStreamId >= 0)
  {
    CDemuxStream* stream = GetStream(pPacket->iStreamId);
    if (!stream ||
        stream->pPrivate != m_pFormatContext->streams[pPacket->iStreamId] ||
        stream->codec != m_pFormatContext->streams[pPacket->iStreamId]->codecpar->codec_id)
    {
      // content has changed, or stream did not yet exist
      if (stream && m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY))
        CLog::Log(LOGWARNING,
                  "CDVDDemuxFFmpeg::Read - BDCHG stream {} pid {:#06x} re-added: codec {} -> {}, "
                  "private {}",
                  pPacket->iStreamId, stream->dvdNavId, static_cast<int>(stream->codec),
                  static_cast<int>(
                      m_pFormatContext->streams[pPacket->iStreamId]->codecpar->codec_id),
                  stream->pPrivate == m_pFormatContext->streams[pPacket->iStreamId] ? "same"
                                                                                     : "new");
      stream = AddStream(pPacket->iStreamId);
    }
    // we already check for a valid m_streams[pPacket->iStreamId] above
    else if (stream->type == StreamType::AUDIO)
    {
      CDemuxStreamAudioFFmpeg* audiostream = dynamic_cast<CDemuxStreamAudioFFmpeg*>(stream);
      int codecparChannels =
          m_pFormatContext->streams[pPacket->iStreamId]->codecpar->ch_layout.nb_channels;
      if (audiostream && (audiostream->iChannels != codecparChannels ||
                          audiostream->iSampleRate !=
                              m_pFormatContext->streams[pPacket->iStreamId]->codecpar->sample_rate))
      {
        // content has changed
        stream = AddStream(pPacket->iStreamId);
      }
    }
    else if (stream->type == StreamType::VIDEO)
    {
      if (static_cast<CDemuxStreamVideo*>(stream)->iWidth != m_pFormatContext->streams[pPacket->iStreamId]->codecpar->width ||
          static_cast<CDemuxStreamVideo*>(stream)->iHeight != m_pFormatContext->streams[pPacket->iStreamId]->codecpar->height ||
         (stream->disabled && stream->extraData.GetSize() !=
          static_cast<unsigned int>(m_pFormatContext->streams[pPacket->iStreamId]->codecpar->extradata_size)))
      {
        // content has changed
        if (m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY))
          CLog::Log(LOGWARNING,
                    "CDVDDemuxFFmpeg::Read - BDCHG video stream {} pid {:#06x} re-added: {}x{} -> "
                    "{}x{}, dual {} el {}",
                    pPacket->iStreamId, stream->dvdNavId,
                    static_cast<CDemuxStreamVideo*>(stream)->iWidth,
                    static_cast<CDemuxStreamVideo*>(stream)->iHeight,
                    m_pFormatContext->streams[pPacket->iStreamId]->codecpar->width,
                    m_pFormatContext->streams[pPacket->iStreamId]->codecpar->height,
                    static_cast<CDemuxStreamVideo*>(stream)->isDualStream,
                    static_cast<CDemuxStreamVideo*>(stream)->isELStream);
        stream = AddStream(pPacket->iStreamId);
      }
      if (stream && stream->codec == AV_CODEC_ID_H264)
        pPacket->recoveryPoint = m_seekToKeyFrame;
      m_seekToKeyFrame = false;
    }
    if (stream && m_pSSIF)
    {
      pPacket = m_pSSIF->AddPacket(pPacket);
      if (stream->type == StreamType::DATA && stream->codec == AV_CODEC_ID_H264_MVC && pPacket->iSize)
        stream = GetStream(pPacket->iStreamId);
    }
    if (!stream)
    {
      CDVDDemuxUtils::FreeDemuxPacket(pPacket);
      pPacket = CDVDDemuxUtils::AllocateDemuxPacket(0);
      pPacket->m_inputDropped = true;
      return pPacket;
    }

    pPacket->iStreamId = stream->uniqueId;
    pPacket->demuxerId = GetDemuxerId();
    if (stream->type == StreamType::VIDEO)
    {
      // NOTE: a leading EL packet (before the first BL) is legitimate on
      // dual-stream discs - windowed playitem entries and seeks deliver the
      // EL access unit of the target frame ahead of the BL IDR. The codec's
      // dts-matched BL/EL pairing discards true orphans; do not re-add a
      // "drop EL before first BL" gate here (upstream removed theirs too).
      pPacket->isDualStream = static_cast<CDemuxStreamVideo*>(stream)->isDualStream;
      pPacket->isELPackage = static_cast<CDemuxStreamVideo*>(stream)->isELStream;
    }
  }
  return pPacket;
}

DemuxPacket* CDVDDemuxFFmpeg::Read()
{
  return ReadInternal(false);
}

bool CDVDDemuxFFmpeg::SeekTime(double time, bool backwards, double* startpts)
{
  bool hitEnd = false;

  if (!m_pInput)
    return false;

  if (time < 0)
  {
    time = 0;
    hitEnd = true;
  }

  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);
  ClearPreRead();

  CDVDInputStream::IPosTime* ist = m_pInput->GetIPosTime();
  if (ist)
  {
    if (!ist->PosTime(static_cast<int>(time)))
      return false;

    if (startpts)
      *startpts = DVD_NOPTS_VALUE;

    Flush();

    return true;
  }
  else if (m_pSSIF)
    m_pSSIF->Flush();

  if (!m_pInput->Seek(0, DVDSTREAM_SEEK_POSSIBLE) && !m_pInput->IsStreamType(DVDSTREAM_TYPE_FFMPEG))
  {
    CLog::Log(LOGDEBUG, "{} - input stream reports it is not seekable", __FUNCTION__);
    return false;
  }

  int64_t seek_pts = (int64_t)time * (AV_TIME_BASE / 1000);
  bool ismp3 = m_pFormatContext->iformat && (strcmp(m_pFormatContext->iformat->name, "mp3") == 0);

  if (m_checkTransportStream)
  {
    XbmcThreads::EndTime<> timer(1000ms);

    while (!IsTransportStreamReady())
    {
      DemuxPacket* pkt = Read();
      if (pkt)
        CDVDDemuxUtils::FreeDemuxPacket(pkt);
      else
        KODI::TIME::Sleep(10ms);
      m_pkt.result = -1;
      av_packet_unref(&m_pkt.pkt);

      if (m_pSSIF)
        m_pSSIF->Flush();

      if (timer.IsTimePast())
      {
        CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::{} - Timed out waiting for video to be ready",
                  __FUNCTION__);
        return false;
      }
    }

    AVStream* st = m_pFormatContext->streams[m_seekStream];
    seek_pts = av_rescale(static_cast<int64_t>(m_startTime + time / 1000), st->time_base.den,
                          st->time_base.num);
  }
  else if (m_pFormatContext->start_time != (int64_t)AV_NOPTS_VALUE && !ismp3 && !m_bSup)
    seek_pts += m_pFormatContext->start_time;

  int ret;
  {
    std::unique_lock lock(m_critSection);

    // mp3 and .sup get no start_time added to seek_pts above, so the threshold has none either
    int64_t starttime = (ismp3 || m_bSup) ? 0 : m_pFormatContext->start_time;
    if (m_checkTransportStream)
    {
      AVStream* st = m_pFormatContext->streams[m_seekStream];
      starttime =
          av_rescale(static_cast<int64_t>(m_startTime), st->time_base.num, st->time_base.den);
    }

    // an unknown timing is AV_NOPTS_VALUE, i.e. INT64_MIN, and would put the threshold
    // below every possible target
    const bool timingsKnown =
        m_pFormatContext->duration > 0 && starttime != static_cast<int64_t>(AV_NOPTS_VALUE);
    const bool beyondEof = timingsKnown && seek_pts >= (m_pFormatContext->duration + starttime);

    // a duration derived from the bitrate undershoots on VBR content, so it is no boundary
    // to decide a seek on
    const bool durationIsMeasured =
        m_pFormatContext->duration_estimation_method != AVFMT_DURATION_FROM_BITRATE;

    // past the end there is no index entry to seek to, so av_seek_frame() scans the rest of
    // the file packet by packet before failing - minutes on a network source. The outcome is
    // known here, so skip it. Not for transport streams (target in ticks vs duration in
    // AV_TIME_BASE units) or realtime sources (the file may have grown past its duration).
    const bool skipSeek =
        beyondEof && durationIsMeasured && !m_checkTransportStream && !m_pInput->IsRealtime();

    // A seek into a corrupt or truncated file can have ffmpeg scanning forever
    // looking for a usable point. Bound it, but only when the user has opted in.
    const bool detectBroken = OUTPUT::CSettingsMirror::Get().GetBool(
        CSettings::SETTING_COREELEC_DETECT_BROKEN_FILES);
    const int64_t seekReadBytesStart = m_sourceReadBytes;

    if (skipSeek)
    {
      CLog::Log(LOGDEBUG,
                "CDVDDemuxFFmpeg::{} - target {} is past the end of the stream, skipping the seek",
                __FUNCTION__, seek_pts);
      ret = -1;
    }
    else
    {
      if (detectBroken)
        m_timeout.Set(15s);

      ret = av_seek_frame(m_pFormatContext, m_seekStream, seek_pts,
                          backwards ? AVSEEK_FLAG_BACKWARD : 0);
    }

    if (detectBroken)
    {
      m_timeout.SetInfinite();

      if (ret == AVERROR_EXIT)
      {
        // How far it got is the discriminator. Having chewed through megabytes
        // without finding a seek point means the content is unusable; having read
        // nothing means the source is slow or asleep, which is not our business.
        if (m_sourceReadBytes - seekReadBytesStart >= BROKEN_SOURCE_MIN_SCAN_BYTES)
        {
          CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::SeekTime - seek scanned {} MiB in 15s without "
                              "completing; treating the source as broken",
                    (m_sourceReadBytes - seekReadBytesStart) / (1024 * 1024));
          m_brokenFileDetected = true;
        }
        else
        {
          CLog::Log(LOGWARNING, "CDVDDemuxFFmpeg::SeekTime - seek did not complete within 15s but "
                                "made no read progress; treating as stalled I/O, not a broken file");
        }
      }
    }

    // a .sup target can lie before the first packet, where a backward seek fails
    if (ret < 0 && m_bSup && seek_pts < m_pFormatContext->start_time)
      ret = av_seek_frame(m_pFormatContext, m_seekStream, seek_pts, 0);

    if (ret < 0)
    {
      // demuxer can return failure, if seeking behind eof
      if (beyondEof)
      {
        // force eof
        // files of realtime streams may grow
        if (!m_pInput->IsRealtime())
          m_pInput->Close();
        else
          ret = 0;
      }
      else if (m_pInput->IsEOF())
        ret = 0;
    }

    if (ret >= 0)
    {
      if (!(m_pFormatContext->iformat->flags & AVFMT_NOTIMESTAMPS))
        m_seekToKeyFrame = true;
      m_currentPts = DVD_NOPTS_VALUE;
    }
  }

  if (ret >= 0)
  {
    XbmcThreads::EndTime<> timer(1000ms);
    while (m_currentPts == DVD_NOPTS_VALUE && !timer.IsTimePast())
    {
      m_pkt.result = -1;
      av_packet_unref(&m_pkt.pkt);

      DemuxPacket* pkt = ReadInternal(true);
      if (!pkt)
      {
        KODI::TIME::Sleep(10ms);
        continue;
      }
      CDVDDemuxUtils::FreeDemuxPacket(pkt);
    }
  }

  if (m_currentPts == DVD_NOPTS_VALUE)
    CLog::Log(LOGDEBUG, "{} - unknown position after seek", __FUNCTION__);
  else
    CLog::Log(LOGDEBUG, "{} - seek ended up on time {}", __FUNCTION__,
              (int)(m_currentPts / DVD_TIME_BASE * 1000));

  // in this case the start time is requested time
  if (startpts)
    *startpts = DVD_MSEC_TO_TIME(time);

  if (ret >= 0)
  {
    if (!hitEnd)
      return true;
    else
      return false;
  }
  else
    return false;
}

bool CDVDDemuxFFmpeg::SeekByte(int64_t pos)
{
  std::unique_lock lock(m_critSection);
  int ret = av_seek_frame(m_pFormatContext, -1, pos, AVSEEK_FLAG_BYTE);

  if (ret >= 0)
    m_currentPts = DVD_NOPTS_VALUE;

  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);
  ClearPreRead();

  return (ret >= 0);
}

int CDVDDemuxFFmpeg::GetStreamLength()
{
  if (!m_pFormatContext)
    return 0;

  if (m_pFormatContext->duration < 0 ||
      m_pFormatContext->duration == AV_NOPTS_VALUE)
    return 0;

  return (int)(m_pFormatContext->duration / (AV_TIME_BASE / 1000));
}

/**
 * @brief Finds stream based on unique id
 */
CDemuxStream* CDVDDemuxFFmpeg::GetStream(int iStreamId) const
{
  auto it = m_streams.find(iStreamId);
  if (it != m_streams.end())
    return it->second;

  return nullptr;
}

std::vector<CDemuxStream*> CDVDDemuxFFmpeg::GetStreams() const
{
  std::vector<CDemuxStream*> streams;

  streams.reserve(m_streams.size());
  for (auto& iter : m_streams)
    streams.push_back(iter.second);

  return streams;
}

int CDVDDemuxFFmpeg::GetNrOfStreams() const
{
  return static_cast<int>(m_streams.size());
}

int CDVDDemuxFFmpeg::GetPrograms(std::vector<ProgramInfo>& programs)
{
  programs.clear();
  if (!m_pFormatContext || m_pFormatContext->nb_programs <= 1)
    return 0;

  for (unsigned int i = 0; i < m_pFormatContext->nb_programs; i++)
  {
    std::ostringstream os;
    ProgramInfo prog;
    prog.id = i;
    os << i;
    prog.name = os.str();
    if (i == m_program)
      prog.playing = true;

    if (!m_pFormatContext->programs[i]->metadata)
      continue;

    AVDictionaryEntry* tag = av_dict_get(m_pFormatContext->programs[i]->metadata, "", nullptr, AV_DICT_IGNORE_SUFFIX);
    while (tag)
    {
      os << " - " << tag->key << ": " << tag->value;
      tag = av_dict_get(m_pFormatContext->programs[i]->metadata, "", tag, AV_DICT_IGNORE_SUFFIX);
    }
    prog.name = os.str();
    programs.push_back(prog);
  }
  return static_cast<int>(programs.size());
}

void CDVDDemuxFFmpeg::SetProgram(int progId)
{
  m_newProgram = progId;
}

double CDVDDemuxFFmpeg::SelectAspect(AVStream* st, bool& forced)
{
  // trust matroska container
  if (m_bMatroska && st->sample_aspect_ratio.num != 0)
  {
    forced = true;
    double dar = av_q2d(st->sample_aspect_ratio);
    // for stereo modes, use codec aspect ratio
    AVDictionaryEntry* entry = av_dict_get(st->metadata, "stereo_mode", NULL, 0);
    // A zero width would make the left_right divisor below 0.0 and hand back an
    // infinite aspect; codecpar dimensions are not guaranteed populated here, which
    // is why the caller checks height before using this result.
    if (entry && st->codecpar->width > 0 && st->codecpar->height > 0)
    {
      if (strcmp(entry->value, "left_right") == 0 || strcmp(entry->value, "right_left") == 0)
        dar /= ((st->codecpar->width <= 1920.0 ? (st->codecpar->width * 2) : st->codecpar->width) / 1920.0);
      else if (strcmp(entry->value, "top_bottom") == 0 || strcmp(entry->value, "bottom_top") == 0)
        dar *= ((st->codecpar->height <= 1080.0 ? (st->codecpar->height * 2) : st->codecpar->height) / 1080.0);
    }
    return dar;
  }

  /* if stream aspect is 1:1 or 0:0 use codec aspect */
  if ((st->sample_aspect_ratio.den == 1 || st->sample_aspect_ratio.den == 0) &&
     (st->sample_aspect_ratio.num == 1 || st->sample_aspect_ratio.num == 0) &&
      st->codecpar->sample_aspect_ratio.num != 0)
  {
    forced = false;
    return av_q2d(st->codecpar->sample_aspect_ratio);
  }

  if (st->sample_aspect_ratio.num != 0)
  {
    forced = true;
    return av_q2d(st->sample_aspect_ratio);
  }

  forced = false;
  return 0.0;
}

void CDVDDemuxFFmpeg::CreateStreams(unsigned int program)
{
  // The dual-layer DV state is derived from the stream LAYOUT, so it cannot
  // outlive a rebuild of that layout. Open() already clears it, but this
  // function is also reached from Read() on a mid-session program change,
  // which Blu-ray explicitly exercises when the playlist switches. Left set,
  // a profile-7 dual-layer title followed by a single-layer or non-DV
  // playlist keeps tagging packets isDualStream while nothing is ever tagged
  // as the enhancement layer, so every frame is held back waiting for a
  // partner that cannot arrive - no picture, and the queue grows until the
  // system OOM-kills Kodi. AddStream re-derives both below.
  m_dv_dual_stream = false;

  // changes must keep increasing across rebuilds; consumers detect a rebuild by comparing values
  std::map<int, int> prevChanges;
  for (const auto& [streamIdx, stream] : m_streams)
    prevChanges[streamIdx] = stream->changes;

  // only carries on the rebuild path; on Open() m_streams is empty and there is nothing to carry
  const auto addStreamKeepingChanges = [this, &prevChanges](int streamIdx)
  {
    CDemuxStream* stream = AddStream(streamIdx);
    if (!stream)
      return;

    if (const auto it = prevChanges.find(streamIdx); it != prevChanges.end())
      stream->changes = it->second + 1;
  };

  DisposeStreams();

  // add the ffmpeg streams to our own stream map
  if (m_pFormatContext->nb_programs)
  {
    // check if desired program is available
    if (program < m_pFormatContext->nb_programs)
    {
      m_program = program;
      m_streamsInProgram = m_pFormatContext->programs[program]->nb_stream_indexes;
      m_pFormatContext->programs[program]->discard = AVDISCARD_NONE;
    }
    else
      m_program = UINT_MAX;

    // look for first non empty stream and discard nonselected programs
    for (unsigned int i = 0; i < m_pFormatContext->nb_programs; i++)
    {
      if (m_program == UINT_MAX && m_pFormatContext->programs[i]->nb_stream_indexes > 0)
      {
        m_program = i;
      }

      if (i != m_program)
        m_pFormatContext->programs[i]->discard = AVDISCARD_ALL;
    }
    if (m_program != UINT_MAX)
    {
      m_pFormatContext->programs[m_program]->discard = AVDISCARD_NONE;

      // add streams from selected program
      for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes; i++)
      {
        int streamIdx = m_pFormatContext->programs[m_program]->stream_index[i];
        m_pFormatContext->streams[streamIdx]->discard = AVDISCARD_NONE;
        addStreamKeepingChanges(streamIdx);
      }

      // discard all unneeded streams
      for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
      {
        m_pFormatContext->streams[i]->discard = AVDISCARD_NONE;
        if (GetStream(i) == nullptr)
          m_pFormatContext->streams[i]->discard = AVDISCARD_ALL;
      }
    }
  }
  else
    m_program = UINT_MAX;

  // if there were no programs or they were all empty, add all streams
  if (m_program == UINT_MAX)
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
      addStreamKeepingChanges(static_cast<int>(i));
  }

  ComputePreferredVideoStream();
}

void CDVDDemuxFFmpeg::ComputePreferredVideoStream()
{
  m_dv_preferred_video_stream = -1;

  // A profile-7 dual-layer title is one picture carried in two streams, not two
  // versions of the picture to choose between - never override the pairing.
  if (m_dv_dual_stream || !m_pFormatContext)
    return;

  // With the Dolby Vision core out of the picture there is no format to prefer:
  // leave the container's own choice alone rather than acting on a setting the
  // GUI hides in that state.
  if (!aml_dv_source_engages_core())
    return;

  const auto settingsComponent = CServiceBroker::GetSettingsComponent();
  const auto settings = settingsComponent ? settingsComponent->GetSettings() : nullptr;
  if (!settings)
    return;

  const bool preferHdr10Plus =
      OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY) == 1;

  // What the preference actually asks for. "Prefer HDR10+" means an HDR10 or
  // HDR10+ picture - NOT merely "not Dolby Vision", which would also match an
  // SDR track or a Blu-ray picture-in-picture stream.
  const auto isPreferredFormat = [&preferHdr10Plus](const CDemuxStreamVideo* stream)
  {
    if (preferHdr10Plus)
      return stream->hdr_type == StreamHdrType::HDR_TYPE_HDR10 ||
             stream->hdr_type == StreamHdrType::HDR_TYPE_HDR10PLUS;
    return stream->hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION;
  };

  // Second choice, consulted only when nothing carries the preferred format: a
  // cross-compatible Dolby Vision stream (bl_signal_compatibility_id > 0) has a
  // standard HDR10 base layer, so it can stand in for HDR10+. A profile 5
  // stream cannot - its base layer is not a viewable HDR10 picture.
  const auto isAcceptableFallback = [&preferHdr10Plus](const CDemuxStreamVideo* stream)
  {
    return preferHdr10Plus && stream->hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION &&
           stream->dovi.dv_bl_signal_compatibility_id > 0;
  };

  int videoStreams = 0;
  int firstMatch = -1;
  int firstFallback = -1;
  int defaultPick = -1;
  int firstVideo = -1;

  for (const auto& [streamIdx, stream] : m_streams)
  {
    // Cover art never reaches m_streams (AddStream discards attached pictures),
    // so every video stream here is a real one.
    if (!stream || stream->type != StreamType::VIDEO)
      continue;

    const auto* video = static_cast<const CDemuxStreamVideo*>(stream);

    ++videoStreams;
    if (firstVideo < 0)
      firstVideo = video->uniqueId;
    if (defaultPick < 0 && (video->flags & StreamFlags::FLAG_DEFAULT))
      defaultPick = video->uniqueId;

    if (firstMatch < 0 && isPreferredFormat(video))
      firstMatch = video->uniqueId;
    else if (firstFallback < 0 && isAcceptableFallback(video))
      firstFallback = video->uniqueId;
  }

  // One video stream is not a choice.
  if (videoStreams < 2)
    return;

  const int wanted = firstMatch >= 0 ? firstMatch : firstFallback;
  if (wanted < 0)
    return;

  // Only override what the player would otherwise open: the first stream
  // flagged default, or the first stream when none is. Testing the flag on the
  // matched stream alone gets this wrong whenever two streams carry it.
  const int wouldOpen = defaultPick >= 0 ? defaultPick : firstVideo;
  if (wanted == wouldOpen)
    return;

  m_dv_preferred_video_stream = wanted;
  CLog::Log(LOGDEBUG, LOGVIDEO,
            "CDVDDemuxFFmpeg::ComputePreferredVideoStream: {} video streams - preferring stream {} "
            "over {} for the configured HDR format ({}{})",
            videoStreams, m_dv_preferred_video_stream, wouldOpen,
            preferHdr10Plus ? "HDR10+" : "Dolby Vision",
            firstMatch < 0 ? ", cross-compatible fallback" : "");
}

void CDVDDemuxFFmpeg::SaveProbedStreamParameters()
{
  ClearProbedStreamParameters();

  if (!m_pFormatContext)
    return;

  for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
  {
    const AVStream* st = m_pFormatContext->streams[i];
    if (!st || !st->codecpar)
      continue;

    ProbedStream probed;
    probed.codecpar.reset(avcodec_parameters_alloc());
    if (!probed.codecpar)
      continue;

    if (avcodec_parameters_copy(probed.codecpar.get(), st->codecpar) < 0)
      continue;

    probed.rFrameRate = st->r_frame_rate;
    probed.avgFrameRate = st->avg_frame_rate;
    probed.sampleAspectRatio = st->sample_aspect_ratio;
    m_probedStreams[static_cast<int>(i)] = std::move(probed);
  }
}

void CDVDDemuxFFmpeg::RestoreProbedStreamParameters()
{
  if (m_probedStreams.empty() || !m_pFormatContext)
    return;

  unsigned int restored = 0;

  for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
  {
    const auto it = m_probedStreams.find(static_cast<int>(i));
    if (it == m_probedStreams.end())
      continue;

    AVStream* st = m_pFormatContext->streams[i];
    const AVCodecParameters* probed = it->second.codecpar.get();
    if (!st || !st->codecpar || !probed)
      continue;

    if (st->codecpar->codec_type != probed->codec_type ||
        st->codecpar->codec_id != probed->codec_id)
    {
      CLog::LogF(LOGDEBUG, "stream {} changed across the re-open, keeping the current parameters",
                 i);
      continue;
    }

    if (probed->codec_type == AVMEDIA_TYPE_VIDEO && (probed->width == 0 || probed->height == 0))
    {
      CLog::LogF(LOGDEBUG, "stream {} was not fully probed, leaving it to the demuxer", i);
      continue;
    }

    // Only fill in what the re-open does not know, and never extradata or ch_layout:
    // ResetVideoStreams() clears extradata so that TransportStreamVideoState() waits for the
    // demuxer to find it again, which is what starts playback on an i-frame; a restored ch_layout
    // outlives the channel count the demuxer resets from the PMT, which IsProgramChange() then
    // reads as a change and rebuilds the streams for nothing.
    AVCodecParameters* cur = st->codecpar;

    if (cur->profile == AV_PROFILE_UNKNOWN)
      cur->profile = probed->profile;
    if (cur->level == AV_LEVEL_UNKNOWN)
      cur->level = probed->level;
    if (cur->format < 0) // AV_PIX_FMT_NONE / AV_SAMPLE_FMT_NONE
      cur->format = probed->format;
    if (cur->bit_rate == 0)
      cur->bit_rate = probed->bit_rate;
    if (cur->bits_per_coded_sample == 0)
      cur->bits_per_coded_sample = probed->bits_per_coded_sample;
    if (cur->bits_per_raw_sample == 0)
      cur->bits_per_raw_sample = probed->bits_per_raw_sample;

    if (cur->codec_type == AVMEDIA_TYPE_VIDEO)
    {
      if (cur->width == 0 || cur->height == 0)
      {
        cur->width = probed->width;
        cur->height = probed->height;
      }
      if (cur->sample_aspect_ratio.num == 0)
        cur->sample_aspect_ratio = probed->sample_aspect_ratio;
      if (cur->field_order == AV_FIELD_UNKNOWN)
        cur->field_order = probed->field_order;
      if (cur->color_range == AVCOL_RANGE_UNSPECIFIED)
        cur->color_range = probed->color_range;
      if (cur->color_primaries == AVCOL_PRI_UNSPECIFIED)
        cur->color_primaries = probed->color_primaries;
      if (cur->color_trc == AVCOL_TRC_UNSPECIFIED)
        cur->color_trc = probed->color_trc;
      if (cur->color_space == AVCOL_SPC_UNSPECIFIED)
        cur->color_space = probed->color_space;
      if (cur->chroma_location == AVCHROMA_LOC_UNSPECIFIED)
        cur->chroma_location = probed->chroma_location;

      if (st->r_frame_rate.num == 0 || st->r_frame_rate.den == 0)
        st->r_frame_rate = it->second.rFrameRate;
      if (st->avg_frame_rate.num == 0 || st->avg_frame_rate.den == 0)
        st->avg_frame_rate = it->second.avgFrameRate;
      if (st->sample_aspect_ratio.num == 0)
        st->sample_aspect_ratio = it->second.sampleAspectRatio;
    }
    else if (cur->codec_type == AVMEDIA_TYPE_AUDIO)
    {
      if (cur->sample_rate == 0)
        cur->sample_rate = probed->sample_rate;
      if (cur->block_align == 0)
        cur->block_align = probed->block_align;
      if (cur->frame_size == 0)
        cur->frame_size = probed->frame_size;
    }

    restored++;
  }

  CLog::LogF(LOGDEBUG, "restored the probed parameters of {} of {} streams after the re-open",
             restored, m_probedStreams.size());
}

void CDVDDemuxFFmpeg::ClearProbedStreamParameters()
{
  m_probedStreams.clear();
}

void CDVDDemuxFFmpeg::DisposeStreams()
{
  std::map<int, CDemuxStream*>::iterator it;
  for(it = m_streams.begin(); it != m_streams.end(); ++it)
    delete it->second;
  m_streams.clear();
  m_parsers.clear();
}

void CDVDDemuxFFmpeg::ClearDualLayerStreamFlags()
{
  // Under per-stream flags m_dv_dual_stream is no longer the kill switch it was:
  // clearing it stops further DETECTION, but a base layer already marked
  // isDualStream keeps tagging its packets, and CDVDVideoCodecAmlogic then holds
  // every frame waiting for an enhancement-layer partner that can no longer
  // arrive - no picture, and the queue grows until it is capped or Kodi is
  // OOM-killed. Tear the arrangement down on both objects, not just the member.
  for (const auto& [id, stream] : m_streams)
  {
    if (stream && stream->type == StreamType::VIDEO)
    {
      auto* vs = static_cast<CDemuxStreamVideo*>(stream);
      vs->isDualStream = false;
      vs->isELStream = false;
    }
  }
}

void CDVDDemuxFFmpeg::RemoveStream(CDemuxStream *stream)
{
  std::map<int, CDemuxStream*>::iterator it;
  for(it = m_streams.begin(); it != m_streams.end(); ++it)
  {
    if (it->second == stream)
    {
      delete it->second;
      m_streams.erase(it);
      break;
    }
  }
}

namespace
{
// Build the profile-7 dual-layer Dolby Vision configuration record by hand.
// m2ts (the Blu-ray container) carries no AV_PKT_DATA_DOVI_CONF side data - the
// record only exists in the MP4/MKV dvcC/dvvC box - so on disc there is nothing
// to copy and the stream's record stays zero-initialised. Anything that reads it
// then sees dv_profile 0 and el_present_flag false, i.e. "not dual layer".
void AMLSetProfile7DoviRecord(AVDOVIDecoderConfigurationRecord& dovi)
{
  dovi.dv_version_major = 1;
  dovi.dv_version_minor = 0;
  dovi.dv_profile = 7;
  dovi.dv_level = 6;
  dovi.rpu_present_flag = 1;
  dovi.el_present_flag = 1;
  dovi.bl_present_flag = 1;
  dovi.dv_bl_signal_compatibility_id = 6;
}
} // unnamed namespace

CDemuxStream* CDVDDemuxFFmpeg::AddStream(int streamIdx)
{
  AVStream* pStream = m_pFormatContext->streams[streamIdx];
  if (pStream && pStream->discard != AVDISCARD_ALL)
  {
    // Video (mp4) from GoPro cameras can have a 'meta' track used for a file repair containing
    // 'fdsc' data, this is also called the SOS track.
    if (pStream->codecpar->codec_tag == MKTAG('f','d','s','c'))
    {
      CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding fdsc stream");
      pStream->discard = AVDISCARD_ALL;
      return nullptr;
    }

    // FFmpeg adds the image attachments as video streams
    if ((pStream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0)
    {
      CLog::LogF(LOGDEBUG, "discarding image attachment");
      pStream->discard = AVDISCARD_ALL;
      return nullptr;
    }

    CDemuxStream* stream = nullptr;

    switch (pStream->codecpar->codec_type)
    {
      case AVMEDIA_TYPE_AUDIO:
      {
        CDemuxStreamAudioFFmpeg* st = new CDemuxStreamAudioFFmpeg(pStream);
        stream = st;
        int codecparChannels = pStream->codecpar->ch_layout.nb_channels;
        int codecparChannelLayout = pStream->codecpar->ch_layout.u.mask;
        st->iChannels = codecparChannels;
        st->iChannelLayout = codecparChannelLayout;
        st->iSampleRate = pStream->codecpar->sample_rate;
        st->iBlockAlign = pStream->codecpar->block_align;

        // Read bitrate from BPS tag for MKVs missing bitrate info in stream header
        if (pStream->codecpar->bit_rate == 0 && av_dict_get(pStream->metadata, "BPS", NULL, 0))
        {
          st->iBitRate = static_cast<int>(
              strtol(av_dict_get(pStream->metadata, "BPS", NULL, 0)->value, NULL, 10));
        }
        else
        {
          st->iBitRate = static_cast<int>(pStream->codecpar->bit_rate);
        }
        st->iBitsPerSample = pStream->codecpar->bits_per_raw_sample;
        char buf[32] = {};
        // https://github.com/FFmpeg/FFmpeg/blob/6ccc3989d15/doc/APIchanges#L50-L53
        av_channel_layout_describe(&pStream->codecpar->ch_layout, buf, sizeof(buf));
        st->m_channelLayoutName = buf;
        if (st->iBitsPerSample == 0)
          st->iBitsPerSample = pStream->codecpar->bits_per_coded_sample;

        if (av_dict_get(pStream->metadata, "title", NULL, 0))
          st->m_description = av_dict_get(pStream->metadata, "title", NULL, 0)->value;

        break;
      }
      case AVMEDIA_TYPE_VIDEO:
      {
        if (pStream->codecpar->codec_id == AV_CODEC_ID_H264_MVC)
        {
          stream = new CDemuxStream();
          stream->type = StreamType::DATA;
          stream->disabled = true;
          pStream->codecpar->codec_type = AVMEDIA_TYPE_DATA;
          break;
        }
        CDemuxStreamVideoFFmpeg* st = new CDemuxStreamVideoFFmpeg(pStream);
        stream = st;
        if (strcmp(m_pFormatContext->iformat->name, "flv") == 0)
          st->bVFR = true;
        else
          st->bVFR = false;

        // never trust pts in avi files with h264.
        if (m_bAVI &&
           (pStream->codecpar->codec_id == AV_CODEC_ID_H264 ||
            pStream->codecpar->codec_id == AV_CODEC_ID_H264_MVC))
          st->bPTSInvalid = true;

        AVRational frameRate = av_guess_frame_rate(m_pFormatContext, pStream, nullptr);

        // av_guess_frame_rate prefers r_frame_rate, which is the peak rate for VFR
        // content; average fps is more accurate where the container provides it
        if (m_bMatroska && pStream->avg_frame_rate.num > 0 && pStream->avg_frame_rate.den > 0)
          frameRate = pStream->avg_frame_rate;

        if (frameRate.num > 0 && frameRate.den > 0)
        {
          st->iFpsRate = frameRate.num;
          st->iFpsScale = frameRate.den;
        }

        st->interlaced = pStream->codecpar->field_order == AV_FIELD_TT ||
                         pStream->codecpar->field_order == AV_FIELD_BB ||
                         pStream->codecpar->field_order == AV_FIELD_TB ||
                         pStream->codecpar->field_order == AV_FIELD_BT;

        // Statistics can disambiguate whole-ms DefaultDuration values such as
        // 42ms (23.976 or 24 fps). This is an initial rate estimate, not a CFR test;
        // bVFR does not identify variable-rate Matroska streams here.
        if (m_bMatroska && pStream->codecpar->field_order == AV_FIELD_PROGRESSIVE)
        {
          const AVDictionaryEntry* statFrames =
              av_dict_get(pStream->metadata, "NUMBER_OF_FRAMES", nullptr, AV_DICT_IGNORE_SUFFIX);
          const AVDictionaryEntry* statDuration =
              av_dict_get(pStream->metadata, "DURATION", nullptr, AV_DICT_IGNORE_SUFFIX);
          if (statFrames && statDuration)
          {
            const double statsFps =
                CDVDDemuxUtils::FrameRateFromStatistics(statFrames->value, statDuration->value);
            const int declaredRate = st->iFpsRate;
            const int declaredScale = st->iFpsScale;
            if (CDVDDemuxUtils::SnapMsQuantisedFrameRate(st->iFpsRate, st->iFpsScale, statsFps))
              CLog::Log(LOGINFO,
                        "CDVDDemuxFFmpeg::AddStream - stream {}: correcting ms-quantised fps "
                        "{}/{} to {}/{} (statistics fps: {:.3f})",
                        pStream->index, declaredRate, declaredScale, st->iFpsRate, st->iFpsScale,
                        statsFps);
          }
        }

        st->iWidth = pStream->codecpar->width;
        st->iHeight = pStream->codecpar->height;
        st->fAspect = SelectAspect(pStream, st->bForcedAspect);
        if (pStream->codecpar->height)
          st->fAspect *= (double)pStream->codecpar->width / pStream->codecpar->height;
        st->iOrientation = 0;
        st->iBitsPerPixel = pStream->codecpar->bits_per_coded_sample;

        // Read bitrate from BPS tag for MKVs missing bitrate info in stream header
        if (pStream->codecpar->bit_rate == 0 && av_dict_get(pStream->metadata, "BPS", NULL, 0))
        {
          st->iBitRate = static_cast<int>(
              strtol(av_dict_get(pStream->metadata, "BPS", NULL, 0)->value, NULL, 10));
        }
        else
        {
          st->iBitRate = static_cast<int>(pStream->codecpar->bit_rate);
        }
        st->bitDepth = 8;
        const AVPixFmtDescriptor* desc =
            av_pix_fmt_desc_get(static_cast<AVPixelFormat>(pStream->codecpar->format));
        if (desc != nullptr)
          st->bitDepth = desc->comp[0].depth;

        st->colorPrimaries = pStream->codecpar->color_primaries;
        st->colorSpace = pStream->codecpar->color_space;
        st->colorTransferCharacteristic = pStream->codecpar->color_trc;
        st->colorRange = pStream->codecpar->color_range;
        st->chromaLocation = pStream->codecpar->chroma_location;
        st->hdr_type = DetermineHdrType(pStream);

#ifdef HAVE_LIBBLURAY
        // Disc-authoritative frame rate, VC-1 only: ffmpeg reports progressive
        // VC-1 in m2ts at twice its frame rate (Star Trek S2: 48000/1001 for a
        // 23.976 stream). The decoder, renderer and display mode all start
        // from that, and CalcFrameRate's correction ~6 s in re-locks the TV
        // mid-clip. Correct only that exact doubling, on a progressive format.
        if (m_pInput && m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY) &&
            pStream->codecpar->codec_id == AV_CODEC_ID_VC1 && st->iFpsRate > 0 &&
            st->iFpsScale > 0)
        {
          int discRate = 0;
          int discScale = 0;
          bool progressive = false;
          const bool known =
              std::static_pointer_cast<CDVDInputStreamBluray>(m_pInput)->GetDiscVideoFrameRate(
                  pStream->id, discRate, discScale, progressive);
          // every VC-1 disc stream, so a field log tells 1080i from 1080p
          CLog::Log(LOGINFO,
                    "CDVDDemuxFFmpeg::AddStream - pid {:#06x}: VC-1, playlist {} {}/{}, "
                    "demuxer {}/{}",
                    pStream->id, !known ? "unknown" : progressive ? "progressive" : "interlaced",
                    discRate, discScale, st->iFpsRate, st->iFpsScale);
          if (known && progressive)
          {
            const double demuxFps = static_cast<double>(st->iFpsRate) / st->iFpsScale;
            const double discFps = static_cast<double>(discRate) / discScale;
            if (std::abs(demuxFps - 2.0 * discFps) < 0.01)
            {
              CLog::Log(LOGINFO,
                        "CDVDDemuxFFmpeg::AddStream - pid {:#06x}: VC-1 reported at {}/{}, "
                        "twice the playlist's {}/{} - using the playlist rate",
                        pStream->id, st->iFpsRate, st->iFpsScale, discRate, discScale);
              st->iFpsRate = discRate;
              st->iFpsScale = discScale;
            }
          }
        }

        // Disc-authoritative HDR metadata: the BD playlist STN tables state
        // per-PID dynamic range (the DV extension stream table and the
        // per-stream HDR10+ flag) that ffmpeg cannot always infer from the
        // bitstream. Promote only - never demote what ffmpeg detected. DV
        // promotion mirrors DetermineHdrType's 0x1015 heuristic gate on
        // aml_dolby_vision_enabled(), but keyed on the disc's own table
        // instead of a hardcoded PID.
        if (m_pInput && m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY))
        {
          bool discDV = false;
          bool discHdrPlus = false;
          if (std::static_pointer_cast<CDVDInputStreamBluray>(m_pInput)
                  ->GetDiscStreamHdrMetadata(pStream->id, discDV, discHdrPlus))
          {
            if (discDV && st->hdr_type != StreamHdrType::HDR_TYPE_DOLBYVISION &&
                aml_dv_source_engages_core())
            {
              CLog::Log(LOGINFO,
                        "CDVDDemuxFFmpeg::AddStream - pid {:#06x}: playlist STN lists Dolby "
                        "Vision, promoting demuxer-detected hdr type {}",
                        pStream->id, static_cast<int>(st->hdr_type));
              st->hdr_type = StreamHdrType::HDR_TYPE_DOLBYVISION;
            }
            else if (discHdrPlus && st->hdr_type == StreamHdrType::HDR_TYPE_HDR10)
            {
              CLog::Log(LOGINFO,
                        "CDVDDemuxFFmpeg::AddStream - pid {:#06x}: playlist STN flags HDR10+, "
                        "promoting HDR10",
                        pStream->id);
              st->hdr_type = StreamHdrType::HDR_TYPE_HDR10PLUS;
            }
          }
        }
#endif

        // https://github.com/FFmpeg/FFmpeg/blob/release/7.0/doc/APIchanges
        const AVPacketSideData* sideData = nullptr;

        std::vector<CDemuxStream*> streams = GetStreams();
        for (auto* s : streams) {
          if (s->type == StreamType::VIDEO)
          {
            CDemuxStreamVideo *vs = static_cast<CDemuxStreamVideo*>(s);
            if (vs->hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION || st->hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION)
            {
              m_dv_dual_stream = true;
              break;
            }
          }
        }

        if (m_dv_dual_stream)
        {
          // got video enhancement layer as second stream
          if (st->hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION)
          {
            CDemuxStreamVideo *bl_video_stream = nullptr;
            sideData =
                av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                        pStream->codecpar->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF);

            // Gate on aml_dv_source_engages_core() (not aml_dolby_vision_enabled()):
            // a non-DV display still reconstructs BL+EL and VS10-tone-maps to
            // HDR10/SDR, so requiring a DV *display* here left the BL tagged HDR10
            // -> VS10 read the HDR10 setting (bypass) -> the DV core never engaged
            // -> base-layer-only, no FEL. Both arrival orders need the same gate.
            if (aml_dv_source_engages_core())
            {
              // force dovi side data to base layer stream.
              // hdr_type ALONE cannot identify the base layer on a second pass:
              // the block below promotes the base layer to DOLBYVISION, so after
              // one successful pairing no video stream is non-DV any more and a
              // re-entry would conclude "no base layer" and tear a working
              // arrangement down. The per-stream flags stay authoritative, so
              // accept a stream already flagged as our base layer, and never
              // accept one flagged as an enhancement layer.
              for (auto* s : streams) {
                if (s->type == StreamType::VIDEO)
                {
                  auto* vs = static_cast<CDemuxStreamVideo*>(s);
                  if (vs->isDualStream && vs->isELStream)
                    continue; // that is an enhancement layer, not a base layer
                  if (vs->isDualStream ||
                      vs->hdr_type != StreamHdrType::HDR_TYPE_DOLBYVISION)
                  {
                    bl_video_stream = vs;
                    break;
                  }
                }
              }

              // use dovi side data
              if (bl_video_stream)
              {
                bl_video_stream->hdr_type = StreamHdrType::HDR_TYPE_DOLBYVISION;
                if (sideData && sideData->size)
                  bl_video_stream->dovi = *reinterpret_cast<const AVDOVIDecoderConfigurationRecord*>(sideData->data);
                // manual set dovi side data to P7 (the m2ts case - no side data)
                else
                  AMLSetProfile7DoviRecord(bl_video_stream->dovi);
                bl_video_stream->isDualStream = true;
                st->isELStream = true;
                st->isDualStream = true;

                CLog::Log(LOGDEBUG, "DVDDemuxFFmpeg::AddStream - Dolby Vision configuration record is copied from el stream id {} to bl stream id {}",
                          streamIdx, bl_video_stream->uniqueId);
              }
            }

            if (!bl_video_stream)
            {
              if (!aml_dv_source_engages_core())
                CLog::Log(LOGDEBUG, "DVDDemuxFFmpeg::AddStream - discarding Dolby Vision stream from dual layer stream because Dolby Vision is disabled");
              else
                CLog::Log(LOGDEBUG, "DVDDemuxFFmpeg::AddStream - discarding Dolby Vision stream from dual layer stream because base layer stream was not found");
              pStream->discard = AVDISCARD_ALL;
              delete stream;
              m_dv_dual_stream = false;
              ClearDualLayerStreamFlags();
              return nullptr;
            }
          }
          // got video base layer as second stream
          else
          {
            CDemuxStream *el_stream = nullptr;
            CDemuxStreamVideo *el_video_stream = nullptr;
            // A pairing already has its base layer? Then this video stream is a
            // THIRD one (BD picture-in-picture, a second video track), neither
            // layer of the pair. Promoting it to DOLBYVISION and flagging it
            // dual-layer would feed unpaired frames to the codec's BL/EL queue.
            bool blEstablished = false;
            for (auto* s : streams) {
              if (s->type == StreamType::VIDEO)
              {
                auto* vs = static_cast<CDemuxStreamVideo*>(s);
                if (vs->isDualStream && !vs->isELStream)
                {
                  blEstablished = true;
                  break;
                }
              }
            }

            // Same ambiguity as the base-layer search above, mirrored: a base
            // layer promoted by an earlier pairing is DOLBYVISION-typed and sits
            // at a LOWER index than its enhancement layer, so a plain hdr_type
            // match would select the base layer and flag it isELStream - leaving
            // both real layers tagged EL, no base layer to pair against, and the
            // player skipping both. Skip streams already flagged as a base layer.
            for (auto* s : streams) {
              if (s->type == StreamType::VIDEO)
              {
                auto* vs = static_cast<CDemuxStreamVideo*>(s);
                if (vs->isDualStream && !vs->isELStream)
                  continue; // known base layer - cannot also be the EL
                if (vs->hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION)
                {
                  el_stream = s;
                  el_video_stream = vs;
                  break;
                }
              }
            }

            if (blEstablished)
            {
              CLog::Log(LOGDEBUG,
                        "CDVDDemuxFFmpeg::AddStream - dual layer already paired, leaving extra "
                        "video stream {} out of the arrangement",
                        streamIdx);
            }
            // Gate on aml_dv_source_engages_core() (not aml_dolby_vision_enabled()):
            // a non-DV display still reconstructs BL+EL and VS10-tone-maps to
            // HDR10/SDR, so requiring a DV *display* here left the BL tagged HDR10
            // -> VS10 read the HDR10 setting (bypass) -> the DV core never engaged
            // -> base-layer-only, no FEL. Both arrival orders need the same gate.
            else if (aml_dv_source_engages_core() && el_video_stream)
            {
              el_video_stream->isDualStream = true;
              el_video_stream->isELStream = true;
              st->hdr_type = StreamHdrType::HDR_TYPE_DOLBYVISION;
              // On m2ts the enhancement layer has no configuration record of its
              // own to copy (no AV_PKT_DATA_DOVI_CONF in the container), so this
              // copy would hand the base layer an empty record: dv_profile 0 and
              // el_present_flag false. That silently costs FEL - the codec reads
              // el_present_flag for m_dualLayer, and AMLCodec gates the m2ts
              // stream-path/EOS handling on dv_profile 4 or 7. Reachable on any
              // disc seek, which delivers the EL access unit before the BL IDR
              // and so adds the base layer second. Synthesise instead of copying
              // nothing - same record the enhancement-layer-second arm builds.
              const bool haveElRecord = el_video_stream->dovi.dv_profile != 0;
              if (haveElRecord)
                st->dovi = el_video_stream->dovi;
              else
                AMLSetProfile7DoviRecord(st->dovi);
              st->isDualStream = true;

              CLog::Log(LOGDEBUG,
                        "DVDDemuxFFmpeg::AddStream - Dolby Vision configuration record is {} el "
                        "stream id {} to bl stream id {}",
                        haveElRecord ? "copied from" : "synthesised (profile 7, no record in "
                                                       "container) for",
                        el_video_stream->uniqueId, streamIdx);
            }
            else if (el_video_stream)
            {
              CLog::Log(LOGDEBUG, "DVDDemuxFFmpeg::AddStream - discarding enhancement layer stream from dual layer stream because Dolby Vision is disabled");
              RemoveStream(el_stream);
              m_dv_dual_stream = false;
              ClearDualLayerStreamFlags();
            }
            else
            {
              CLog::Log(LOGDEBUG, "DVDDemuxFFmpeg::AddStream - Dolby Vision video enhancement layer stream was not found");
              m_dv_dual_stream = false;
              ClearDualLayerStreamFlags();
            }
          }
        }
        else
        {
          if (st->hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION)
          {
            sideData =
                av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                        pStream->codecpar->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF);

            if (sideData && sideData->size)
              st->dovi = *reinterpret_cast<const AVDOVIDecoderConfigurationRecord*>(sideData->data);
          }
        }

        sideData = av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                           pStream->codecpar->nb_coded_side_data,
                                           AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
        if (sideData && sideData->size)
        {
          st->masteringMetaData = std::make_shared<AVMasteringDisplayMetadata>(
              *reinterpret_cast<const AVMasteringDisplayMetadata*>(sideData->data));
        }

        sideData = av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                           pStream->codecpar->nb_coded_side_data,
                                           AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
        if (sideData && sideData->size)
        {
          st->contentLightMetaData = std::make_shared<AVContentLightMetadata>(
              *reinterpret_cast<const AVContentLightMetadata*>(sideData->data));
        }

        sideData = av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                           pStream->codecpar->nb_coded_side_data,
                                           AV_PKT_DATA_DISPLAYMATRIX);
        if (sideData)
        {
          const double theta =
              av_display_rotation_get(reinterpret_cast<const int32_t*>(sideData->data));
          if (!std::isnan(theta))
          {
            st->iOrientation = ((static_cast<int>(-theta) % 360) + 360) % 360;
          }
        }

        // detect stereoscopic mode
        std::string stereoMode = GetStereoModeFromMetadata(pStream->metadata);
          // check for metadata in file if detection in stream failed
        if (stereoMode.empty())
          stereoMode = GetStereoModeFromMetadata(m_pFormatContext->metadata);
        if (!stereoMode.empty())
          st->stereo_mode = stereoMode;


        if (m_pInput->IsStreamType(DVDSTREAM_TYPE_DVD))
        {
          if (pStream->codecpar->codec_id == AV_CODEC_ID_PROBE)
          {
            // fix MPEG-1/MPEG-2 video stream probe returning AV_CODEC_ID_PROBE for still frames.
            // ffmpeg issue 1871, regression from ffmpeg r22831.
            if ((pStream->id & 0xF0) == 0xE0)
            {
              pStream->codecpar->codec_id = AV_CODEC_ID_MPEG2VIDEO;
              pStream->codecpar->codec_tag = MKTAG('M','P','2','V');
              CLog::Log(LOGERROR, "{} - AV_CODEC_ID_PROBE detected, forcing AV_CODEC_ID_MPEG2VIDEO",
                        __FUNCTION__);
            }
          }
        }
        if (av_dict_get(pStream->metadata, "title", NULL, 0))
          st->m_description = av_dict_get(pStream->metadata, "title", NULL, 0)->value;

        MAINCOUPLING("CAMLDisplay aml_display_support_3d");
        if (pStream->codecpar->codec_id == AV_CODEC_ID_H264 &&
            DISPLAYSTATE::Support3d(
                static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem())
                    ->GetAmlDisplay()
                    ->aml_display_support_3d()) &&
            aml_support_h264mvc())
        {
          if (CDVDCodecUtils::IsH264AnnexB(m_pFormatContext->iformat->name, pStream))
          {
            int mvcIndex;
            AVStream *mvcStream = nullptr;
            const std::shared_ptr<CDVDInputStream::IExtentionStream> pExt = std::dynamic_pointer_cast<CDVDInputStream::IExtentionStream>(m_pInput);

            if (pExt && pExt->HasExtention())
            {
              delete m_pSSIF;
              m_pSSIF = new CDemuxStreamSSIF();
              m_pSSIF->SetH264StreamId(streamIdx);
              m_pSSIF->SetBluRay(pExt);

              st->stereo_mode = pExt && pExt->AreEyesFlipped() ? "block_rl" : "block_lr";

              const std::shared_ptr<CDVDInputStream::IMenus> menuInterface =
                  std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInput);
              CDemuxMVC *extDemux = static_cast<CDemuxMVC*>(pExt->GetExtentionDemux());
              extDemux->SetStartTime(m_pFormatContext->start_time, menuInterface->GetSupportedMenuType());
              mvcStream = extDemux->GetAVStream();
            }
            else if (CDVDCodecUtils::GetH264MvcStreamIndex(m_pFormatContext, &mvcIndex))
            {
              if (!m_pSSIF)
                m_pSSIF = new CDemuxStreamSSIF();
              m_pSSIF->SetH264StreamId(streamIdx);
              m_pSSIF->SetMVCStreamId(mvcIndex);

              // use lr if we don't know what the stereo mode is
              st->stereo_mode = stereoMode.empty() ? "block_lr" : stereoMode;
              mvcStream = m_pFormatContext->streams[m_pSSIF->GetMVCStreamId()];
            }

            if (mvcStream)
            {
              pStream->codecpar->codec_tag = MKTAG('A', 'M', 'V', 'C');

              if (pStream->codecpar->extradata_size > 0 && mvcStream->codecpar->extradata_size > 0)
              {
                uint8_t* extr = pStream->codecpar->extradata;

                pStream->codecpar->extradata = (uint8_t*)av_mallocz(pStream->codecpar->extradata_size + mvcStream->codecpar->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
                memcpy(pStream->codecpar->extradata, extr, pStream->codecpar->extradata_size);
                memcpy(pStream->codecpar->extradata + pStream->codecpar->extradata_size, mvcStream->codecpar->extradata, mvcStream->codecpar->extradata_size);
                pStream->codecpar->extradata_size += mvcStream->codecpar->extradata_size;
                av_free(extr);
              }
            }
          }
          else if (CDVDCodecUtils::ProcessH264MVCExtradata(pStream->codecpar->extradata, pStream->codecpar->extradata_size))
          {
            pStream->codecpar->codec_tag = MKTAG('M', 'V', 'C', '1');

            // use lr if we don't know what the stereo mode is
            st->stereo_mode = stereoMode.empty() ? "block_lr" : stereoMode;
          }
        }
        if (pStream->codecpar->codec_id == AV_CODEC_ID_HEVC && stereoMode.empty() &&
            ((pStream->codecpar->width == 3840 && pStream->codecpar->height == 2160) ||
             (pStream->codecpar->width == 1920 &&
              (pStream->codecpar->height == 1080 || pStream->codecpar->height == 1088))) &&
            (pStream->disposition & AV_DISPOSITION_MULTILAYER) &&
            aml_display_support_3d() && aml_support_hevc_mv_pair())
          st->stereo_mode = "block_lr";
        if (pStream->codecpar->codec_id == AV_CODEC_ID_VC1)
          ApplySoftTelecine(pStream->index, st);
        break;
      }
      case AVMEDIA_TYPE_DATA:
      {
        if (pStream->codecpar->codec_tag == MKTAG('w', 'v', 't', 't'))
        {
          // WebVTT ISOBMFF format
          CDemuxStreamSubtitleFFmpeg* st = new CDemuxStreamSubtitleFFmpeg(pStream);
          if (av_dict_get(pStream->metadata, "title", nullptr, 0))
            st->m_description = av_dict_get(pStream->metadata, "title", nullptr, 0)->value;

          stream = st;

          // To use COverlayCodecWebVTT decoder set codec id and extradata
          pStream->codecpar->codec_id = AV_CODEC_ID_WEBVTT;
          stream->extraData = FFmpegExtraData(reinterpret_cast<const uint8_t*>("fmp4"), 4);
        }
        else
        {
          stream = new CDemuxStream();
          stream->type = StreamType::DATA;
        }
        break;
      }
      case AVMEDIA_TYPE_SUBTITLE:
      {
        if (pStream->codecpar->codec_id == AV_CODEC_ID_DVB_TELETEXT && OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_VIDEOPLAYER_TELETEXTENABLED))
        {
          CDemuxStreamTeletext* st = new CDemuxStreamTeletext();
          stream = st;
          stream->type = StreamType::TELETEXT;
          break;
        }
        else
        {
          CDemuxStreamSubtitleFFmpeg* st = new CDemuxStreamSubtitleFFmpeg(pStream);
          stream = st;

          if (pStream->codecpar->codec_id == AV_CODEC_ID_WEBVTT)
          {
            stream->flags = static_cast<StreamFlags>(static_cast<int>(stream->flags) |
                                                     FLAG_WEBVTT_DATA_PACKETS);
          }

          if (av_dict_get(pStream->metadata, "title", NULL, 0))
            st->m_description = av_dict_get(pStream->metadata, "title", NULL, 0)->value;

          AVDictionaryEntry *tag = av_dict_get(pStream->metadata, "3d-plane", NULL, AV_DICT_IGNORE_SUFFIX);
          if (tag && tag->value && *tag->value) {
            st->m_3dSubtitlePlane = std::atoi(tag->value);
          }

          if (m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY)) {
            st->m_3dSubtitlePlane = std::static_pointer_cast<CDVDInputStreamBluray>(m_pInput)->Get3dSubtitlePlane(pStream->id);
          }

          CLog::Log(LOGDEBUG, "{} - 3d subtitle plane = #{}", __FUNCTION__, st->m_3dSubtitlePlane);
          break;
        }
      }
      case AVMEDIA_TYPE_ATTACHMENT:
      {
        // MKV attachments. Only bothering with fonts for now.
        AVDictionaryEntry* attachmentMimetype =
            av_dict_get(pStream->metadata, "mimetype", nullptr, 0);

        if ((pStream->codecpar->codec_id == AV_CODEC_ID_TTF ||
             pStream->codecpar->codec_id == AV_CODEC_ID_OTF ||
             AttachmentIsFont(attachmentMimetype)) &&
            FONT::ValidateTTF(std::vector<uint8_t>(pStream->codecpar->extradata,
                                                   pStream->codecpar->extradata +
                                                       pStream->codecpar->extradata_size)))
        {
          // Temporary fonts are extracted to the temporary fonts path
          //! @todo: temporary font file management should be completely
          //! removed, by sending font data to the subtitle renderer and
          //! using libass ass_add_font to add the fonts directly in memory.
          std::string filePath{KODI::UTILS::FONT::FONTPATH::TEMP};
          XFILE::CDirectory::Create(filePath);

          AVDictionaryEntry* nameTag = av_dict_get(pStream->metadata, "filename", NULL, 0);
          if (nameTag)
          {
            filePath += CUtil::MakeLegalFileName(nameTag->value, LegalPath::WIN32_COMPAT);
            XFILE::CFile file;
            if (pStream->codecpar->extradata && file.OpenForWrite(filePath))
            {
              if (file.Write(pStream->codecpar->extradata, pStream->codecpar->extradata_size) !=
                  pStream->codecpar->extradata_size)
              {
                file.Close();
                XFILE::CFile::Delete(filePath);
                CLog::LogF(LOGDEBUG, "Error saving font file \"{}\"", filePath);
              }
            }
          }
          else
          {
            CLog::LogF(LOGERROR, "Attached font has no name");
          }
        }
        stream = new CDemuxStream();
        stream->type = StreamType::NONE;
        break;
      }
      default:
      {
        // if analyzing streams is skipped, unknown streams may become valid later
        if (m_streaminfo && IsTransportStreamReady())
        {
          CLog::LogF(LOGDEBUG, "Discarding unknown stream with id: {}", pStream->index);
          pStream->discard = AVDISCARD_ALL;
          return nullptr;
        }
        stream = new CDemuxStream();
        stream->type = StreamType::NONE;
      }
    }

    // generic stuff
    if (pStream->duration != (int64_t)AV_NOPTS_VALUE)
      stream->iDuration = (int)((pStream->duration / AV_TIME_BASE) & 0xFFFFFFFF);

    stream->codec = pStream->codecpar->codec_id;
    stream->codec_fourcc = pStream->codecpar->codec_tag;
    stream->profile = pStream->codecpar->profile;
    stream->level = pStream->codecpar->level;

    stream->source = STREAM_SOURCE_DEMUX;
    stream->pPrivate = pStream;
    stream->flags =
        static_cast<StreamFlags>(static_cast<int>(stream->flags) | pStream->disposition);

    AVDictionaryEntry* langTag = av_dict_get(pStream->metadata, "language", NULL, 0);
    if (!langTag)
    {
      // only for avi audio streams
      if ((strcmp(m_pFormatContext->iformat->name, "avi") == 0) && (pStream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO))
      {
        // only defined for streams 1 to 9
        if ((streamIdx > 0) && (streamIdx < 10))
        {
          // search for language information in RIFF-Header ("IAS1": first language - "IAS9": ninth language)
          char riff_tag_string[5] = {'I', 'A', 'S', (char)(streamIdx + '0'), '\0'};
          langTag = av_dict_get(m_pFormatContext->metadata, riff_tag_string, NULL, 0);
          if (!langTag && (streamIdx == 1))
          {
            // search for language information in RIFF-Header ("ILNG": language)
            langTag = av_dict_get(m_pFormatContext->metadata, "language", NULL, 0);
          }
        }
      }
    }
    if (langTag)
    {
      // A transport stream can carry several ISO 639 language descriptors for one track, which
      // ffmpeg joins with commas ("deu,eng" for dual mono, or one entry per DVB subtitle page)
      const std::string_view language{langTag->value};
      stream->language = CLanguageTag::Parse(std::string{language.substr(0, language.find(','))});
      //! @todo ffmpeg does not read the Matroska v4 LanguageBCP47 element, which takes priority
      //! over Language when present, so every track is reported with the value of Language. The
      //! curly-brace tag in the title field is the interim way to state a track's real language.
      AVDictionaryEntry* title = av_dict_get(pStream->metadata, "title", NULL, 0);
      if (title && title->value)
      {
        if (const auto tag = CLanguageTag::FindInText(title->value); tag.has_value())
          stream->language = *tag;
      }
    }

    if (stream->type != StreamType::NONE && pStream->codecpar->extradata &&
        pStream->codecpar->extradata_size > 0)
    {
      stream->extraData =
          FFmpegExtraData(pStream->codecpar->extradata, pStream->codecpar->extradata_size);
    }

#ifdef HAVE_LIBBLURAY
    if (m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY))
    {
      // UHD BD have a secondary video stream called by Dolby as enhancement layer.
      // This is not used by streaming services and devices (ATV, Nvidia Shield, XONE).
      // Keep it whenever the DV core will run (incl. VS10 on a non-DV display) so
      // profile-7 FEL discs are reconstructed, not played base-layer-only.
      if (pStream->id == 0x1015 && !aml_dv_source_engages_core())
      {
        CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding Dolby Vision stream");
        pStream->discard = AVDISCARD_ALL;
        delete stream;
        return nullptr;
      }
      // A Blu-ray SECONDARY VIDEO stream (PID 0x1b00-0x1b1f) is the disc's
      // picture-in-picture track, never the feature. The playlist's STN table
      // does not list it as video at all - CDVDInputStreamBluray::GetStreamInfo
      // reports it as an unhandled pid - and Kodi has no PiP presentation to
      // put it in, so leaving it in the stream list only lets it be chosen as
      // the main video. 30 Minutes or Less carries one at 720x480 and played
      // that behind-the-scenes reel instead of the 1080p film.
      //
      // Filtered here rather than at selection time because this is where the
      // PID is authoritative: by the time the player walks its selection list
      // a BD clip change may have replaced the demuxer, and a lookup that
      // misses leaves the stream unexamined and selectable.
      if (pStream->id >= HDMV_PID_SECONDARY_VIDEO_FIRST &&
          pStream->id <= HDMV_PID_SECONDARY_VIDEO_LAST)
      {
        CLog::Log(LOGDEBUG,
                  "CDVDDemuxFFmpeg::AddStream - discarding bluray secondary video "
                  "(picture-in-picture) stream, pid {:#06x}",
                  pStream->id);
        pStream->discard = AVDISCARD_ALL;
        delete stream;
        return nullptr;
      }
      // Its companion, a SECONDARY AUDIO stream (PID 0x1a00-0x1a1f), is the
      // PiP commentary the disc mixes over the primary track. Kodi has no mixer
      // for it and GetStreamInfo does not handle the pid either, so on its own
      // it can only turn up as an unnamed audio track that replaces the film's
      // sound with commentary.
      if (pStream->id >= HDMV_PID_SECONDARY_AUDIO_FIRST &&
          pStream->id <= HDMV_PID_SECONDARY_AUDIO_LAST)
      {
        CLog::Log(LOGDEBUG,
                  "CDVDDemuxFFmpeg::AddStream - discarding bluray secondary audio "
                  "(picture-in-picture) stream, pid {:#06x}",
                  pStream->id);
        pStream->discard = AVDISCARD_ALL;
        delete stream;
        return nullptr;
      }

      stream->dvdNavId = pStream->id;

      auto it = std::find_if(m_streams.begin(), m_streams.end(),
        [&stream](const std::pair<int, CDemuxStream*>& v)
        {return (v.second->dvdNavId == stream->dvdNavId) && (v.second->type == stream->type); });

      if (it != m_streams.end())
      {
        if (stream->codec == AV_CODEC_ID_AC3 && it->second->codec == AV_CODEC_ID_TRUEHD)
          CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding duplicated bluray stream (truehd ac3 core)");
        else
          CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding duplicate bluray stream {}",
                    stream->codecName);

        if (stream->type == StreamType::VIDEO &&
            static_cast<CDemuxStreamVideo*>(stream)->isDualStream)
        {
          // The Dolby Vision block above may already have paired this stream
          // with a base layer that stays in m_streams. Discarding it here
          // without tearing the arrangement down leaves that base layer tagged
          // dual-layer, waiting for a partner that can no longer arrive.
          m_dv_dual_stream = false;
          ClearDualLayerStreamFlags();
        }
        pStream->discard = AVDISCARD_ALL;
        delete stream;
        return nullptr;
      }
      const auto bluray{std::static_pointer_cast<CDVDInputStreamBluray>(m_pInput)};
      std::string blurayLanguage;
      bluray->GetStreamInfo(pStream->id, blurayLanguage);
      stream->language = CLanguageTag::Parse(blurayLanguage);

      // The transport stream of a bluray carries no disposition, so the default audio and subtitle
      // streams have to be flagged from the clip information (see IsDefaultStream)
      if (bluray->IsDefaultStream(pStream->id))
        stream->flags =
            static_cast<StreamFlags>(static_cast<int>(stream->flags) | StreamFlags::FLAG_DEFAULT);
    }
#endif
    if (m_pInput->IsStreamType(DVDSTREAM_TYPE_DVD))
    {
      // this stuff is really only valid for dvd's.
      // this is so that the physicalid matches the
      // id's reported from libdvdnav
      switch (stream->codec)
      {
        case AV_CODEC_ID_AC3:
          stream->dvdNavId = pStream->id - 128;
          break;
        case AV_CODEC_ID_DTS:
          stream->dvdNavId = pStream->id - 136;
          break;
        case AV_CODEC_ID_MP2:
          stream->dvdNavId = pStream->id - 448;
          break;
        case AV_CODEC_ID_PCM_S16BE:
          stream->dvdNavId = pStream->id - 160;
          break;
        case AV_CODEC_ID_DVD_SUBTITLE:
          stream->dvdNavId = pStream->id - 0x20;
          break;
        default:
          stream->dvdNavId = pStream->id & 0x1f;
          break;
      }
    }

    stream->uniqueId = pStream->index;
    stream->demuxerId = GetDemuxerId();

    AddStream(stream->uniqueId, stream);
    return stream;
  }
  else
    return nullptr;
}

/**
 * @brief Adds or updates a demux stream based in ffmpeg id
 */
void CDVDDemuxFFmpeg::AddStream(int streamIdx, CDemuxStream* stream)
{
  std::pair<std::map<int, CDemuxStream*>::iterator, bool> res;

  res = m_streams.insert(std::make_pair(streamIdx, stream));
  if (res.second)
  {
    /* was new stream */
    stream->uniqueId = streamIdx;
  }
  else
  {
    // changes must keep increasing across replacements; consumers detect them by comparing values
    stream->changes = res.first->second->changes + 1;
    delete res.first->second;
    res.first->second = stream;
  }
  CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream ID: {}", streamIdx);
}


std::string CDVDDemuxFFmpeg::GetFileName()
{
  if (m_pInput)
    return m_pInput->GetFileName();
  else
    return "";
}

int CDVDDemuxFFmpeg::GetChapterCount()
{
  std::shared_ptr<CDVDInputStream::IChapter> ich = std::dynamic_pointer_cast<CDVDInputStream::IChapter>(m_pInput);
  if (ich)
    return ich->GetChapterCount();

  return m_chapters.size();
}

int CDVDDemuxFFmpeg::GetChapter()
{
  std::shared_ptr<CDVDInputStream::IChapter> ich = std::dynamic_pointer_cast<CDVDInputStream::IChapter>(m_pInput);
  if (ich)
    return ich->GetChapter();

  if (m_chapters.empty() || m_currentPts == DVD_NOPTS_VALUE)
    return 0;

  const auto currentPts = std::chrono::milliseconds(DVD_TIME_TO_MSEC(m_currentPts));
  const std::size_t end = m_chapters.size() - 1;

  for (std::size_t i = 0; i < end; ++i)
  {
    if (currentPts >= m_chapters[i].m_startPts && currentPts < m_chapters[i + 1].m_startPts)
      return i + 1;
  }
  if (currentPts >= m_chapters[end].m_startPts)
    return static_cast<int>(end + 1);

  return 0;
}

void CDVDDemuxFFmpeg::GetChapterName(std::string& strChapterName, int chapterIdx)
{
  if (chapterIdx <= 0 || chapterIdx > GetChapterCount())
    chapterIdx = GetChapter();
  std::shared_ptr<CDVDInputStream::IChapter> ich = std::dynamic_pointer_cast<CDVDInputStream::IChapter>(m_pInput);
  if (ich)
    ich->GetChapterName(strChapterName, chapterIdx);
  else
  {
    if (chapterIdx <= 0)
      return;

    strChapterName = m_chapters[chapterIdx - 1].m_name;
  }
}

std::chrono::milliseconds CDVDDemuxFFmpeg::GetChapterPos(int chapterIdx)
{
  using namespace std::chrono_literals;

  if (chapterIdx <= 0 || chapterIdx > GetChapterCount())
    chapterIdx = GetChapter();
  if (chapterIdx <= 0)
    return 0ms;

  std::shared_ptr<CDVDInputStream::IChapter> ich = std::dynamic_pointer_cast<CDVDInputStream::IChapter>(m_pInput);
  if (ich)
    return ich->GetChapterPos(chapterIdx);

  return m_chapters[chapterIdx - 1].m_startPts;
}

bool CDVDDemuxFFmpeg::SeekChapter(int chapter, double* startpts)
{
  if (chapter < 1)
    chapter = 1;

  std::shared_ptr<CDVDInputStream::IChapter> ich = std::dynamic_pointer_cast<CDVDInputStream::IChapter>(m_pInput);
  if (ich)
  {
    CLog::Log(LOGDEBUG, "{} - chapter seeking using input stream", __FUNCTION__);
    if (!ich->SeekChapter(chapter))
      return false;

    if (startpts)
    {
      *startpts =
          DVD_SEC_TO_TIME(std::chrono::duration<double>(ich->GetChapterPos(chapter)).count());
    }

    Flush();
    return true;
  }

  if (chapter < 1 || m_chapters.empty() || chapter > static_cast<int>(m_chapters.size()))
    return false;

  return SeekTime(
      std::chrono::duration_cast<std::chrono::milliseconds>(m_chapters[chapter - 1].m_startPts)
          .count(),
      true, startpts);
}

std::string CDVDDemuxFFmpeg::GetStreamCodecName(int iStreamId)
{
  CDemuxStream* stream = GetStream(iStreamId);
  if (stream)
  {
    return StreamUtils::GetCodecName(stream->codec, stream->profile);
  }
  return {};
}

bool CDVDDemuxFFmpeg::IsProgramChange()
{
  // libavformat is confused by the interleaved SSIF.
  // disable program management for those
  if (m_pSSIF && !m_pSSIF->IsBluRay())
    return false;

  if (m_program == UINT_MAX)
    return false;

  if (m_program == 0 && !m_pFormatContext->nb_programs)
    return false;

  if (m_initialProgramNumber != UINT_MAX)
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_programs; ++i)
    {
      if (m_pFormatContext->programs[i]->program_num == static_cast<int>(m_initialProgramNumber))
      {
        m_newProgram = i;
        m_initialProgramNumber = UINT_MAX;
        break;
      }
    }
    if (m_initialProgramNumber != UINT_MAX)
      return false;
  }

  if (m_program != m_newProgram)
  {
    m_program = m_newProgram;
    return true;
  }

  if (m_pFormatContext->programs[m_program]->nb_stream_indexes != m_streamsInProgram)
    return true;

  if (m_program >= m_pFormatContext->nb_programs)
    return true;

  for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes; i++)
  {
    int idx = m_pFormatContext->programs[m_program]->stream_index[i];
    if (m_pFormatContext->streams[idx]->discard >= AVDISCARD_ALL)
      continue;
    CDemuxStream* stream = GetStream(idx);
    if (!stream)
      return true;
    if (m_pFormatContext->streams[idx]->codecpar->codec_id != stream->codec)
      return true;
    if (m_pFormatContext->streams[idx]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
    {
      CDemuxStreamAudioFFmpeg* audiostream = dynamic_cast<CDemuxStreamAudioFFmpeg*>(stream);
      int codecparChannels = m_pFormatContext->streams[idx]->codecpar->ch_layout.nb_channels;
      if (audiostream && codecparChannels != audiostream->iChannels)
      {
        return true;
      }
    }
    if (m_pFormatContext->streams[idx]->codecpar->extradata_size !=
        static_cast<int>(stream->extraData.GetSize()))
      return true;
  }
  return false;
}

unsigned int CDVDDemuxFFmpeg::HLSSelectProgram()
{
  unsigned int prog = UINT_MAX;

  int bandwidth = OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_NETWORK_BANDWIDTH) * 1000;
  if (bandwidth <= 0)
    bandwidth = INT_MAX;

  int selectedBitrate = 0;
  int selectedRes = 0;
  for (unsigned int i = 0; i < m_pFormatContext->nb_programs; ++i)
  {
    int strBitrate = 0;
    AVDictionaryEntry* tag = av_dict_get(m_pFormatContext->programs[i]->metadata, "variant_bitrate", NULL, 0);
    if (tag)
      strBitrate = atoi(tag->value);
    else
      continue;

    int strRes = 0;
    for (unsigned int j = 0; j < m_pFormatContext->programs[i]->nb_stream_indexes; j++)
    {
      int idx = m_pFormatContext->programs[i]->stream_index[j];
      AVStream* pStream = m_pFormatContext->streams[idx];
      if (pStream && pStream->codecpar &&
          pStream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
      {
        strRes = pStream->codecpar->width * pStream->codecpar->height;
      }
    }

    if ((strRes && strRes < selectedRes) && selectedBitrate < bandwidth)
      continue;

    bool want = false;

    if (strBitrate <= bandwidth)
    {
      if (strBitrate > selectedBitrate || strRes > selectedRes)
        want = true;
    }
    else
    {
      if (strBitrate < selectedBitrate)
        want = true;
    }

    if (want)
    {
      selectedRes = strRes;
      selectedBitrate = strBitrate;
      prog = i;
    }
  }
  return prog;
}

std::string CDVDDemuxFFmpeg::GetStereoModeFromMetadata(AVDictionary* pMetadata)
{
  std::string stereoMode;
  AVDictionaryEntry* tag = NULL;

  // matroska
  tag = av_dict_get(pMetadata, "stereo_mode", NULL, 0);
  if (tag && tag->value)
    stereoMode = tag->value;

  // asf / wmv
  if (stereoMode.empty())
  {
    tag = av_dict_get(pMetadata, "Stereoscopic", NULL, 0);
    if (tag && tag->value)
    {
      tag = av_dict_get(pMetadata, "StereoscopicLayout", NULL, 0);
      if (tag && tag->value)
        stereoMode = ConvertCodecToInternalStereoMode(tag->value, WmvToInternalStereoModeMap);
    }
  }

  return stereoMode;
}

std::string CDVDDemuxFFmpeg::ConvertCodecToInternalStereoMode(const std::string &mode, const StereoModeConversionMap* conversionMap)
{
  size_t i = 0;
  while (conversionMap[i].name)
  {
    if (mode == conversionMap[i].name)
      return conversionMap[i].mode;
    i++;
  }
  return "";
}

void CDVDDemuxFFmpeg::ParsePacket(AVPacket* pkt)
{
  AVStream* st = m_pFormatContext->streams[pkt->stream_index];

  if (st && st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
  {
    auto parser = m_parsers.find(st->index);
    if (parser == m_parsers.end())
    {
      m_parsers.insert(std::make_pair(st->index, std::make_unique<CDemuxParserFFmpeg>()));
      parser = m_parsers.find(st->index);

      parser->second->m_parserCtx = av_parser_init(st->codecpar->codec_id);

      const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
      if (codec == nullptr)
      {
        CLog::Log(LOGERROR, "{} - can't find decoder", __FUNCTION__);
        m_parsers.erase(parser);
        return;
      }
      parser->second->m_codecCtx = avcodec_alloc_context3(codec);
    }

    CDemuxStream* stream = GetStream(st->index);
    if (!stream)
      return;

    if (parser->second->m_parserCtx && parser->second->m_parserCtx->parser &&
        parser->second->m_codecCtx && !st->codecpar->extradata)
    {
      FFmpegExtraData retExtraData = GetPacketExtradata(pkt, st->codecpar);
      if (retExtraData)
      {
        st->codecpar->extradata_size = retExtraData.GetSize();
        st->codecpar->extradata = retExtraData.TakeData();

        parser->second->m_codecCtx->extradata = st->codecpar->extradata;
        parser->second->m_codecCtx->extradata_size = st->codecpar->extradata_size;
        uint8_t* outbufptr;
        int bufSize;
        parser->second->m_parserCtx->flags |= PARSER_FLAG_COMPLETE_FRAMES;
        int ret =
            av_parser_parse2(parser->second->m_parserCtx, parser->second->m_codecCtx, &outbufptr,
                             &bufSize, pkt->data, pkt->size, pkt->pts, pkt->dts, pkt->pos);
        parser->second->m_codecCtx->extradata = nullptr;
        parser->second->m_codecCtx->extradata_size = 0;

        if (ret < 0)
        {
          CLog::LogF(LOGERROR, "error parsing packet: {}", ret);
          return;
        }

        if (parser->second->m_parserCtx->width != 0)
        {
          st->codecpar->width = parser->second->m_parserCtx->width;
          st->codecpar->height = parser->second->m_parserCtx->height;
        }
        else
        {
          CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::ParsePacket() invalid width/height");
        }
      }
    }
  }
}

TRANSPORT_STREAM_STATE CDVDDemuxFFmpeg::TransportStreamAudioState()
{
  AVStream* st = nullptr;
  bool hasAudio = false;

  if (m_program != UINT_MAX)
  {
    for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes; i++)
    {
      int idx = m_pFormatContext->programs[m_program]->stream_index[i];
      st = m_pFormatContext->streams[idx];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
      {
        if (idx == m_pkt.pkt.stream_index && m_pkt.pkt.dts != AV_NOPTS_VALUE)
        {
          if (!m_startTime)
          {
            m_startTime =
                av_rescale(m_pkt.pkt.dts, st->time_base.num, st->time_base.den) - 0.000001;
            m_seekStream = idx;
          }
          return TRANSPORT_STREAM_STATE::READY;
        }
        hasAudio = true;
      }
    }
  }
  else
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
    {
      st = m_pFormatContext->streams[i];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
      {
        if (static_cast<int>(i) == m_pkt.pkt.stream_index && m_pkt.pkt.dts != AV_NOPTS_VALUE)
        {
          if (!m_startTime)
          {
            m_startTime =
                av_rescale(m_pkt.pkt.dts, st->time_base.num, st->time_base.den) - 0.000001;
            m_seekStream = i;
          }
          return TRANSPORT_STREAM_STATE::READY;
        }
        hasAudio = true;
      }
    }
  }
  if (hasAudio && m_startTime)
    return TRANSPORT_STREAM_STATE::READY;

  return (hasAudio) ? TRANSPORT_STREAM_STATE::NOTREADY : TRANSPORT_STREAM_STATE::NONE;
}

TRANSPORT_STREAM_STATE CDVDDemuxFFmpeg::TransportStreamVideoState()
{
  AVStream* st = nullptr;
  bool hasVideo = false;

  if (m_program == 0 && !m_pFormatContext->nb_programs)
    return TRANSPORT_STREAM_STATE::NONE;

  if (m_program != UINT_MAX)
  {
    for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes; i++)
    {
      int idx = m_pFormatContext->programs[m_program]->stream_index[i];
      st = m_pFormatContext->streams[idx];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
      {
        if (idx == m_pkt.pkt.stream_index && m_pkt.pkt.dts != AV_NOPTS_VALUE &&
            (st->codecpar->extradata || (st->codecpar->codec_id == AV_CODEC_ID_VVC) ||
            (st->codecpar->codec_id == AV_CODEC_ID_AVS2)))
        {
          if (!m_startTime)
          {
            m_startTime =
                av_rescale(m_pkt.pkt.dts, st->time_base.num, st->time_base.den) - 0.000001;
            m_seekStream = idx;
          }
          return TRANSPORT_STREAM_STATE::READY;
        }
        hasVideo = true;
      }
    }
  }
  else
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
    {
      st = m_pFormatContext->streams[i];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
      {
        if (static_cast<int>(i) == m_pkt.pkt.stream_index && m_pkt.pkt.dts != AV_NOPTS_VALUE &&
            (st->codecpar->extradata || (st->codecpar->codec_id == AV_CODEC_ID_VVC) ||
            (st->codecpar->codec_id == AV_CODEC_ID_AVS2)))
        {
          if (!m_startTime)
          {
            m_startTime =
                av_rescale(m_pkt.pkt.dts, st->time_base.num, st->time_base.den) - 0.000001;
            m_seekStream = i;
          }
          return TRANSPORT_STREAM_STATE::READY;
        }
        hasVideo = true;
      }
    }
  }
  if (hasVideo && m_startTime)
    return TRANSPORT_STREAM_STATE::READY;

  return (hasVideo) ? TRANSPORT_STREAM_STATE::NOTREADY : TRANSPORT_STREAM_STATE::NONE;
}

bool CDVDDemuxFFmpeg::IsTransportStreamReady()
{
  if (!m_checkTransportStream)
    return true;

  if (m_program == 0 && !m_pFormatContext->nb_programs)
    return false;

  TRANSPORT_STREAM_STATE state = TransportStreamVideoState();
  if (state == TRANSPORT_STREAM_STATE::NONE)
    state = TransportStreamAudioState();

  return state == TRANSPORT_STREAM_STATE::READY;
}

void CDVDDemuxFFmpeg::ResetVideoStreams()
{
  AVStream* st;
  for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
  {
    st = m_pFormatContext->streams[i];
    if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
    {
      av_freep(&st->codecpar->extradata);
      st->codecpar->extradata_size = 0;
    }
  }
}

void CDVDDemuxFFmpeg::GetL16Parameters(int &channels, int &samplerate)
{
  std::string content;
  if (XFILE::CCurlFile::GetContentType(m_pInput->GetURL(), content))
  {
    StringUtils::ToLower(content);
    const size_t len = content.length();
    size_t pos = content.find(';');
    while (pos < len)
    {
      // move to the next non-whitespace character
      pos = content.find_first_not_of(" \t", pos + 1);

      if (pos != std::string::npos)
      {
        if (content.compare(pos, 9, "channels=", 9) == 0)
        {
          pos += 9; // move position to char after 'channels='
          size_t len = content.find(';', pos);
          if (len != std::string::npos)
            len -= pos;
          std::string no_channels(content, pos, len);
          // as we don't support any charset with ';' in name
          StringUtils::Trim(no_channels, " \t");
          if (!no_channels.empty())
          {
            int val = strtol(no_channels.c_str(), NULL, 0);
            if (val > 0)
              channels = val;
            else
              CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::{} - no parameter for channels", __FUNCTION__);
          }
        }
        else if (content.compare(pos, 5, "rate=", 5) == 0)
        {
          pos += 5; // move position to char after 'rate='
          size_t len = content.find(';', pos);
          if (len != std::string::npos)
            len -= pos;
          std::string rate(content, pos, len);
          // as we don't support any charset with ';' in name
          StringUtils::Trim(rate, " \t");
          if (!rate.empty())
          {
            int val = strtol(rate.c_str(), NULL, 0);
            if (val > 0)
              samplerate = val;
            else
              CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::{} - no parameter for samplerate",
                        __FUNCTION__);
          }
        }
        pos = content.find(';', pos); // find next parameter
      }
    }
  }
}

StreamHdrType CDVDDemuxFFmpeg::DetermineHdrType(AVStream* pStream)
{
  StreamHdrType hdrType = StreamHdrType::HDR_TYPE_NONE;
  bool convert_dual_stream((pStream->id == 0x1015) && aml_dv_source_engages_core());

  if (av_packet_side_data_get(pStream->codecpar->coded_side_data,
                              pStream->codecpar->nb_coded_side_data,
                              AV_PKT_DATA_DOVI_CONF) || convert_dual_stream) // DoVi
    hdrType = StreamHdrType::HDR_TYPE_DOLBYVISION;
  else if (pStream->codecpar->color_trc == AVCOL_TRC_SMPTE2084) // HDR10
    hdrType = StreamHdrType::HDR_TYPE_HDR10;
  else if (pStream->codecpar->color_trc == AVCOL_TRC_ARIB_STD_B67) // HLG
    hdrType = StreamHdrType::HDR_TYPE_HLG;
  // Some HEVC MKVs declare BT.2020-10 in the container while the elementary
  // stream's own VUI says ARIB STD-B67. codecpar carries the container value, so
  // the stream would play with the wrong EOTF. Only break the tie for the exact
  // shape that mismatch takes: HEVC, BT.2020 primaries, and no mastering-display
  // metadata (which would make it HDR10 below). The parser fails closed, so a
  // stream it cannot read keeps the container's classification.
  else if (pStream->codecpar->codec_id == AV_CODEC_ID_HEVC &&
           pStream->codecpar->color_trc == AVCOL_TRC_BT2020_10 &&
           pStream->codecpar->color_primaries == AVCOL_PRI_BT2020 &&
           !av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                    pStream->codecpar->nb_coded_side_data,
                                    AV_PKT_DATA_MASTERING_DISPLAY_METADATA) &&
           pStream->codecpar->extradata && pStream->codecpar->extradata_size > 0)
  {
    const std::optional<uint8_t> vuiTransfer = CBitstreamConverter::hevc_extract_sps_vui_transfer(
        pStream->codecpar->extradata, pStream->codecpar->extradata_size);
    if (vuiTransfer && *vuiTransfer == AVCOL_TRC_ARIB_STD_B67)
    {
      hdrType = StreamHdrType::HDR_TYPE_HLG;
      CLog::Log(LOGINFO,
                "CDVDDemuxFFmpeg::DetermineHdrType - container declares BT.2020-10 but the HEVC "
                "SPS VUI declares ARIB STD-B67; classifying stream as HLG");
    }
  }
  // file could be SMPTE2086 which FFmpeg currently returns as unknown
  // so use the presence of static metadata to detect it
  else if (av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                   pStream->codecpar->nb_coded_side_data,
                                   AV_PKT_DATA_MASTERING_DISPLAY_METADATA))
    hdrType = StreamHdrType::HDR_TYPE_HDR10;

  return hdrType;
}
