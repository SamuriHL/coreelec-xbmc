/*
 *  Copyright (C) 2005-2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDDemux.h"
#include "DemuxStreamSSIF.h"
#include "threads/CriticalSection.h"
#include "threads/SystemClock.h"
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
}

class CDVDDemuxFFmpeg;
class CDVDInputStream;
class CURL;
struct ChapterFFmpeg;

enum class TRANSPORT_STREAM_STATE
{
  NONE,
  READY,
  NOTREADY,
};

class CDemuxStreamVideoFFmpeg : public CDemuxStreamVideo
{
public:
  explicit CDemuxStreamVideoFFmpeg(AVStream* stream) : m_stream(stream) {}
  std::string GetStreamName() override;

  std::string m_description;
protected:
  AVStream* m_stream = nullptr;
};

class CDemuxStreamAudioFFmpeg : public CDemuxStreamAudio
{
public:
  explicit CDemuxStreamAudioFFmpeg(AVStream* stream) : m_stream(stream) {}
  std::string GetStreamName() override;

  std::string m_description;
protected:
  CDVDDemuxFFmpeg* m_parent;
  AVStream* m_stream  = nullptr;
};

class CDemuxStreamSubtitleFFmpeg
  : public CDemuxStreamSubtitle
{
public:
  explicit CDemuxStreamSubtitleFFmpeg(AVStream* stream) : m_stream(stream) {}
  std::string GetStreamName() override;

  std::string m_description;
protected:
  CDVDDemuxFFmpeg* m_parent;
  AVStream* m_stream = nullptr;
};

class CDemuxParserFFmpeg
{
public:
  ~CDemuxParserFFmpeg();
  AVCodecParserContext* m_parserCtx = nullptr;
  AVCodecContext* m_codecCtx = nullptr;
};

#define FFMPEG_DVDNAV_BUFFER_SIZE 2048  // for dvd's

struct StereoModeConversionMap;

class CDVDDemuxFFmpeg : public CDVDDemux
{
public:
  CDVDDemuxFFmpeg();
  ~CDVDDemuxFFmpeg() override;

  bool Open(const std::shared_ptr<CDVDInputStream>& pInput, bool streaminfo = true, bool fileinfo = false);
  void Dispose();
  bool Reset() override ;
  void Flush() override;
  void Abort() override;
  void MarkBroken() override;
  int64_t GetSourceReadBytes() override { return m_sourceReadBytes; }
  void SetSpeed(int iSpeed) override;
  std::string GetFileName() override;

  DemuxPacket* Read() override;
  bool IsAtEnd() const override { return m_pkt.result == AVERROR_EOF; }
  DemuxPacket* ReadInternal(bool keep);

  bool SeekTime(double time, bool backwards = false, double* startpts = NULL) override;
  bool SeekByte(int64_t pos);
  int GetStreamLength() override;
  CDemuxStream* GetStream(int iStreamId) const override;
  std::vector<CDemuxStream*> GetStreams() const override;
  int GetNrOfStreams() const override;
  int GetPrograms(std::vector<ProgramInfo>& programs) override;
  void SetProgram(int progId) override;

  bool SeekChapter(int chapter, double* startpts = NULL) override;
  int GetChapterCount() override;
  int GetChapter() override;
  void GetChapterName(std::string& strChapterName, int chapterIdx=-1) override;
  std::chrono::milliseconds GetChapterPos(int chapterIdx = -1) override;
  std::string GetStreamCodecName(int iStreamId) override;
  int GetPreferredVideoStream() const override { return m_dv_preferred_video_stream; }

  bool IsStreaming() const override;
  bool IsMatroska() const { return m_bMatroska; }
  //! Counts the flushes, which reset the parsers
  uint32_t GetFlushGen() const { return m_flushGen; }

  bool Aborted();

  AVFormatContext* m_pFormatContext;
  std::shared_ptr<CDVDInputStream> m_pInput;

  // Touched from the ffmpeg read callback (a free function) as well as the demux
  // and player threads, so they sit with m_pInput rather than behind protected,
  // and they are atomics.
  std::atomic<bool> m_brokenFileDetected{false};
  std::atomic<int64_t> m_sourceReadBytes{0};
  // ISS27-D3: the packet read's timeout bounds the demuxer's own work, not the source's: a read
  // the source holds (a NAS or disc stall) must not end the packet read when it returns, which
  // makes ffmpeg flush the PES it is building as a cut-short packet (mpegts) and skip the rest.
  // While set (the packet read of a non-realtime input only), the read and seek callbacks keep
  // the time left across the source's call. Demux thread only, as m_timeout.
  bool m_timeoutHeldInSource{false};
  void HoldTimeoutForSourceRead(std::chrono::milliseconds left, int64_t heldMs);
  std::chrono::milliseconds ReadTimeoutLeft() const;
  // Abort() is one-way and survives a read the timeout was held across (Open() clears it)
  std::atomic<bool> m_abortRequested{false};
  // after a read: where its data began, in the AVIO and in the input stream
  void NoteReadAnchor(int64_t ioPos);
  // the AVIO position of the next read (its pos counts the bytes read)
  int64_t ReadIoPos() const;

protected:
  friend class CDemuxStreamAudioFFmpeg;
  friend class CDemuxStreamVideoFFmpeg;
  friend class CDemuxStreamSubtitleFFmpeg;

  CDemuxStream* AddStream(int streamIdx);
  void ProbeSoftTelecine();
  void ApplySoftTelecine(int streamIdx, CDemuxStreamVideo* st);
  void CheckSoftTelecine(const AVPacket& pkt);
  void ClearPreRead();
  void AddStream(int streamIdx, CDemuxStream* stream);
  void CreateStreams(unsigned int program = UINT_MAX);
  void DisposeStreams();
  void RemoveStream(CDemuxStream *stream);
  void ClearDualLayerStreamFlags();
  void ComputePreferredVideoStream();
  void ParsePacket(AVPacket* pkt);
  void SaveProbedStreamParameters();
  void RestoreProbedStreamParameters();
  void ClearProbedStreamParameters();
  TRANSPORT_STREAM_STATE TransportStreamAudioState();
  TRANSPORT_STREAM_STATE TransportStreamVideoState();
  bool IsTransportStreamReady();
  void ResetVideoStreams();
  AVDictionary* GetFFMpegOptionsFromInput();
  double ConvertTimestamp(int64_t pts, int den, int num);
  bool IsProgramChange();
  unsigned int HLSSelectProgram();

  std::string GetStereoModeFromMetadata(AVDictionary* pMetadata);
  std::string ConvertCodecToInternalStereoMode(const std::string& mode, const StereoModeConversionMap* conversionMap);

  void GetL16Parameters(int& channels, int& samplerate);
  double SelectAspect(AVStream* st, bool& forced);

  StreamHdrType DetermineHdrType(AVStream* pStream);

  CCriticalSection m_critSection;
  std::map<int, CDemuxStream*> m_streams;
  std::map<int, std::unique_ptr<CDemuxParserFFmpeg>> m_parsers;

  AVIOContext* m_ioContext;
  // Where each read's data began in the AVIO (AVPacket.pos) and in the input
  // stream's own byte domain, with that domain's generation; one entry per
  // change. The AVIO is not seekable, so its positions only grow, and a packet
  // takes the last anchor at or before its pos: the read its bytes came from.
  // Demux thread only (the read callback runs inside av_read_frame).
  struct ReadAnchor
  {
    int64_t ioPos;
    int64_t bytePos;
    uint32_t gen;
  };
  std::deque<ReadAnchor> m_readAnchors;
  //! the title-byte position and generation of an AVIO position (false if no anchor covers it)
  bool TitleBytePos(int64_t ioPos, int64_t& pos, uint32_t& gen) const;

  // D5: ffmpeg sets AV_PKT_FLAG_CORRUPT on a PES, but a frame-delayed parser hands the flag to
  // the frame it completes while reading that PES: the one BEFORE it. The flag is therefore
  // judged on the PES it belongs to (that stream's next packet), and excused when the PES spans
  // a seam the BD input glided (the incoming clip's authored continuity restart).
  // pesbackstop_off restores judging the flagged packet itself. Demux thread only.
  bool m_pesBackstop = true;
  struct CorruptPes
  {
    int64_t end; // ffmpeg's read position when the flag surfaced, in title bytes
    uint32_t gen;
    int64_t flaggedDts; // the packet the flag arrived on, for the log
  };
  std::map<int, CorruptPes> m_corruptPes; // per stream: a flagged PES whose frame is still due
  bool CutByGlidedSeam(int64_t startIoPos, const CorruptPes& pes) const;
  static bool ParserReturnsLate(const AVStream* st);

  double   m_currentPts; // used for stream length estimation
  bool     m_bMatroska;
  uint32_t m_flushGen{0};
  bool     m_bAVI;
  bool     m_bSup;
  CDemuxStreamSSIF* m_pSSIF;
  int      m_speed;
  unsigned int m_program;
  unsigned int m_streamsInProgram;
  unsigned int m_newProgram;
  unsigned int m_initialProgramNumber;
  int m_seekStream;

  XbmcThreads::EndTime<> m_timeout;

  // Due to limitations of ffmpeg, we only can detect a program change
  // with a packet. This struct saves the packet for the next read and
  // signals STREAMCHANGE to player
  struct
  {
    AVPacket pkt;       // packet ffmpeg returned
    int      result;    // result from av_read_packet
  }m_pkt;

  struct AVCodecParametersDeleter
  {
    void operator()(AVCodecParameters* codecpar) const { avcodec_parameters_free(&codecpar); }
  };

  struct ProbedStream
  {
    std::unique_ptr<AVCodecParameters, AVCodecParametersDeleter> codecpar;
    AVRational rFrameRate{0, 0};
    AVRational avgFrameRate{0, 0};
    AVRational sampleAspectRatio{0, 0};
  };
  // What avformat_find_stream_info() established, kept across the transport stream re-open.
  std::map<int, ProbedStream> m_probedStreams;

  bool m_streaminfo;
  bool m_checkTransportStream;
  int m_displayTime = 0;
  double m_dtsAtDisplayTime;
  bool m_seekToKeyFrame = false;
  double m_startTime = 0;
  std::vector<ChapterFFmpeg> m_chapters;
  bool m_dv_dual_stream = false;

  // VC-1 film streams (by AVStream index) and the hints they replaced
  struct SoftTelecine
  {
    int fpsRate = 0;
    int fpsScale = 0;
    bool interlaced = false;
  };
  std::map<int, SoftTelecine> m_softTelecine;
  // packets ProbeSoftTelecine() read, handed out before av_read_frame()
  std::deque<AVPacket*> m_preRead;
  // uniqueId of the video stream the user's HDR-format preference selects when
  // a file offers a real choice between two full video streams; -1 otherwise.
  int m_dv_preferred_video_stream = -1;
};
