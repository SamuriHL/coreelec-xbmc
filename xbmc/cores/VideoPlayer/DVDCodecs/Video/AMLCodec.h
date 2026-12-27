/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDVideoCodec.h"
#include "cores/VideoPlayer/DVDStreamInfo.h"
#include "cores/IPlayer.h"
#include "windowing/Resolution.h"
#include "rendering/RenderSystem.h"
#include "utils/BitstreamConverter.h"
#include "utils/Geometry.h"

namespace VIDEOGEOMETRY
{
struct SAmlAxisIn;
struct SAmlAxisOut;
} // namespace VIDEOGEOMETRY

#include <deque>
#include <mutex>
#include <array>
#include <atomic>
#include <vector>

typedef struct am_private_t am_private_t;

class DllLibAmCodec;

class PosixFile;
typedef std::shared_ptr<PosixFile> PosixFilePtr;

class CProcessInfo;

struct vpp_pq_ctrl_s {
	unsigned int length;
	union {
		void *ptr;/*point to pq_ctrl_s*/
		long long ptr_length;
	};
};

struct pq_ctrl_s {
	unsigned char sharpness0_en;
	unsigned char sharpness1_en;
	unsigned char dnlp_en;
	unsigned char cm_en;
	unsigned char vadj1_en;
	unsigned char vd1_ctrst_en;
	unsigned char vadj2_en;
	unsigned char post_ctrst_en;
	unsigned char wb_en;
	unsigned char gamma_en;
	unsigned char lc_en;
	unsigned char black_ext_en;
	unsigned char chroma_cor_en;
	unsigned char reserved;
};

#define _VE_CM  'C'
#define AMVECM_IOC_S_PQ_CTRL  _IOW(_VE_CM, 0x69, struct vpp_pq_ctrl_s)
#define AMVECM_IOC_G_PQ_CTRL  _IOR(_VE_CM, 0x6a, struct vpp_pq_ctrl_s)

#define AMLVIDEO_IOC_GET_VFQ     _IOR('V', 0x01, int)

class CAMLCodec
{
public:
  CAMLCodec(CProcessInfo &processInfo);
  virtual ~CAMLCodec();

  bool          OpenDecoder(CDVDStreamInfo &hints, bool doviIsFEL, bool isDualStream = false);
  bool          Enable_vadj1();
  void          CloseDecoder();
  void          Abort();
  void          Reset();

  bool          AddData(uint8_t *pData, size_t size, double dts, double pts);

  //! A stream worker (design 17): no sleeps. Input the decoder took in part is
  //! kept here (with the bytes already in) and written first by every later
  //! call; while it is pending, and briefly after a large unit, new input is
  //! refused before any of its side effects.
  void          SetNonBlocking(bool on);
  bool          InputBlocked(); //!< services the kept input first
  bool          ServiceInput(); //!< true while some is still pending
  std::chrono::microseconds GetNextPoll(bool paused) const;
  int           GetPictureWakeFd() const;
  int           AddHDR10PData(uint8_t *pData, size_t iSize);
  CDVDVideoCodec::VCReturn GetPicture(VideoPicture* pVideoPicture);

  //! @brief Keep the tiny-IDR padding gate in step with CBitstreamConverter's.
  //! The converter can only recognise a full enhancement layer once it has
  //! parsed an RPU carrying one, which may be long after OpenDecoder copied the
  //! flag. If the converter starts appending filler while this side still thinks
  //! it does not, the idle-input threshold is short by exactly the filler size
  //! and a benign park falls through to a decoder flush.
  void          SetFelIdrPadding(bool enabled) { m_felIdrPadding = enabled; }
  //! @brief Whether the last OpenDecoder opened the decoder for Dolby Vision
  //! layers (gcodec.dv_enable: the base decoder takes the merged EL). Valid
  //! from OpenDecoder's return to the next OpenDecoder or CloseDecoder.
  bool          DvDecodeEnabled() const { return m_dvDecodeEnabled; }
  //! @brief Before OpenDecoder: false when the RPU is one CBitstreamConverter
  //! made from HDR10+ (its metadata are Kodi's, not the title's).
  void          SetDvSourceNative(bool native) { m_dvSourceNative = native; }

  void          SetSpeed(int speed);
  void          SetDrain(bool drain, bool endOfStream = false, bool inputEnd = false);
  void          WriteDrainPadding();
  void          SignalDecoderEos();
  void          ClearDecoderEos();
  void          SetHevcMvPair(int doubleWriteMode, int pocOffset)
  {
    m_hevcMvPairDoubleWrite = doubleWriteMode;
    m_hevcMvPairPocOffset = pocOffset;
    m_hevcMvPairBaseLeft = true;
  }
  void          SetHevcMvPairBaseLeft(bool baseLeft) { m_hevcMvPairBaseLeft = baseLeft; }
  //! the decoder packs the views of an MV-HEVC pair (set before OpenDecoder)
  bool          HevcMvPair() const { return m_hevcMvPairDoubleWrite != 0; }
  //! the pair's views are swapped: by the stream's eye order and the stereo invert setting
  bool          HevcMvPairSwap() const;
  void          SetVideoRect(const CRect &SrcRect, const CRect &DestRect);
  //! SetVideoRect's geometry and picture adjustments only, for a GUI pass
  //! with no new frame (nothing about whether the layer is on). Without
  //! decoderRate it leaves the decoder handle alone.
  void          ApplyVideoGeometry(const CRect &SrcRect, const CRect &DestRect, bool decoderRate);
  //! ApplyVideoGeometry's decoder side: vadj1 (with decoderRate), contrast, brightness, the
  //! rate (with decoderRate)
  void          ApplyDecoderSide(bool decoderRate);
  //! 5.V3-4: the decoder side on V (the rate at each GetPicture, the rest from V's calls);
  //! the geometry apply then leaves it alone
  void          SetDecoderSideOnV(bool on) { m_decoderSideOnV = on; }
  void          ApplyDecoderSideOnV();
  void          ApplyDecoderSettings(bool vadj1);
  void          ApplyDecoderRate();
  //! a full side-by-side or top-and-bottom picture sent as frame packing, by its input layout
  enum class FullStereoFp
  {
    NONE,
    LR,
    TB,
  };
  //! a non-MVC stream's frame packing: the HARDWAREBASED GUI mode on a frame packed row whose
  //! screen height is one full eye of the stream
  FullStereoFp  FullStereoFramePacking(RenderStereoMode guiStereoMode,
                                       uint32_t rowFlags,
                                       int rowScreenHeight,
                                       const std::string& videoStereoMode) const;
  //! ApplyVideoGeometry's frame-locked writes on a change: the 3D mode, axis and screen_mode
  void          ApplyFrameLocked(const VIDEOGEOMETRY::SAmlAxisOut& axis, FullStereoFp fullStereoFp);
  //! 5.V3-4: C's frame-locked writes, with its own inputs (the 3D call when supported, axis,
  //! screen_mode), and the layer-on, FEL step and kept clear of a shown frame
  struct SFrameLockedIn
  {
    RenderStereoMode stereoMode = RenderStereoMode::OFF;
    FullStereoFp fullStereoFp = FullStereoFp::NONE;
    bool mvHevcPair = false;
    bool mvHevcSwap = false;
    bool support3d = false;
    bool nonLinear = false;
    bool operator==(const SFrameLockedIn&) const = default;
  };
  void          ApplyFrameLockedOnC(const VIDEOGEOMETRY::SAmlAxisOut& axis, const SFrameLockedIn& in);
  void          ShowFrameOnC();
  uint32_t      SessionGen() const { return m_sessionGen.load(); }
  //! the 3D mode: MVC's, or a full side-by-side or top-and-bottom frame packing
  void          Set3dMode(RenderStereoMode guiStereoMode, FullStereoFp fullStereoFp);
  bool          IsOpened() const { return m_opened; }
  //! 5.V3-3 shadow B: the stereo string ApplyVideoGeometry reads
  std::string   VideoStereoMode() const { return m_processInfo.GetVideoStereoMode(); }
  void          SetVideoRate(int videoRate);
  uint64_t      GetOMXPts() const { return m_cur_pts; }
  uint32_t      GetBufferIndex() const { return m_bufferIndex; };
  float         GetBufferLevel(int new_chunk, int &data_len, int &free_len, int &size);
  static float  OMXPtsToSeconds(int omxpts);
  static int    OMXDurationToNs(int duration);
  int           GetAmlDuration() const;
  //! shown: set when this call queued the buffer to be shown (5.V3-4)
  int           ReleaseFrame(const uint32_t index, bool bDrop = false,
                             uint32_t sessionGen = UINT32_MAX, bool* shown = nullptr);
  // decode-session generation, bumped at every OpenDecoder: buffers carry
  // the generation they were decoded in, and ReleaseFrame refuses to QBUF a
  // previous session's index into the new v4l session (VC_REOPEN made
  // mid-stream close/open a recurring runtime path - review finding F7)
  uint32_t      GetSessionGeneration() const { return m_sessionGen.load(); }

  static int    PollFrame();
  static void   SetPollDevice(int device);

private:
  void          ShowMainVideo(const bool show);
  void          SetVideoZoom(const float zoom);
  void          SetVideoContrast(const int contrast);
  void          SetVideoBrightness(const int brightness);
  void          SetVideoSaturation(const int saturation);
  bool          OpenAmlVideo(const CDVDStreamInfo &hints);
  void          CloseAmlVideo();
  std::string   GetVfmMap(const std::string &name);
  void          SetVfmMap(const std::string &name, const std::string &map);
  int           DequeueBuffer();
  unsigned int  GetDecoderVideoRate();
  std::string   GetHDRStaticMetadata(bool dv_enable);

  DllLibAmCodec   *m_dll;
  bool             m_opened;
  // TEST (special://profile/felkeep_on, open-issues item 5): a FEL open keeps
  // the joined picture and resets the layers at its own first frame
  // 0 none, 1 waiting for the first frame, 2 layer off, back on at the next
  std::atomic<int> m_felKeepStage{0};
  bool             StepDeferredFelKeep();
  bool             m_drain = false;
  am_private_t    *am_private;
  CDVDStreamInfo   m_hints;
  int              m_speed;
  bool             m_speedFix = false; //!< 5.C, latched at OpenDecoder
  uint64_t         m_cur_pts;
  uint64_t         m_last_pts;
  // VC-1 soft telecine: output pts snapped to the 23.976 grid
  bool             m_softTelecine = false;
  double           m_filmAnchor = DVD_NOPTS_VALUE;
  double           m_filmLastRaw = DVD_NOPTS_VALUE;
  double           m_filmLastOut = DVD_NOPTS_VALUE;
  uint32_t         m_bufferIndex;

  CRect            m_dst_rect;
  CRect            m_display_rect;

  int              m_view_mode = -1;
  RenderStereoMode m_guiStereoMode = RenderStereoMode::OFF;
  RenderStereoView m_guiStereoView = RenderStereoView::OFF;
  float            m_zoom = -1.0f;
  int              m_contrast = -1;
  int              m_brightness = -1;
  bool             m_vadj1_enabled = false;
  std::atomic_bool m_decoderSideOnV{false};
  RESOLUTION       m_video_res = RES_INVALID;
  //! the stream size at OpenDecoder, for the frame packing test off V
  std::atomic<int> m_openWidth{0};
  std::atomic<int> m_openHeight{0};
  //! a full frame packing is on: written by Set3dMode only (C, or main off the path);
  //! CloseDecoder turns the mode off
  std::atomic<bool> m_fullStereoFramePacking{false};
  std::atomic<int> m_hevcMvPairDoubleWrite{0};
  int              m_hevcMvPairPocOffset{0};
  //! main's last swap write, off the path
  std::atomic<bool> m_hevcMvPairSwap{false};
  std::atomic<bool> m_hevcMvPairBaseLeft{true};

  static const unsigned int STATE_PREFILLED  = 1;
  static const unsigned int STATE_HASPTS     = 2;

  unsigned int m_state;

  PosixFilePtr     m_amlVideoFile;
  std::mutex       m_amlVideoFileMutex;
  std::atomic<uint32_t> m_sessionGen{0};
  // amlvideo's FIFO of dequeued frames, Kodi's side (CAMLCodec::ReleaseFrame);
  // guarded by m_amlVideoFileMutex
  struct OutstandingFrame
  {
    uint32_t index;
    bool dropped; // released as a drop, waiting for the frames ahead of it
  };
  std::deque<OutstandingFrame> m_outstanding;
  bool m_releaseInOrder = false;
  int QueueBack(const PosixFilePtr& amlVideoFile, uint32_t index, bool drop);
  std::string      m_defaultVfmMap;

  static std::atomic_flag  m_pollSync;
  static int m_pollDevice;
  static double m_ttd;
  CProcessInfo &m_processInfo;
  int m_decoder_timeout;
  // steady_clock, not system_clock: this is only ever differenced against
  // itself to time the decoder-stall timeout, which a wall-clock step would
  // trip (or suppress) with no decoder involvement at all.
  std::chrono::time_point<std::chrono::steady_clock> m_tp_last_frame;
  //! 5.V3-1 (log only): GetPicture calls on an open decoder (V), its pictures, and main's rate
  //! changes, since the open; read at the close, which can run on P
  std::chrono::time_point<std::chrono::steady_clock> m_diagOpenTime;
  std::atomic<uint64_t> m_diagGetPictureCalls{0};
  std::atomic<uint64_t> m_diagPictures{0};
  std::atomic<uint32_t> m_diagRateChanges{0};
  //! 5.V3-4 (log only, the cost gate): V's rate sample per GetPicture, 10 us bins, the last over 1 ms
  std::array<std::atomic<uint32_t>, 101> m_diagRateUs{};
  std::atomic<uint32_t> m_diagRateMaxUs{0};
  // 5.V3-2 shadow A (geometrytick_shadow)
  VIDEOGEOMETRY::SAmlAxisOut ComputeAmlAxisHead(CRect dst_rect, const CRect& screen,
                                                const RESOLUTION_INFO& video_res_info);
  void ShadowAxisCompare(const VIDEOGEOMETRY::SAmlAxisIn& in,
                         const VIDEOGEOMETRY::SAmlAxisOut& head,
                         const VIDEOGEOMETRY::SAmlAxisOut& now);
  int m_shadowAxisEvals = 0;
  int m_shadowAxisDiffs = 0;
  int m_shadowAxisRecords = 0;
  static constexpr uint32_t RATE_LINES = 3; //!< INFO lines per open; the rest only counted

  bool            m_buffer_level_ready;
  float           m_minimum_buffer_level;
  // stream-buffer data_len at the previous GetPicture call: the parked
  // stall clock only engages while this is UNCHANGED (idle input); a
  // changing value with no frames out is a consume-without-output wedge
  int             m_park_last_data_len{-1};
  // Dual-stream (BL+EL) DV opened in stream dec_mode: skip the stream-buffer
  // fill gate in AddData. Covers disc playitems AND file-played BL+EL m2ts
  // rips - both are fed in short segments that can EOS below any fill
  // threshold, wedging the gate in a starve/reopen loop.
  bool            m_skipBufferFillGate = false;
  // Once the decoder has been given data but the fill gate has still not opened
  // and no frame has come out for a while, dequeue anyway - a short segment can
  // decode a picture and never reach the gate, stranding it in the v4l queue.
  bool            m_starve_bypass = false;
  bool            m_no_data_since_reset = true;
  // Starve-probe clock: wall time since the fill gate was last open or input
  // last arrived. New input also releases the probe latch (m_starve_bypass).
  std::chrono::steady_clock::time_point m_probe_idle_start{};
  std::chrono::steady_clock::time_point m_probe_last_poll{};
  uint64_t        m_probe_input_seq = 0;
  uint64_t        m_probe_seen_seq = 0;
  // Profile-7 FEL: CBitstreamConverter pads a tiny IDR access unit with filler
  // data so it clears the parser's fetch quantum. That deliberately pushes a
  // parked still ABOVE the idle-input threshold below, which would turn a
  // benign park into a decoder flush - so the threshold moves with the pad.
  bool            m_felIdrPadding = false;
  bool            m_dvDecodeEnabled = false; //!< see DvDecodeEnabled()
  bool            m_dvSourceNative = false; //!< see SetDvSourceNative()
  bool            m_drainPadded = false; //!< this drain's padding is written
  bool            m_decoderEos = false; //!< end of input signalled to the decoder
  bool            m_resetAfterEos = false; //!< input resumed after one: the decoder must be reinit
  bool            m_drainEos = false; //!< the drain ends the stream (no input follows)
  bool            m_drainInputEnd = false; //!< ... because the file ended (frame mode flushes too)
  bool            m_endReached = false; //!< the decoder gave its last picture of that file
  std::chrono::steady_clock::time_point m_drainInputMoved; //!< last data_len change after the pad
  std::chrono::steady_clock::time_point m_drainLastPoll; //!< stillness counts only while polled

  // Set by a flush so a write loop in progress gives up. Written from the
  // player thread, read by the video thread.
  std::atomic_bool m_abort{false};

  bool m_nonBlocking = false;
  std::vector<uint8_t> m_pendingInput; //!< the rest of a unit the decoder took in part
  size_t m_pendingWritten = 0; //!< bytes of that unit already in the decoder
  std::chrono::steady_clock::time_point m_pendingSince;
  std::chrono::steady_clock::time_point m_feedHoldoffUntil;
  bool m_lastGateOpen = false;

  // How long a codec write has been failing, so it can be reset periodically
  // and the packet finally given up on.
  bool m_wrFailActive = false;
  std::chrono::time_point<std::chrono::steady_clock> m_tpWrFailStart;
  std::chrono::time_point<std::chrono::steady_clock> m_tpWrFailLastReset;
  std::chrono::time_point<std::chrono::steady_clock> m_tpWrFailLastWarn;
  // The idle-input park deliberately returns VC_BUFFER forever rather than
  // flushing a healthy session. That silence is right for playback and wrong
  // for diagnosis: a park that never ends looks exactly like a frozen picture
  // with nothing in the log. Report one, and its recovery.
  std::chrono::steady_clock::time_point m_park_start{};
  bool            m_park_reported = false;
  //! ISS27-D2: a starvation (P's read stalled, or its picture held) defers the stall timeout
  bool StarvationDefersTimeout();
  int64_t m_stallDeferredRead = -1; //!< the read the deferral was logged for
};
