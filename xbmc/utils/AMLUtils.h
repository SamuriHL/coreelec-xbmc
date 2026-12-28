/*
 *  Copyright (C) 2011-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "utils/StreamDetails.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

class CDVDStreamInfo;
struct RESOLUTION_INFO;

namespace DISPLAYSTATE
{
enum DvWriter : unsigned int;
}

enum AML_SUPPORT_H264_4K2K
{
  AML_SUPPORT_H264_4K2K_UNINIT = -1,
  AML_NO_H264_4K2K,
  AML_HAS_H264_4K2K,
  AML_HAS_H264_4K2K_SAME_PROFILE
};

enum AML_DISPLAY_DV_LED
{
  AML_DV_TV_LED = 0,
  AML_DV_PLAYER_LED
};

#define HDR10_PLUS_CAP      (int)(1<<0)
#define HDR10_CAP           (int)(1<<2)
#define SMPTE_ST_2084_CAP   (int)(1<<3)
#define HLG_CAP             (int)(1<<4)

#define DV_2160p60Hz        (int)(1<<2)
#define DV_RGB_444_8BIT     (int)(1<<3)
#define LL_YCbCr_422_12BIT  (int)(1<<5)

// Dolby Vision VS10 engine output modes (kernel amdv output-mode enum). The
// VS10 engine converts the incoming HDR flavor to one of these outputs; BYPASS
// means no VS10 conversion (native passthrough).
#define DOLBY_VISION_OUTPUT_MODE_IPT         (unsigned int)(0)
#define DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL  (unsigned int)(1)
#define DOLBY_VISION_OUTPUT_MODE_HDR10       (unsigned int)(2)
#define DOLBY_VISION_OUTPUT_MODE_SDR10       (unsigned int)(3)
#define DOLBY_VISION_OUTPUT_MODE_SDR8        (unsigned int)(4)
#define DOLBY_VISION_OUTPUT_MODE_BYPASS      (unsigned int)(5)

#define AML_GXBB    0x1F
#define AML_GXL     0x21
#define AML_GXM     0x22
#define AML_G12A    0x28
#define AML_G12B    0x29
#define AML_SM1     0x2B
#define AML_SC2     0x32
#define AML_T7      0x36
#define AML_S4      0x37
#define AML_S5      0x3E
#define AML_S7      0x46
#define AML_S7D     0x47
#define AML_S6      0x48

int  aml_get_cpufamily_id();
// a test hook file special://profile/<name> exists; always false without RP_TEST_HOOKS
bool aml_test_hook(const char* name);
// the SoCs the presentation timeline work is validated on (S6, G12B): elsewhere
// the player keeps today's behaviour
bool aml_presentation_validated();
// the SoCs the GUI graphics plane route is validated on (S6, G12B), by SoC id
// only: the experimental opt-in does not turn it on (its planes differ per SoC)
bool aml_graphics_plane_validated();
// G12B with the native GUI: while a video plays, a mode of 3840x2160 or more above 30 Hz gets a
// 1920x1080 GUI. A 4K GUI plane beside heavy video above 30 Hz runs short of display bandwidth
// (pannal 81cad16053). Opt-out: advancedsettings <highrefreshvideoguifallback>.
bool aml_gui_fallback_mode(int screenWidth, int screenHeight, float refreshRate);
//! the setting, unless the fallback holds for this mode
bool aml_gui_native_for(bool settingNative, int screenWidth, int screenHeight, float refreshRate);
//! main only: re-sizes the GUI of the rows the fallback covers, but at the start not the row on
//! screen (skipIndex), which takes its size with its set; true when rows changed
bool aml_gui_fallback_playing(bool playing, const char* why, int skipIndex = -1);
//! main only: the row a set goes to takes the fallback's GUI size
void aml_gui_fallback_row(int index);
//! a set's own copy of its row takes the fallback's GUI size
void aml_gui_fallback_scale(RESOLUTION_INFO& res);
// 5.K (D-G2-7): kernel patch 0029's aml_media.knob_force_process. Written once at init
// (before W starts): 1 on a validated SoC, 0 with special://profile/knobforce_off or elsewhere
// (the kernel then behaves as unpatched). aml_knob_force_process(): the patch is present and 1
// was written and read back; false = the unpatched rule (REGIME no-toggle from 5.G2).
void aml_knob_force_process_init();
bool aml_knob_force_process();
// media_modules 0011/0015: amvdec_vc1.vc1_validated (-1: the driver's own SoC list, S6 and
// G12B). Written once at init, before any decoder opens, on T7 only: 1 with the experimental
// opt-in, -1 without it (the param outlives a Kodi restart). Any other SoC: nothing written.
void aml_vc1_validated_init();
//! 5.V3's list (Q5): the SoCs its switch is on by default on (S6; G12B from 5.G-6)
bool aml_geometrytick_validated();
//! 5.C: the decoder keeps the stream's speed across its open and a display
//! hold pauses it; the DV wait is re-armed per file (validated, A/B switch)
bool aml_codec_speed_fix();
std::string aml_get_cpufamily_name(int cpuid = -1);
bool aml_support_hevc();
bool aml_support_hevc_4k2k();
bool aml_support_hevc_8k4k();
bool aml_support_hevc_oversize_dw();
bool aml_support_hevc_10bit();
bool aml_support_h266();
bool aml_support_h264mvc();
bool aml_support_hevc_mv_pair();
//! the vh265 double write mode that packs the two views of a block_lr MV-HEVC stream on a 3D
//! display (1 at 1080p, 4 at 2160p); 0: not packed
int aml_hevc_mv_pair_double_write(const CDVDStreamInfo& hints, bool support3d);
AML_SUPPORT_H264_4K2K aml_support_h264_4k2k();
bool aml_support_vp9();
bool aml_support_av1();
bool aml_support_avs2();
bool aml_support_avs3();
bool aml_support_dolby_vision();
bool aml_dolby_vision_enabled();
bool aml_dv_core_active();
// True when this stream will leave the box as player-led low-latency Dolby
// Vision (LLDV): the DV LED setting is player-led AND the output stays Dolby
// Vision (i.e. VS10 is not converting it to HDR10/SDR). In that mode the sink
// re-acquires DV on any mid-stream CM version change, so the per-frame Smart
// CMv4.0 decision has to be pinned.
bool aml_dv_lldv_output_active();
// True when this stream will leave the box as TV-led (display-led) Dolby
// Vision: the DV LED setting is TV-led AND the output stays Dolby Vision. That
// is the only path where the sink itself parses the RPU, so it is the only one
// where rewriting the RPU's CM version can change what the TV does.
bool aml_dv_tvled_output_active();
bool aml_dv_source_engages_core();
bool aml_convert_to_dv_by_vs_engine(StreamHdrType hdrType);
bool aml_display_support_dv();
bool aml_display_support_3d();
bool aml_display_support_hdr_pq();
bool aml_display_support_hdr_hlg();
//! writes aml_media's hdr_mode (0: HDR stays HDR, 1: HDR->SDR) and records it
void aml_set_hdr_mode(int mode);
//! the hdr_mode last written by aml_set_hdr_mode is HDR->SDR (no sysfs read: the kernel's
//! default 0 until the first write)
bool aml_hdr_mode_to_sdr();
bool aml_display_support_hdr10plus();
// HDMI sink audio capabilities parsed from amhdmitx0/aud_cap (read live at
// each call - the EDID can change with the sink). Channel counts: 0 = codec
// absent, -1 = present but no channel field advertised. valid=false = node
// absent (HDMI down / non-Amlogic build); callers must not treat that as
// "no capability".
struct AMLHdmiAudioCaps
{
  bool valid{false};
  int pcm_ch{0};          // LPCM
  bool pcm_192k{false};   // optional 192kHz rate on the LPCM line
  int truehd_ch{0};       // Dolby TrueHD / Atmos-MAT
  int ddp_ch{0};          // Dolby Digital Plus
  bool ddp_atmos{false};  // DD+ Atmos (JOC) substream
  int ac3_ch{0};          // Dolby Digital
  int dtshd_ch{0};        // DTS-HD (MA / High-Res)
  int dts_ch{0};          // plain DTS (core only)
};
AMLHdmiAudioCaps aml_get_hdmi_audio_caps();
// Dolby Vision VS10 engine.
unsigned int aml_vs10_by_setting(const std::string& setting);
unsigned int aml_vs10_by_hdrtype(StreamHdrType hdrType, unsigned int bitDepth);
// the highest refresh a frame-rate multiple may reach for a stream of this HDR type: 60 when it
// is predicted to leave the box as Dolby Vision, else 0 (no cap); REL21-2
float aml_dv_refresh_multiples_limit(StreamHdrType hdrType);
// Carries the VS10 output mode resolved at stream-open (from the real source
// hdrType, before VideoPlayer fakes it to DOLBYVISION) down to CAMLCodec, which
// applies it. BYPASS means "no VS10 conversion for this stream".
void aml_dv_set_vs10_pending(unsigned int mode);
unsigned int aml_dv_get_vs10_pending();
// The resolved video-plane output mode for the current stream, recorded by
// CAMLCodec::OpenDecoder and read by CRendererAML::Configure so the GUI/OSD PQ
// encoding follows the actual output (IPT/IPT_TUNNEL/HDR10 = PQ, SDR10/SDR8 =
// SDR) rather than the source hdrType. BYPASS = DV core not forcing an output.
void aml_dv_set_output_mode(unsigned int mode, DISPLAYSTATE::DvWriter writer);
unsigned int aml_dv_get_output_mode();
bool aml_dv_wire_format_mismatch();
bool aml_dv_wire_format_is_lldv();
// Disc-session DV latch: active while a Blu-ray whose content includes Dolby
// Vision plays in navigation (menu) mode on a DV-capable display. Menu-domain
// segments without their own DV stream (FirstPlay bumpers, menu video loops)
// are VS10-mapped into the DV output instead of dropping the HDMI DV
// signalling at every DV/non-DV segment boundary - each drop is a multi-second
// TV resync (black screen) that the segment's audio plays straight through.
// Explicitly selected titles keep their native format (S&M-style format-demo
// discs must output HDR10/HDR10+ demos untouched).
void aml_dv_set_disc_session(bool active);
bool aml_dv_disc_session();
// Request the disc-session DV output engage. It is applied by the next mode set
// carrying a DV picture (aml_dv_engage_pending_disc_session), so the sink locks
// into DV once, at the film's display mode.
void aml_dv_pre_engage_disc_session();
// Called by CreateNewWindow once the display mode is set: applies a pending
// engage when the window now shows a DV picture. On W (or with no W) it runs at
// once. Off W it is posted, never waited for (codec_dv #2, 12-12): true, and
// then() runs on W right after the engage; false: nothing was posted and then()
// is not called (the caller goes on as before).
bool aml_dv_engage_pending_disc_session(bool dvPicture, std::function<void()> then = {});
bool aml_dv_disc_engage_pending();
// The same engage for a native DV file, which has no disc session: requested at
// its decoder open, applied by its mode set, released by its decoder close. The
// sink then switches into DV inside the held start, not after the clock starts.
void aml_dv_request_file_engage();
// Whether a file's engage is applied. Kept apart from aml_dv_disc_engaged(), whose
// session guards (held wire, suppressed live VS10 BYPASS) do not apply to a file.
bool aml_dv_file_engaged();
// The file's release: the ordered teardown, run by CloseDecoder once the decoder
// is closed and the video is off. Clears a request that was never applied.
void aml_dv_release_file_engage();
// Drops a file's request its mode set has not applied (no teardown).
void aml_dv_cancel_file_engage_request();
// MIXED discs (DV present on the disc, but the selected title is native
// HDR10/SDR with conform off): actively release the pre-engaged DV output -
// drop the session VSIF hold and return amdv to follow-source - so the title's
// native EOTF can signal. The hold otherwise blocks the DV signal drop this
// case needs, leaving the sink in DV against a non-DV decode (black screen).
// A later DV-output segment re-engages via aml_dv_pre_engage_disc_session().
void aml_dv_release_disc_engage();
// Whether the disc-session DV output engage is currently applied.
bool aml_dv_disc_engaged();
// The open decoder's source is real Dolby Vision (a DV profile, including the
// HDR10+ -> 8.1 conversion), not an SDR/HDR10/HLG stream the VS10 path labels
// DV with profile 0. Set by CAMLCodec::OpenDecoder, cleared by CloseDecoder.
void aml_dv_set_source_is_dv(bool isDv);
bool aml_dv_source_is_dv();
// Clear a DV core left engaged by a previous run that died before its teardown
// (crash, OOM, the JVM SIGABRT after BD-J). Call once at window-system init.
void aml_dv_recover_stale_disc_session();
unsigned int aml_dv_dolby_vision_mode();
// What the kernel's DV core puts on the wire right now (enabled and in a DV
// tunnel mode), independent of the mode Kodi last published.
bool aml_dv_core_outputs_dv();
// True when a re-decided HDMI attr would be the native one rather than the DV
// tunnel format (core disabled, or forced to HDR10/SDR output).
bool aml_dv_core_leaves_native_wire();
//! 5.E2-12a: false when W deferred, held or dropped the press (no trigger then)
bool aml_dv_set_vs10_mode(unsigned int mode);
//! 5.G-4: the VS10 write itself, on W (inside a mid-play job's freeze)
void aml_dv_set_vs10_mode_now(unsigned int mode);
// Resolve the stored "Dolby Vision" VS10 option (IPT) to the tunnel form the
// current TV-led / player-led output setting actually needs.
unsigned int aml_dv_resolve_tunnel_mode(unsigned int mode);

// What CAMLCodec::OpenDecoder decides for a stream's DV output, as a function of
// inputs taken before it (phase 5 step 5.E1b; DECIDE uses it from 5.E2)
struct AmlDvInputs
{
  bool deviceSupportsDv = false;
  bool userDisabled = false;
  bool streamIsDv = false; // the hint's HDR type after the codec's VS10/HDR10+ rewrite
  int dvProfile = 0;
  int dvBlCompat = 0; // the base layer's signal compatibility id
  bool displaySupportsDv = false;
  bool displaySupportsPq = false;
  unsigned int vs10Pending = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  bool playerLed = false;
  bool stockConvert = false;
  bool discSession = false;
  bool presentationValidated = false;
  bool fileEngageOff = false;
};

struct AmlDvDecision
{
  bool enable = false;
  unsigned int llPolicy = 0;
  int policy = -1; // the dolby_vision_policy written, -1 for none
  unsigned int outputMode = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  bool fileEngage = false;
};

AmlDvDecision aml_dv_resolve_output(const AmlDvInputs& in);

// The HDR type a stream is presented to the decoder as, in today's two stages
// (phase 5 step 5.E1b): at the stream open (CVideoPlayer::OpenStream) and at the
// first keyframe (CDVDVideoCodecAmlogic), where HDR10+ is known
struct AmlHdrOpenInputs
{
  StreamHdrType hdrType = StreamHdrType::HDR_TYPE_NONE;
  unsigned int vs10Mode = DOLBY_VISION_OUTPUT_MODE_BYPASS; // for this type, after the disc-session mapping
  bool convertByVsEngine = false; // the legacy HDR2DV/SDR2DV toggle for this type
  bool deviceSupportsDv = false;
  bool displaySupportsDv = false;
  bool hdr10plusConvert = false;
};

struct AmlHdrOpenDecision
{
  StreamHdrType hdrType = StreamHdrType::HDR_TYPE_NONE;
  unsigned int vs10Pending = DOLBY_VISION_OUTPUT_MODE_BYPASS;
};

AmlHdrOpenDecision aml_dv_resolve_stream_open(const AmlHdrOpenInputs& in);

// the codec arms the HDR10+ -> DV 8.1 conversion at its open
bool aml_dv_hdr10plus_candidate(bool deviceSupportsDv,
                                bool displaySupportsDv,
                                int dvProfile,
                                StreamHdrType hdrType,
                                bool hdr10plusConvert);

struct AmlHdrFirstFrameDecision
{
  bool toProfile81 = false; // presented as DV 8.1 from the stream's HDR10+
  bool toVs10 = false;      // presented as DV for the VS10 mapping, with vs10Pending
  unsigned int vs10Pending = DOLBY_VISION_OUTPUT_MODE_BYPASS;
};

// an armed candidate at its first keyframe; vs10ForType/convertByVsEngine for its HDR type
AmlHdrFirstFrameDecision aml_dv_resolve_first_frame(bool isHdr10Plus,
                                                    unsigned int vs10ForType,
                                                    bool convertByVsEngine);
// HDR10-output mastering peak override restated to the sink by kernel patch 0011
// (dovi.ko itself ignores it); silently no-ops on a stock kernel.
void aml_dv_apply_target_overrides(unsigned int mode);
void aml_dv_set_hdr10_osd_brightness(int nits);
// Push SETTING_COREELEC_AMLOGIC_DV_GUI_SINK_PEAK to the kernel (read per frame).
void aml_dv_apply_graphics_from_sink();
// Kernel patches 0050/0051 (display-led DV): the film's own colour format and
// the code-offset (black-level) fix. The kernel tiers SoCs (xbmc_dv_fix_tier):
// 0 neither (missing param = 0), 1 exposed, both off unless the user turns
// them on, 2 tested, film's format on by default, offset fix always on.
// supported: tier 1 or 2 and the kernel has the switch; apply pushes
// SETTING_COREELEC_AMLOGIC_DV_SOURCE_FORMAT (read per frame); source_native tells the
// kernel whether the RPU is the title's own (N: made from HDR10+).
int aml_dv_fix_tier();
bool aml_dv_source_format_supported();
// Tier 1 only: SETTING_COREELEC_AMLOGIC_DV_BLACK_FIX goes to the kernel. On
// tier 2 the kernel's own default (on) stands and Kodi writes nothing.
bool aml_dv_black_fix_exposed();
void aml_dv_apply_black_fix();
void aml_dv_apply_source_format();
void aml_dv_set_source_native(bool native);
// Dolby Vision VSVDB max-luminance override: patch the display's advertised v2
// VSVDB block and inject it via aml_media force_vsvdb/vsvdb_data. apply() reads
// the settings and enables/disables accordingly; clear() disables injection.
void aml_dv_apply_vsvdb();
void aml_dv_clear_vsvdb();
// Drop the cached genuine VSVDB; call when the attached display may have changed.
void aml_display_vsvdb_invalidate();
//! W: reads the panel's VSVDB for the decoder side to take (5.B1-3)
void aml_display_vsvdb_refill();
//! D10 (5.B1-4): writes SDR2HDR/HDR2SDR's kernel parameters, or defers them while a player is open
void aml_hdr_conversion_refresh(const char* origin);
//! VideoPlayer's start and exit; at exit a deferred change is applied
void aml_hdr_conversion_player_open(bool open);
// display-mode hold for menu-domain segments of a disc session (Sony-class
// sinks re-train on every re-clock; see AMLUtils.cpp)
void aml_set_disc_mode_hold(bool hold);
bool aml_disc_mode_hold();
//! main thread: the mode set now running is a content start that may re-clock a
//! 1000/1001 rate difference at an unchanged mode string
void aml_set_frac_reclock_request(bool request);
bool aml_frac_reclock_request();

// Disc-session resolution anchor. False until the first video segment of a disc
// session has chosen a resolution from its own content; the mode hold consults it
// so it never anchors the session to the GUI's mode. Reset at player teardown.
bool aml_disc_mode_anchored();
void aml_set_disc_mode_anchored(bool anchored);
// Display's GENUINE VSVDB v2 max luminance in nits (0 = unavailable/not v2).
// Injection-aware: reads the cached panel block, not dv_cap (which reports
// the injected block while an override is live).
int aml_display_vsvdb_max_nits();
// CMv4.0 append settings (mode / Smart threshold / display peak) live-apply.
// The settings thread bumps a generation counter; the codec compares it per
// packet and re-pushes the settings to its CBitstreamConverter when it moves.
// A counter rather than the values themselves because re-pushing the mode
// resets the per-decision logging sentinels - it must happen on change only,
// not every packet.
void aml_dv_cmv40_settings_changed();
unsigned int aml_dv_cmv40_settings_generation();
// Dolby Vision L5 active-area detection: a background thread software-decodes the
// playing file and finds the letterbox/pillarbox bars from luma; the offsets are
// injected into the DV RPU by CBitstreamConverter (no kernel params).
enum DvDetectState
{
  DV_DETECT_FAILED = 0,
  DV_DETECT_SKIP_NON16X9 = 1,
  DV_DETECT_SKIP_IMAX = 2,
  DV_DETECT_SKIPPED = 3,
  DV_DETECT_OK = 4,
  DV_DETECT_RUNNING = 5,
  DV_DETECT_INACTIVE = 6
};
void aml_dv_detect_set_file(const std::string& path);
void aml_dv_detect_active_area_start();
void aml_dv_detect_active_area_stop();
// Geometric letterbox for hard-cropped (non-16:9 coded) content: derive the
// display-scaling bars from the coded resolution and publish them as the
// active-area offsets (no pixel scan). Applied in Source/Auto (not Zero).
void aml_dv_set_geometric_active_area(int codedW, int codedH);
int aml_dv_detect_active_area_state();
// Returns true when detection has completed (state OK); fills the offsets either way.
bool aml_dv_detect_active_area_get(uint16_t& top, uint16_t& bottom, uint16_t& left,
                                   uint16_t& right);
// DV L5 "osdst": GUI thread reports OSD/subtitle visibility; the codec reads the
// combined state and pushes it to the bitstream so L5 masking can be lifted while
// an overlay is on screen (keeps OSD/subs in the letterbox bars visible).
void aml_dv_set_osd_visible(bool visible);
void aml_dv_set_subtitles_visible(bool visible);
//! 5.G2 GT-4: the subtitle half of the graphics G draws, set by C at the commit that puts them
//! on screen (main's half then carries only what main still draws: the untimed graphics)
void aml_dv_set_plane_subtitles_visible(bool visible);
//! a subtitle track on: the codec stamps frames ahead of the screen, so a per-line flag masks the
//! first frames of every line
void aml_dv_set_subtitles_enabled(bool enabled);
bool aml_dv_l5_overlay_visible();
bool aml_video_started();
//! the sink's own TMDS lock (SCDC, hdmitx sink_lock): 1 locked, 0 not, -1 unknown
int aml_hdmi_sink_locked();
//! 5.B3-1: where an HPD read came from (design §6 Detection)
enum class HpdSource
{
  CB = 0, //!< 5.KH's aml_drm hpd_cb_state, between two equal even hpd_cb_seq reads
  HPD_STATE, //!< hdmitx's hpd_state (a kernel without 5.KH)
  DRM, //!< neither node: the caller's encoder_id predicate
};
const char* aml_hpd_source_name(HpdSource source);
struct HpdRead
{
  HpdSource source{HpdSource::DRM};
  int state{-1}; //!< 1 connected, 0 not; -1 not read (DRM, or an invalid read)
  unsigned int seq{0}; //!< hpd_cb_seq; 0 without 5.KH and before the first callback
  int tries{0};
  bool valid{false}; //!< false only when every try of the CB read was torn
};
//! 5.B3-1: the HPD state the last hotplug callback acted on. Sysfs reads only, no DRM object.
//! With 5.KH (and useCb): seq, state, seq again, retried while a seq is odd or the two differ,
//! up to 8 tries, then valid false (logged ERROR). Otherwise hpd_state, seq 0; without that node
//! too, source DRM. Returns read.valid
bool aml_hpd_read(HpdRead& read, bool useCb = true);
//! hdmitx's hpd_state as it reads now: 1, 0, or -1 without the node
int aml_hdmitx_hpd_state();
//! 5.KH's hpd_cb_state and hpd_cb_seq both exist
bool aml_hpd_cb_present();
//! 5.KH's aml_drm hpd_restore exists
bool aml_hpd_restore_present();
//! 5.KH's aml_drm hpd_restore: true Y/1, false N/0; nullopt without the parameter, or for any
//! other read (logged "unreadable")
std::optional<bool> aml_hpd_restore();
//! writes it (Y or N); false without the parameter. A rejected write is only seen at the
//! stream's close, so true means "written to the node": the read-back is the authority
bool aml_set_hpd_restore(bool restore);
//! real_player 4a (design 4.3): keep the last picture across a decoder reinit
//! at a disc join. The player arms the next close; the kernel keeps the frame
//! (blackout_policy=0) until the next decoder's first frame replaces it.
void aml_keep_frame_arm(bool arm);
bool aml_keep_frame_take_arm();
void aml_set_frame_kept(bool kept);
bool aml_frame_kept();
//! blank a kept frame now (stop, no video in the next segment, open failure)
void aml_drop_kept_frame(const char* why);
//! bumped whenever disable_video is written outside CAMLCodec::ShowMainVideo
unsigned int aml_disable_video_generation();
// real_player Phase 0 measurement: the vsync-wait return time (steady_clock us)
// and whether the last present swapped a GUI frame.
void aml_note_poll_return();
int64_t aml_poll_return_us();
void aml_note_present(bool rendered);
bool aml_last_present_rendered();
// real_player Phase 2: the presentation coordinator's display fence. The display
// executor holds it across a display transaction (a mode set, the DV engage);
// the coordinator parks - no frame selection, no QBUF - until it is released.
// Acquire returns once the coordinator has acknowledged (bounded); every
// acquire and release starts a new display epoch.
//! site names the hold in the coordinator's TIMING lines
//! true once the coordinator acknowledged (or is not running); false when the 2 s bound passed
//! and the hold is held unacknowledged. epoch: the display epoch this acquire started.
bool aml_presenter_hold_acquire(const char* site, unsigned int* epoch = nullptr);
void aml_presenter_hold_release();
//! 5.B2-5b (Q5): waits up to ms more for the ack of a hold still held (the same epoch: no
//! release, no new acquire); true once acknowledged
bool aml_presenter_hold_rewait(unsigned int epoch, int ms);
struct CAmlPresenterHold
{
  explicit CAmlPresenterHold(const char* site) : m_parked(aml_presenter_hold_acquire(site, &m_epoch))
  {
  }
  ~CAmlPresenterHold() { aml_presenter_hold_release(); }
  CAmlPresenterHold(const CAmlPresenterHold&) = delete;
  CAmlPresenterHold& operator=(const CAmlPresenterHold&) = delete;
  bool Parked() const { return m_parked; }
  bool Rewait(int ms) { return m_parked = m_parked || aml_presenter_hold_rewait(m_epoch, ms); }

private:
  unsigned int m_epoch = 0;
  bool m_parked;
};
//! 5.B2-5b (S1', R4-M1): a hold is held and the coordinator's ack is for an epoch at or after
//! the outer mode set hold's acquire (a nested hold's release leaves C held on an older ack);
//! true too when the coordinator is not running
bool aml_presenter_parked();
//! the hold whose release started a display epoch; site null = not started by a hold release
struct AmlEpochHold
{
  const char* site = nullptr;
  int tid = 0;
  int64_t releaseNs = 0; //!< steady_clock
};
// coordinator side: true while held; acknowledges the hold when park is set
// (nothing of its own in flight); epoch = the current display epoch, hold = its hold
bool aml_presenter_check_hold(unsigned int& epoch, bool park = true, AmlEpochHold* hold = nullptr);
unsigned int aml_presenter_epoch();
// 5.V1-4 (MC-23): writers of the render manager's display timing inputs bump this after the
// write; the coordinator skips the wait for main after a hold only while it is unchanged since
// main's last publish. displaystate_off (or outputworker_off): no bump, today's wait.
void aml_displaystate_init(); // at W's start
bool aml_displaystate_on();
// 5.V2's switch (vconfigure), latched with display state: display state on, a validated SoC and
// no special://profile/vconfigure_off. Off before the latch.
bool aml_vconfigure_on();
//! vconfigure_skip "<substep>[,<substep>]": true for a listed 5.V2 sub-step (bisect only)
bool aml_vconfigure_skip(const std::string& substep);
// 5.V3's switch (geometrytick), latched after vconfigure: vconfigure on, no
// special://profile/geometrytick_off, and a listed SoC (aml_geometrytick_validated). Off
// before the latch.
bool aml_geometrytick_on();
//! 5.V3-3's published inputs: aml_geometrytick_on() and no geometrytick_skip "V3-3" (whose
//! dependents are V3-4, V3-5 and V3-7)
bool aml_geometrytick_inputs_on();
//! geometrytick_skip "<substep>[,<substep>]", with its dependents: true for a listed 5.V3
//! sub-step (bisect only)
bool aml_geometrytick_skip(const std::string& substep);
//! 5.V3's test hooks (Q1), read with the latch; all off by default
struct SGeometryTickHooks
{
  bool shadow = false; //!< geometrytick_shadow
  bool rateShadow = false; //!< geometrytick_rateshadow (OUTDIAG-V3 builds)
  int gfxHoldMs = 0; //!< geometrytick_gfxhold <ms>
  bool fsBeforeNotice = false; //!< geometrytick_fsbeforenotice
  bool reopenPending = false; //!< geometrytick_reopenpending
  int vadj1FailCalls = 0; //!< geometrytick_vadj1fail <n>: Enable_vadj1's first n calls fail
};
SGeometryTickHooks aml_geometrytick_hooks();
// 5.E2's switch (transaction; docs/phase5_e2_plan.md §3), latched once at W's start after the
// hotplug switches (aml_transaction_latch) and logged as "TRANSACTION on|off (<reason>)
// matrix=...". On by default where the matrix holds; special://profile/transaction_off is the
// exit. Off before the latch.
void aml_transaction_latch();
bool aml_transaction_on();
//! the latch's reason ("not latched" before it)
const char* aml_transaction_reason();
//! the E2-3..E2-5 shadows: on unless transaction_shadow_off or transaction_off (§3, L-7)
bool aml_transaction_shadow_on();
//! transaction_skip "<substep>[,<substep>]": true for a listed 5.E2 sub-step (bisect only)
bool aml_transaction_skip(const std::string& substep);
//! 5.E2-7 (docs/phase5_e2_7_impl.md D1): the transaction on with its shadows, keepsink, the
//! coordinator and the tick owner; the session predicate of E2-7's own skips (drainhook, l2)
bool aml_transaction_loss_base();
//! TxLossReal(): the base and no transaction_skip resume (the real word, RESUME, the clears)
bool aml_transaction_loss_real();
//! why the base is off ("on" when it is on)
const char* aml_transaction_loss_reason();
//! 5.E2-11 D0: TxLossInStartOn(): the real loss path and no transaction_skip lossinstart; W's
//! and P's rows for a loss inside an open start read it alone
bool aml_transaction_loss_in_start();
//! 5.E2-12a (docs/phase5_e2_12_impl.md §1): requests deferred in an engaged start's window: the
//! transaction on with its shadows and no transaction_skip fold (skip fold = E2-11)
bool aml_transaction_fold();
//! 5.E2-12a D2: fold and no transaction_skip amend
bool aml_transaction_amend();
//! 5.E2-12b (docs/phase5_e2_12b_impl.md Q5): no-video disc screens held: fold and no
//! special://profile/discscreenhold_off (read once)
bool aml_disc_screen_hold();
//! 5.E2-7b (docs/phase5_e2_7b_impl.md D1, r3 N-L2): the frozen inbox's session predicate,
//! latched once: the real loss path, no transaction_skip inbox, and the codec speed fix (no file
//! is checked per frozen pass)
bool aml_transaction_inbox();
//! 5.G-1 (docs/phase5_g0_design.md §4.0): mid-play sets take the transaction's path: the real
//! loss path and fold, unless special://profile/midplaytx_off; latched once with the inbox.
//! 5.G-6: default on wherever the transaction is (no opt-in file); midplaytx_off is the exit
bool aml_midplaytx_on();
//! 5.E2's test hooks (plan §9), read with the latch; all off by default and unused in E2-1
struct STransactionHooks
{
  int seekDelayMs = 0; //!< transaction_seekdelay <ms>: a seek in PRIME delayed (E2-9)
  bool exc1 = false; //!< transaction_exc1: sync exception 1 forced in PRIME (E2-9)
  //! transaction_nopicture <ms>|settle+<ms>: the decoder's pictures withheld (E2-9c D6, E2-11)
  std::string noPicture;
  //! transaction_audiotimecap <s>: the engaged open's audio queue time cap (E2-9c D6)
  double audioTimeCapS = 0.0;
  int reopenDelayMs = 0; //!< transaction_reopendelay <ms>: the OPEN after row 3's step (E2-10)
  //! transaction_boundarynohold: a held Blu-ray boundary released at once inside a start (E2-10)
  bool boundaryNoHold = false;
  int restoreCapsDelayMs = 0; //!< transaction_restorecapsdelay <ms>: a Restore's caps (E2-11)
  bool aeDevChange = false; //!< transaction_aedevchange: an AE device change after START (E2-10)
  bool noVideo = false; //!< transaction_novideo: the next segment's video dropped (E2-13)
  int resumeDelayMs = 0; //!< transaction_resumedelay <ms>: the drain-side RESUME held (E2-13)
  std::string keepAlive; //!< transaction_keepalive novideo|reuse (E2-10, E2-13)
  //! transaction_noticeat owed|posted (E2-13); E2-8b's <trigger|changed>@<prime|posted|settle>:
  //! P raises a notice with RM's facts (trigger) or different ones (changed) at that point
  std::string noticeAt;
  //! transaction_requestat "<prime|posted|settle|lead> <pick WxH@rate[,...]|vs10 <mode>|main>
  //! [x<n>]" (E2-12a gate): P posts the request at that point, n times 50 ms apart
  std::string requestAt;
  int resumeWaitMs = 0; //!< transaction_resumewait <ms>: RESUME's vblank wait held (E2-7)
  bool exitFreeze = false; //!< transaction_exitfreeze: OnExit waits for a freeze (E2-7)
  //! transaction_forcelegacy "before|aftersync": RM's first-picture verdict forced to legacy for
  //! the engaged set, read by P before CN's opening or after the sync commit (E2-8a D8 item 8)
  std::string forceLegacy;
  //! transaction_lossat "decided": a fake_plug loss right after the word's STARTING (E2-8a D8 6)
  std::string lossAt;
  //! transaction_capforce: CN ignores the decision for the engaged set, so its 12 s cap fires
  bool capForce = false;
  //! transaction_audiofullforce: CN's audio-full bound condition held for the engaged set
  bool audioFullForce = false;
  // 5.E2-8b (docs/phase5_e2_8b_impl.md D1, D10)
  //! transaction_stopat posted|parked|committed: the Start job held there on W, up to 3000 ms
  std::string stopAt;
  bool commitFail = false; //!< transaction_commitfail: the Start job's commit fails
  //! transaction_notcommitted: the Start job's committed set replies NOT_COMMITTED
  bool notCommitted = false;
  int startDelayMs = 0; //!< transaction_startdelay <ms>: the Start job waits before its park
  int adoptStallMs = 0; //!< transaction_adoptstall <ms>: main waits before the Start reply
  //! transaction_commitstall <ms>: W sleeps inside a Start job's commit, after its lost walk (E2-9a)
  int commitStallMs = 0;
  //! transaction_adoptthrow before: main's adopt of the Start reply throws before GC's set
  std::string adoptThrow;
  // 5.E2-11 (docs/phase5_e2_11_impl.md §3)
  int decideHoldMs = 0; //!< transaction_decidehold <ms>: P's DECIDE waits (a P-loop wait)
  int queueHoldMs = 0; //!< transaction_queuehold <ms>: the Start job re-posts itself, W free
  int postHoldMs = 0; //!< transaction_posthold <ms>: P holds the decided job's post (WAIT_GUI)
  int startingHoldMs = 0; //!< transaction_startinghold <ms>: P holds STARTING after SettleDone (E211-8)
  //! transaction_startcasdelay before|after <ms>: P sleeps before the START guard, or inside it
  //! after the CAS
  std::string startCasDelayAt;
  int startCasDelayMs = 0;
  //! transaction_capschange: W's caps check reads the sink as changed once
  bool capsChange = false;
  //! transaction_latedrop: a GUI set drops the Start job just after a fullscreen exit read it
  bool lateDrop = false;
};
STransactionHooks aml_transaction_hooks();
void aml_timing_inputs_bump();
uint64_t aml_timing_inputs_gen();

// A frame queued to amvideo after vblank S is on VD1 from S+2: the vsync ISR
// takes it at S+1 and applies it through vsync RDMA at the next vsync (traced
// on S6: v4l2_qbuf, amvideo_vf_peek, drm_vblank_event, 718 of 718 frames).
constexpr int AML_VD1_PRESENT_VBLANKS = 2;
void aml_presenter_set_running(bool running);
//! 5.B2-1 test (outputdrive_cstall): withhold the ack of a mode set's park for ms
//! nth > 0: only the nth mode set's park from here on
void aml_presenter_set_test_cstall(int ms, int nth = 0);
//! test (5H-G2 parkflip, vconfigure_mainstall "<form> parkflip <ms>"): a mode set's park waits
//! (<= 500 ms, before its hold) for C's next UI commit; C then withholds that flip's event ms, so
//! the park's ack waits on a UI flip in flight, and main runs the stall form meanwhile. Main sets it
void aml_presenter_set_test_parkflip(int ms);
//! C, at a UI commit: the armed park takes this commit (returns ms to withhold, else 0)
int aml_presenter_test_parkflip_commit();
//! main, at FrameMove: the park took a commit, run the stall form now (once)
bool aml_presenter_test_parkflip_mainstall();
//! an eventfd the coordinator polls, woken by every hold acquire; -1 = none
void aml_presenter_set_wake_fd(int fd);
//! 5.V3-3: wake C (main's GUI snapshot publish); non-blocking
void aml_presenter_wake();
// true while a coordinator releases the video plane, so the GUI loop paces
// itself instead of relying on the video release's vsync wait
void aml_set_video_presenter_active(bool active);
bool aml_video_presenter_active();
int aml_amdv_wait(StreamHdrType hdrType);
void aml_set_3d_video_mode(unsigned int mode, bool framepacking_support, int view_mode);
//! The 3D mode stays for the picture a closing decoder keeps: until the next stream sets its own,
//! or the picture is dropped
void aml_keep_3d_video_mode();

// height of one eye of a full side-by-side or top-and-bottom picture, 0 for any other picture
int aml_full_stereo_eye_height(const std::string& stereoMode, int width, int height);

// Player Information view (Alt+O / action "PlayerDebugVideo", the stock video
// debug OSD - idea from CroqueMr's CB1 Player Information). Read-only: nothing
// here writes sysfs or settings or changes playback.
//  - The codec thread publishes what it already knows about the open stream:
//    aml_player_info_open() at decoder open (the hints as demuxed, before any
//    P7 -> 8.1 rewrite), aml_player_info_started() once the bitstream has been
//    parsed and the hardware decoder opened, aml_player_info_set_fel() when the
//    converter changes its FEL/MEL verdict, aml_player_info_set_cmv40() with
//    the CMv4.0 mode actually handed to the converter, and
//    aml_player_info_close() at decoder close. Each is a struct copy under a
//    mutex, once per event - never per frame.
//  - aml_player_info_get() is what the renderer and window system call while
//    the overlay is shown (render thread). It only copies cached strings; at
//    most once a second it hands a refresh to the job manager, which reads the
//    live state (hdmitx config, dv_cap VSVDB, amdv params, L5 detector,
//    settings) off the render thread. Nothing runs while the overlay is off.
class CDVDStreamInfo;
struct AMLPlayerInfoLines
{
  std::string source;     // codec, resolution, rate, bit depth
  std::string hdr;        // HDR format incl. DV profile + layers, HDR10+
  std::string mastering;  // static mastering / content light metadata
  std::string processing; // VS10 / DV core route
  std::string dvMeta;     // CMv4.0, L5, VSVDB
  std::string output;     // HDMI mode, colour format/depth, signalled EOTF
  std::string outputDv;   // DV core state on the wire
};
// open() returns a token; the other publishers take it and are ignored once a
// newer stream has opened (a successor codec can open before its predecessor
// closes). cmv40 = the effective CMv4.0 mode already resolved, -1 = none.
uint32_t aml_player_info_open(const CDVDStreamInfo& hints, const char* decoderName, int cmv40);
void aml_player_info_started(uint32_t token, bool fel, bool hdr10plus, bool hdr10plusToDv,
                             bool dualStream, int openedProfile);
void aml_player_info_set_fel(uint32_t token, bool fel);
void aml_player_info_set_cmv40(uint32_t token, int effectiveMode);
void aml_player_info_close(uint32_t token);
AMLPlayerInfoLines aml_player_info_get();
