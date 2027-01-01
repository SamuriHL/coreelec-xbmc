/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "AMLFrameMetadata.h"
#include "DVDVideoCodec.h"
#include "DVDStreamInfo.h"
#include "DecodeOrderPts.h"
#include "threads/CriticalSection.h"
#include "cores/VideoPlayer/Buffers/VideoBuffer.h"
#include "utils/BitstreamConverter.h"
#include "utils/HevcMultiviewRewriter.h"
#include "utils/MVCFrameNumRewriter.h"
#include "utils/MVCOffsetMetadata.h"

#include <memory>
#include <set>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <vector>

class CAMLCodec;
struct mpeg2_sequence;
struct h264_sequence;
class CBitstreamParser;
class CBitstreamConverter;

class CDVDVideoCodecAmlogic;

// data, size, isELPackage, dts
// data, size, isEL, dts, pts, demuxDts. dts/pts are the player timeline and are
// what the merged access unit is fed on; demuxDts is the demuxer's untouched
// dts and is the only field the BL/EL pairing may compare.
typedef std::tuple<uint8_t*, uint32_t, bool, double, double, double> DLDemuxPacket;

class CAMLVideoBuffer : public CVideoBuffer
{
public:
  CAMLVideoBuffer(int id) : CVideoBuffer(id) {};
  void Set(CDVDVideoCodecAmlogic* codec,
           std::shared_ptr<CAMLCodec> amlcodec,
           uint64_t omxPts,
           int amlDuration,
           uint32_t bufferIndex,
           uint32_t sessionGen,
           uint32_t metadataToken,
           uint32_t frameSeq,
           bool metaLog)
  {
    m_codec = codec;
    m_amlCodec = amlcodec;
    m_omxPts = omxPts;
    m_amlDuration = amlDuration;
    m_bufferIndex = bufferIndex;
    m_sessionGen = sessionGen;
    m_metadataToken = metadataToken;
    m_frameSeq = frameSeq;
    m_metaLog = metaLog;
  }

  CDVDVideoCodecAmlogic* m_codec;
  std::shared_ptr<CAMLCodec> m_amlCodec;
  uint64_t m_omxPts;
  int m_amlDuration;
  uint32_t m_bufferIndex;
  // decode session the buffer belongs to (CAMLCodec::GetSessionGeneration);
  // ReleaseFrame drops indices from closed sessions
  uint32_t m_sessionGen{UINT32_MAX};
  // the picture's key in CAMLFrameMetadataStore, marked shown when queued
  uint32_t m_metadataToken{0};
  uint32_t m_frameSeq{0};
  // log the shown mark (framemeta_log)
  bool m_metaLog{false};
};

class CAMLVideoBufferPool : public IVideoBufferPool
{
public:
  virtual ~CAMLVideoBufferPool();

  virtual CVideoBuffer* Get() override;
  virtual void Return(int id) override;

private:
  CCriticalSection m_criticalSection;;
  std::vector<CAMLVideoBuffer*> m_videoBuffers;
  std::vector<int> m_freeBuffers;
};

class CDVDVideoCodecAmlogic : public CDVDVideoCodec
{
public:
  CDVDVideoCodecAmlogic(CProcessInfo &processInfo);
  virtual ~CDVDVideoCodecAmlogic();

  static std::unique_ptr<CDVDVideoCodec> Create(CProcessInfo& processInfo);
  static bool Register();

  // Required overrides
  virtual bool Open(CDVDStreamInfo &hints, CDVDCodecOptions &options) override;
  virtual bool AddData(const DemuxPacket &packet) override;
  virtual void Abort() override;
  virtual void Reset() override;
  virtual void ResetSegmentState() override;
  virtual void Reopen() override;
  virtual VCReturn GetPicture(VideoPicture* pVideoPicture) override;
  virtual void SetSpeed(int iSpeed) override;
  virtual void SetCodecControl(int flags) override;
  virtual const char* GetName(void) override { return (const char*)m_pFormatName; }
  virtual bool SupportsExtention();
  virtual int GetDataLevel() const override;
  bool SetNonBlocking(bool on) override;
  std::chrono::microseconds GetNextPoll(bool paused) override;
  bool ServiceInput() override;
  void SetDecoderSideOnV(bool on) override;
  void ApplyDecoderSideOnV() override;
  int GetPictureWakeFd() override;
  // Non-zero so VideoPlayerVideo buffers recent packets and REPLAYS them
  // after VC_FLUSHED/VC_REOPEN. Without this (base returns 0) a reopened
  // decoder stayed closed until the NEXT demuxer packet - on a still or a
  // drain there is none, so recovery never happened (review finding A5).
  // ~one GOP of packets; the player also time-caps the buffer at 10s.
  unsigned GetConvergeCount() override { return m_opened ? 30 : 0; }

protected:
  void            Close(void);
  void            FrameRateTracking(uint8_t *pData, int iSize, double dts, double pts);
  void            PlayHevcBaseView();
  // Read the CMv4.0 append settings (mode / Smart threshold / display peak) and
  // push them to m_bitstream. Called at stream open and again from AddData when
  // the settings generation moves, so changing them mid-playback takes effect.
  void            ApplyCmv40Settings();
  //void            RemoveInfo(CDVDAmlogicInfo* info);

  std::shared_ptr<CAMLCodec> m_Codec;
  bool m_nonBlocking = false;

  const char     *m_pFormatName;
  VideoPicture m_videobuffer;
  bool            m_opened;
  int             m_codecControlFlags;
  int             m_timeoutFlushCount{0};
  // reopen-escalation bound + staleness decay (review findings A6/F10)
  int             m_reopenCount{0};
  std::chrono::steady_clock::time_point m_lastTimeoutFlush{};
  CDVDStreamInfo  m_hints;
  double          m_framerate;
  int             m_video_rate;
  float           m_aspect_ratio;
  mpeg2_sequence *m_mpeg2_sequence;
  double          m_mpeg2_sequence_pts;
  h264_sequence  *m_h264_sequence;
  double          m_h264_sequence_pts;
  bool            m_has_keyframe;
  // HDR10+ -> DV 8.1 convert armed at Open; the DV engage decision is deferred to
  // AddData once the bitstream confirms HDR10+ (covers file sources too).
  bool            m_hdr10plusToDvCandidate = false;
  // CMv4.0 append live-apply: false until the stream configures CMv4.0 at all
  // (non-DV / DV-disabled streams never re-push), plus the settings generation
  // this codec last consumed.
  bool            m_cmv40Configured{false};
  unsigned int    m_cmv40SettingsGen{0};
  bool            m_cmv40SmartPinnedLogged{false};
  bool            m_cmv40StripSkippedLogged{false};

  CBitstreamParser *m_bitparser;
  CBitstreamConverter *m_bitstream;
  std::unique_ptr<CMVCOffsetMetadata> m_mvcOffsets;
  int m_subtitlePlane{CMVCOffsetMetadata::NO_PLANE};
  // MVC: avoid frame_num wrap-arounds in the MVC firmware
  std::unique_ptr<CMVCFrameNumRewriter> m_frameNumRewriter;
  std::vector<uint8_t> m_frameNumBuffer;
  std::unique_ptr<CHevcMultiviewRewriter> m_mvRewriter;
  std::vector<uint8_t> m_mvBuffer;
  int m_hevcMvPairDoubleWrite{0};
  FFmpegExtraData m_hevcBaseExtraData;
  bool m_mvRewriterFailed{false};
  bool m_mvStartRejected{false};
private:
  std::shared_ptr<CAMLVideoBufferPool> m_videoBufferPool;
  static std::atomic<bool> m_InstanceGuard;

  // BL/EL packets awaiting their partner. Bounded by m_packagesBytes: if
  // pairing never converges this list would otherwise grow until the process
  // is OOM-killed.
  std::list<DLDemuxPacket> m_packages;
  void PublishPairing();

  uint32_t m_metadataToken{0};
  // Player Information view (aml_player_info_*): this stream's token and the
  // CMv4.0 mode last handed to the converter (-1 = not configured).
  uint32_t m_playerInfoToken{0};
  int m_playerInfoCmv40{-1};
  bool m_stripHdr10Plus{false};
  bool m_dualLayer{false};
  int m_nalLengthSize{0};
  AMLFrameMetadata m_streamMeta;
  AMLFrameMetadata m_pendingMeta;
  AMLFrameMetadataPtr m_lastMeta;
  CAMLFrameMetadataSequencer m_metadataSequencer;
  CDecodeOrderPts m_decodeOrderPts;
  struct DropRange
  {
    double startDts{DVD_NOPTS_VALUE};
    double endDts{DVD_NOPTS_VALUE};
  };
  // the dts range of each run of packets added under a drop request, open while the run lasts
  std::vector<DropRange> m_dropRanges;
  // output pictures numbered from Open, the metadata of the last one, and the
  // last value put in the store's map
  uint32_t m_frameSeq{0};
  AMLFrameMetadataPtr m_frameMeta;
  AMLFrameMetadataPtr m_lastInserted;
  // after a flush or reopen the next picture starts from the value on screen
  bool m_seedPending{false};
  bool m_metaLogOn{false};
  uint64_t m_metaInserts{0};
  uint64_t m_metaPrunes{0};
  size_t m_metaMaxMap{0};
  uint64_t m_metaNoptsSkipped{0};
  void LogMetadataSummary();
  // numbers the picture just output and records its metadata in the store
  void NumberPicture();
  size_t m_packagesBytes = 0;
  bool m_packagesOverflowLogged = false;
  // A timeline restart was stamped on an incoming packet; flush the decoder
  // before the next access unit reaches it. The sequence number is what makes
  // it once-per-jump: the same packet is re-delivered on retries and on the
  // VC_FLUSHED replay.
  bool m_pendingTimelineRestart = false;
  double m_restartDemuxDts = DVD_NOPTS_VALUE; // the last timeline restart's demuxer dts
  // GetPicture returned VC_FLUSHED: the Reset() that follows is the decoder-flush replay of the
  // packets just sent, still inside the restart's window, not a seek
  bool m_flushReplayReset = false;
  uint32_t m_lastTimelineRestartSeq = 0;
  bool m_timelineRestartSeqSeeded = false;
  bool m_felIdrPaddingPushed = false;
  // BL+EL merge of a dual-layer stream, settled by the decoder open: -1 until
  // CAMLCodec::OpenDecoder has decided whether the decoder takes the EL (its
  // dv_enable), then that decision until Close or Reopen. Validated SoCs only
  // (m_dvMergeLatchOn); elsewhere the merge follows the live DV core read.
  int m_dvMerge = -1;
  bool m_dvMergeLatchOn = false;
  // the live read last seen while the merge was settled, logged when it changes
  int m_dvMergeLive = -1;
  // Free the head of m_packages, keeping m_packagesBytes in step.
  void PopPackageFront();
};
