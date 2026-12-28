/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AMLDisplay.h"
#include "DynamicDll.h"

#include "platform/linux/input/LibInputHandler.h"
#include "rendering/gles/RenderSystemGLES.h"
#include "settings/lib/ISettingCallback.h"
#include "threads/CriticalSection.h"
#include "windowing/WinSystem.h"
#include "threads/SystemClock.h"
#include "system_egl.h"
#include "utils/EGLFence.h"
#include "utils/EGLUtils.h"
#include "windowing/Resolution.h"

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include <gbm.h>

class IDispResource;

namespace KODI::WINDOWING::AML
{
struct SDriveJob;
}

//! 5.B3-7b (O1): the one reply of a W hotplug job, applied by main's MessagePump
struct SHotplugReply
{
  enum class Kind
  {
    ECHO,
    INVALID_READ,
    WAIT_TIMEOUT,
    THROW,
    LOSS,
    LOSS_CAPSFAIL,
    RESTORE,
    REASSERT,
    RETRY_NOOP,
    RETRY_RESTORE,
    RESTORE_DEFERRED, //!< 5.E2-11 D2.2: caps done, no commit (row 10b)
  };
  static const char* KindName(Kind kind);

  uint64_t replyId{0};
  uint64_t upTo{0}; //!< the receipts this reply answers
  Kind kind{Kind::THROW};
  //! the caps step ran: main sets the visibilities and the DV_LED value from these
  bool hasCaps{false};
  bool deviceDv{false};
  bool sinkDv{false};
  bool hdrDisplay{false};
  std::optional<int> dvLed; //!< the DV_LED clamp result (a DV sink), the value W's Restore used
  //! a multi-mode list: the probe's entries for main's table, by value, and the one RES_DESKTOP
  //! takes (RefreshResolutions' live-mode rule; -1 keeps it)
  bool hasTable{false};
  std::vector<RESOLUTION_INFO> table;
  int liveIndex{-1};
  //! E29A-10: while video plays RES_DESKTOP takes this row instead of liveIndex's (the live mode
  //! is the player's); -1 keeps RES_DESKTOP. liveIndex keeps its meaning for the Restore
  bool desktopOverride{false};
  int desktopIndex{-1};
  //! the Restore's mode set, run on W; main adopts it or maps by value (O2)
  std::shared_ptr<KODI::WINDOWING::AML::SDriveJob> restoreJob;
  //! the Restore consumes W's recorded video mode (its row, or the retry's committed row), run
  //! without a throw
  bool videoMode{false};
  // W's own facts, for its job line
  HpdRead read;
  int modes{-1};
  int64_t parkMs{-1};
  bool parkRetried{false};
  //! 5.E2-8b D5: W's run ordinal of the job (JobsStarted inside it) and the commit sequence at
  //! its end (its Restore's own when it committed)
  uint64_t runOrdinal{0};
  uint64_t commitSeq{0};
};

class CWinSystemAmlogic : public CWinSystemBase, public ISettingCallback
{
public:
  CWinSystemAmlogic();
  virtual ~CWinSystemAmlogic();

  bool InitWindowSystem() override;
  bool DestroyWindowSystem() override;

  // ISettingCallback: live-apply the Dolby Vision VSVDB max-luminance override
  // when the display-peak/override settings change during DV playback.
  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;
  //! 5.G-5 (docs/phase5_g0_design.md §4.5, T10): the VSVDB setting's body (target overrides and
  //! the EDID re-parse; nothing unless a DV stream decodes), on W: today's SETTINGS-lane job's,
  //! or a mid-play job's inside its freeze
  static void ApplyVsvdbSetting();
  //! main: a hotplug or start reply is being applied (its own replies are deferred meanwhile)
  bool ApplyingReply() const { return m_applyingReply; }
  //! main's own mode sets that failed (rejected, fell back, handler failure, given up); not
  //! the ones W deferred, held or dropped
  uint64_t FailedSets() const { return m_failedSets; }
  //! main: the mode RES_DESKTOP takes at the next UpdateResolutions()
  void KeepDesktopMode(const RESOLUTION_INFO& res);
  //! 5.G-5 (S11): dolby_vision_enable reads Y (a DV stream decodes)
  static bool DvDecoding();

  bool CreateNewWindow(const std::string& name,
                       bool fullScreen,
                       RESOLUTION_INFO& res) override;

  bool DestroyWindow() override;
  bool MessagePump() override;
  void OnSleep() override;
  void OnWake() override;
  void UpdateResolutions() override;
  bool IsHDRDisplay() override;
  CHDRCapabilities GetDisplayHDRCapabilities() const override;
  float GetGuiSdrPeakLuminance() const override;
  HDR_STATUS GetOSHDRStatus() override;
  float GetFrameLatencyAdjustment() override;
  // Player Information view: output lines (cached, see aml_player_info_get).
  DEBUG_INFO_RENDER GetDebugInfo() override;

  virtual void Register(IDispResource *resource);
  virtual void Unregister(IDispResource *resource);

  static void SettingOptionsComponentsFiller(const std::shared_ptr<const CSetting>& setting,
                                             std::vector<IntegerSettingOption>& list,
                                             int& current);

  void MonitorStart();
  void MonitorStop();

  CAMLDisplay* GetAmlDisplay() const { return m_amlDisplay.get(); }

  // DRM/KMS handles for the hardware-vsync reference clock (CVideoSyncAML).
  // CE22 runs the display on DRM (mesondrmfb), so the vsync source is the DRM
  // vblank sequence, not the legacy OSD-fb ioctl.
  int GetDRMDeviceFd() const { return m_amlDisplay ? m_amlDisplay->aml_get_Device_handle() : -1; }
  //! 5.B3-4: under hotplugworker the published DisplayState's (DISPLAYSTATE::LinkState), else
  //! today's live read of m_crtc / m_connection
  uint32_t GetDRMCrtcId() const;
  bool GetDRMConnected() const;
  //! 5.B3-4: the vblank wait, gated on GetDRMConnected's source
  bool DrmVsync();

  //! design §18.24 (P5-8): a lost display, held from the disconnect until a
  //! reset with the display connected again
  bool IsLostSpanOpen() const { return m_lostOpen.load(); }
  //! 5.E2-12b D2.4: a Restore deferred to a start is still owed
  bool RestoreOwed() const { return m_wRestoreOwed.load(); }
  //! 5.E2-12b D2.4: W's SETTLE (a set's display reset) is armed
  virtual bool SettleArmed() const { return false; }
  //! 5.E2-11 D1.1: the open Start job's T while it is not started (0: none)
  uint32_t UnstartedStartJobT() const;
  //! 5.E2-11 gate 2: T of the open start job before its commit (NOT_POSTED, QUEUED, PARKING), else 0
  uint32_t UncommittedStartJobT() const;
  //! 5.E2-11 D1.2: the walk in progress is a span's loss (not a mode set's), m_resourceSection
  bool InSpanWalk() const { return m_spanWalk; }
  //! 5.E2-11 D2.6: at the open job's clear (START, an exit, the stop), W re-queues an owed
  //! Restore 1500 ms later
  //! 5.E2-11 (code review B M-6): the player's file ended (stop, next file or open, reopen,
  //! destroyed): W drops the film row an owed re-queue would target
  void PostOwedFilmEnded(const char* why);
  //! E211-9 (main posts, W runs): a start's failed retry on an unbound connector: the lost span
  //! opens with the Restore owed and P5-9's retry armed, unless the start ended (\p current
  //! false) or the connector is bound again (\p onBound then). False when W does not run hotplug
  bool PostFailedSetUnbound(std::function<bool()> current, std::function<void()> onBound);
  void PostOwedRestoreCheck(const char* why,
                            std::chrono::milliseconds after = std::chrono::milliseconds(1500));
  //! how long the output has been disconnected (0 while connected)
  int64_t DisconnectedForMs() const;
  //! calls the resource's OnLostDisplay() when a span is open; true if it did
  bool HoldIfDisplayLost(IDispResource* resource);
  //! 5.E2-11 (code review B M-7): the same while a deferred Restore is owed (the link uncommitted)
  bool HoldIfRestoreOwed(IDispResource* resource);
  //! 5.E2-7: runs fn under the player-call guard (m_resourceSection), the lock W holds across
  //! each call into a player; tryOnly: false (fn not run) when the guard is busy
  bool RunUnderPlayerGuard(const std::function<void()>& fn, bool tryOnly);
  //! 5.E2-8b D4 step 7, P: the Start job (state QUEUED, P's CAS done) on W's START lane, never
  //! inline; false when W does not run it (no worker, or no Restore inputs latched yet). Public
  //! from E2-8b C4: the player posts it
  virtual bool PostStartJob(const std::shared_ptr<DISPLAYSTATE::SStartJob>& job) { return false; }
  //! 5.G-3, P: the mid-play job (QUEUED) as a "midplay job" request on Lane::MIDPLAY; OW's
  //! verdicts and the job's replies reach P's inbox. False when W does not run
  virtual bool PostMidPlayJob(const std::shared_ptr<DISPLAYSTATE::SStartJob>& job) { return false; }
protected:
  //! no display reset inside an open span while the output is disconnected
  bool DisplayResetAllowed() const;
  //! the reset was fanned out with the display back; row: the word's row when no reset follows
  void CloseLostSpan(const char* row = nullptr);
  // 5.E2-11 D2 (docs/phase5_e2_11_impl.md)
  //! W: a Restore deferred to the open start is owed; the next set is forced and clears it when
  //! it commits connected
  std::atomic_bool m_wRestoreOwed{false};
  //! W: the owed check's RunHotplugJob (a deferral trigger)
  bool m_wOwedRequeue{false};
  bool m_wOwedDeferredAgain{false}; //!< the re-queue met a new open start (it discharges)
  std::chrono::milliseconds m_wOwedRetryDelay{1000};
  //! W: the deferring read's dark route (B3-9a), for the forced set that discharges the debt on
  //! an unbound connector (D2.6's routing commit); a later event's seq refuses it when stale
  std::optional<SDarkRoute> m_wOwedRoute;
  //! 5.E2-11 gate 3 (W): the video's own committed set (the Start job, RM's) records the video's mode
  void RecordVideoModeAtCommit(const RESOLUTION_INFO& res, uint64_t requestId);
  //! W: the film's row a marked film set asked for (the Start job's, main's rm set's): the owed
  //! re-queue's target while the film plays with nothing of its own committed
  std::optional<DISPLAYSTATE::ModeFacts> m_wOwedFilmRow;
  //! the dark route of a hotplug job's read (nullopt: a DRM read, or dark routing off)
  std::optional<SDarkRoute> DarkRouteOf(const SHotplugReply& reply);
  //! W: the job decided on older caps: its row off W's table or another sink (D2.5)
  bool StartJobCapsChanged(const DISPLAYSTATE::SStartJob& start);
  //! 5.E2-11 (review B M-5), W: the DV_LED value a Start job's set takes (W's clamp on the sink's
  //! published caps; nullopt: no DV sink)
  std::optional<int> StartJobDvLed() const;
  std::string m_framebuffer_name;
  //! 5.B3-7b (O1): with the hotplug on W, a receipt not yet answered by a popped reply
  bool IsHotplugPending() const
  {
    return m_hotplugPending.load() ||
           (m_wHotplug.load() && m_poppedReceipt.load() < m_receiptSeq.load());
  }
  bool IsPresentationReady() const { return m_presentationReady; }
  void SetPresentationReady(bool ready) { m_presentationReady = ready; }

  EGLDisplay m_nativeDisplay;

  RenderStereoMode m_stereo_mode;

  //! main writes it; 5.B3-7b's P5-9 timer on W reads it
  std::atomic_bool m_delayDispReset;
  XbmcThreads::EndTime<> m_dispResetTimer;
  //! real_player: the display reset follows the later of the refresh-change
  //! delay and the driven sink's own lock after a mode set
  bool SinkLockedAfterModeSet();
  std::chrono::steady_clock::time_point m_modeSetAt{};
  std::chrono::milliseconds m_resetDelay{0};
  XbmcThreads::EndTime<> m_sinkLockPoll;
  int m_sinkLockedReads{0};

  CCriticalSection m_resourceSection;
  std::vector<IDispResource*> m_resources;
  //! 5.B2-1 LEDGER lines (design §4.3, log only): each lost and reset call, by the mode set
  //! or lost span it belongs to; called under m_resourceSection, except LedgerSetFailed
  void LedgerBegin(const char* kind);
  void LedgerLost(IDispResource* resource);
  void LedgerReset(IDispResource* resource, std::chrono::milliseconds delay);
  void LedgerResetDone();
  void LedgerSetFailed();
  //! 5.B3-7a (O3, OUTPUT::OrderingOn only), m_resourceSection held: true if the reset armed for
  //! lostGen may fan out (DisplayResetAllowed() and no lost fan-out since); else the reset is
  //! dropped and logged, and its lost calls stay owed to the next reset (B2-6's union)
  bool ResetStillArmedLocked(uint64_t lostGen, const char* reset);
  //! 5.B3-7a (O3): bumped by every lost fan-out (the span's, a set's LostWalk) under
  //! OUTPUT::OrderingOn; 0 under off. Read and written under m_resourceSection
  uint64_t m_lostGen{0};
  //! main: the lost generation WSA CreateNewWindow's walk armed (its delay 0 reset, its poll)
  uint64_t m_windowLostGen{0};
  //! main: the lost generation the poll reset (m_delayDispReset) is armed for: the walk of the
  //! last set it covers (a set at delay 0 leaves an armed poll to reset for it, as today)
  uint64_t m_pollLostGen{0};
  std::atomic<uint64_t> m_ledgerSet{0};
  std::atomic_int m_ledgerLost{0};
  int m_ledgerReset{0};
  std::atomic_bool m_ledgerFailed{false};
  std::chrono::steady_clock::time_point m_ledgerAt{};
  std::unique_ptr<CLibInputHandler> m_libinput;
  bool m_force_mode_switch;
  bool m_hotplug_mode_switch{false};
  //! the set may re-clock a 1000/1001 rate difference at the live mode string
  bool m_frac_reclock{false};
  //! the last CreateNewWindow's commit was rejected by the kernel: the live mode runs on
  bool m_lastSetRejected{false};
  std::atomic<uint64_t> m_failedSets{0};
  bool m_outputWorkerStarted{false};
  //! the mode that ran at Kodi's start, when RES_DESKTOP took resolution.ini's instead
  std::optional<RESOLUTION_INFO> m_startLiveMode;
  bool m_startModeRefused{false}; //!< Kodi's first set was, and fell back once
  bool m_initDummyRead{false}; //!< RefreshResolutions read "dummy_l" before W's start
  //! 5.B2-4's switch (surface epoch, C's cleared UI buffer): OUTPUT::OutputDriveOn() and no
  //! outputdrive_skip "B2-4", read once; read only after the boot set
  static bool SurfaceEpochOn();
  //! 5.B2-5b's switch: OUTPUT::OutputDriveOn(), no outputdrive_skip "B2-5b", and B2-3 and
  //! B2-4 on; read once, at W's start (OUTPUT::ModeSetsOnW() from then on)
  static bool ModeSetsOnWSwitch();
  //! 5.B2-5c's switch: under 5.B2-5b, the lost walk right after the park; no outputdrive_skip
  //! "B2-5c" and no outputdrive_order "today" (both: B2-5b's order). Read once, at W's start
  static bool LostFirstSwitch();
  //! 5.B3-10b's switch: ModeSetsOnWSwitch()'s conditions, no hotplugworker_off and no
  //! hotplugworker_skip of a B3 step; read once, at a dark start only (before W's start)
  static bool BootSlotOn(bool coordinator);
  //! 5.B3-10b: an init read of "dummy_l" (a dark link) gives RES_DESKTOP the boot vout mode's
  //! row, before CreateGUI writes resolution.ini from it
  void KeepBootSlot(bool coordinator);
  //! hotplugworker_reinit "<period ms> <seconds>" (B3-4's gate): an injected re-init on W
  //! (park, aml_init_drmDevice, caps publish) every period, from W's start; hotplugworker only
  void StartTestReinit();
  //! CreateNewWindow's lost walk; 5.B2-5b runs it on W in main's mode set job, main waiting.
  //! Returns the lost generation it armed (5.B3-7a; 0 under off)
  uint64_t LostWalk();
  //! 5.B2-5b: CreateNewWindow's arming of the delayed reset, on main from W's reply (r1 M9),
  //! counted from W's commit
  void ArmDelayedReset(int delay, std::chrono::steady_clock::time_point modeSetAt);
  //! 5.B2-5a: W's shadow of this set's decision, run in the mode set job before the commit,
  //! then given the commit's result (set by the GLES context for one set)
  std::function<void()> m_shadowBefore;
  std::function<void(bool committed, bool notConnected)> m_shadowAfter;
  //! main writes it; 5.B2-6's SETTLE reads it on W
  std::atomic_bool m_presentationReady{false};
  //! 5.B2-6: W's SETTLE is armed (W publishes it; main's lost-span retry reads it, r1 M9)
  std::atomic_bool m_resetPending{false};
  bool m_nativeGUI;

  // 5.B3-7b: the hotplug on W (OUTPUT::HotplugOnW, live from main's first pump after W's start)
  //! W's Restore inputs the GLES context fixes at that pump (fbName, uiFormat, the coordinator and
  //! graphics plane pointers, W's backups)
  virtual void LatchRestoreInputs() {}
  //! W: the Restore's mode set, run in the hotplug job's park; its job goes in the reply
  virtual void RunRestoreOnW(SHotplugReply& reply,
                             const RESOLUTION_INFO& res,
                             std::optional<int> dvLed)
  {
  }
  //! main, MessagePump: the queued replies, unless an apply or a GC set is on main's stack
  virtual void ApplyHotplugReplies() {}
  //! 5.E2-8b D5 step 4, W: the film's committed row while an engaged start's commit is the
  //! last commit and main has not answered its adopt (a Restore's target then)
  virtual std::optional<DISPLAYSTATE::ModeFacts> PendingStartRow() { return std::nullopt; }
  //! 5.E2-11 D3.1: W, a start's SETTLE carried to the next Restore: its committed row, the target
  virtual std::optional<DISPLAYSTATE::ModeFacts> CarriedStartRow() { return std::nullopt; }
  //! W: a carried start that is no longer the open job ends (SettleDone CANCELLED)
  virtual void DropStaleCarry() {}
  //! main: a reply's table into CDisplaySettings, and RES_DESKTOP's entry published for W
  //! (throwInside: the applythrow hook's "table")
  void ApplyHotplugTable(const SHotplugReply& reply, bool throwInside);
  //! main: a reply's setting visibilities and its DV_LED value
  void ApplyHotplugCaps(const SHotplugReply& reply);
  //! main: the first entry from RES_DESKTOP with this mode string, refresh (0.01 Hz) and flags
  //! (HotplugEvent's restore match); -1 when none
  static int FindResolution(const std::string& strId, float refresh, uint32_t flags);
  //! 5.G-5 (code review r1 B2): preferred when its row is that mode, else FindResolution
  static int FindResolutionPreferring(int preferred,
                                      const std::string& strId,
                                      float refresh,
                                      uint32_t flags);
  //! main: one W retry job now, whatever the span (the recovery of a dropped Restore)
  //! committed: the mode the dropped Restore committed (DisplayState's), which the retry
  //! re-commits when W's table has it (row 1 otherwise)
  void PostHotplugRetry(const DISPLAYSTATE::ModeFacts& committed);
  std::atomic_bool m_wHotplug{false};
  //! P5-64 (main writes, W reads): a reply left GC on the old numbering (its mode not re-mapped):
  //! GC's row may be another row's facts, so W takes no video-mode record from it
  std::atomic_bool m_gcRowStale{false};
  std::atomic<uint64_t> m_receiptSeq{0};
  std::atomic<uint64_t> m_poppedReceipt{0};
  std::atomic<uint64_t> m_appliedReceipt{0};
  //! main: the last reply with videoMode that main applied with GC on a row of the new table, or
  //! dropped with no retry to re-target it; W keeps its video mode until then (D5)
  std::atomic<uint64_t> m_videoModeApplied{0};
  std::mutex m_replyMutex;
  std::deque<SHotplugReply> m_replies;
  //! main: a reply is popped and being applied (scope guarded; P5-9's timer on W reads it)
  std::atomic_bool m_applyingReply{false};
  //! main: its own mode set request is on W or being applied (W's hotplug jobs and P5-9's timer
  //! wait while it is)
  std::atomic_int m_mainRequests{0};
  //! main: set with a request, cleared at the first pump after the last one (GuiInputs then
  //! carry its result); W's hotplug jobs and P5-9's timer wait while it is set
  std::atomic_bool m_guiInputsStale{false};
  //! W counts a reply main gave up on, main uncounts it when it takes it (P5-9's timer waits)
  std::atomic_int m_lateReplies{0};
  //! main: its last pump with no request out was a modal's nested one (fold sessions), where
  //! late replies wait for the modal to close: D12, the retry and owed Restore do not wait there
  std::atomic_bool m_pumpNested{false};
  //! main: hotplug tables applied (a late reply posted before one maps its resolution by value)
  uint64_t m_hotplugTables{0};

  static std::unique_ptr<CAMLDisplay> m_amlDisplay;
  std::unique_ptr<CAMLGBMUtils> m_amlGBMUtils{nullptr};
  std::unique_ptr<KODI::UTILS::EGL::CEGLFence> m_eglFence{nullptr};
private:
  struct callback_data
  {
    struct udev_monitor* udevMonitor;
    CWinSystemAmlogic* object;
  };

  void RefreshResolutions();
  //! 5.B3-6 (OUTPUT::DetectShadowOn): at a receipt (the FD thread), one W job per collapse that
  //! classifies the event as W will from B3-7b, and only logs it ("HOTPLUG shadow")
  void PostDetectShadow();
  void RunDetectShadow(std::chrono::steady_clock::time_point posted);
  std::atomic_bool m_shadowQueued{false};
  std::atomic<uint64_t> m_shadowReceipts{0};
  // W only
  unsigned int m_shadowLastAct{0}; //!< the hpd_cb_seq of the shadow's last act
  bool m_shadowSpan{false}; //!< the shadow's own span: opened by its loss, closed by its restore
  bool m_shadowDisconnectedRead{false}; //!< hpd_state source: the last read was disconnected
  uint64_t m_shadowDisconnectedAt{0}; //!< the receipts counted just after that read
  //! 5.B3-1 (log only): the init's "startup link" line and today's per-event read line;
  //! modes < 0: the event's re-init threw (connection and modes logged "-")
  void LogStartupLink();
  void LogHotplugRead(drmModeConnection connection, int modes);
  void OpenLostSpan();

  // 5.B3-7b: the hotplug on W
  //! main, the first pump after W's start under OUTPUT::HotplugOnW: W's inputs, then the switch
  void StartHotplugOnW();
  //! a receipt (the FD thread, or main handing over its flag): one W job per collapse (O1)
  void ReceiveHotplug(bool fromFd);
  //! W: one hotplug job (retry: P5-9's, on HEAD's predicate; no receipts taken, no echo test)
  //! recover: a dropped Restore's committed mode, the retry's target (the throw recovery only)
  void RunHotplugJob(bool retry, std::optional<DISPLAYSTATE::ModeFacts> recover = std::nullopt);
  void HotplugJob(SHotplugReply& reply,
                  bool retry,
                  const std::optional<DISPLAYSTATE::ModeFacts>& recover);
  //! W, 5.B3-8: desktopMode at a reconnect's caps step, on the Restore's rows (rows[0] the slot)
  void UpdateDesktopMode(const std::vector<RESOLUTION_INFO>& rows);
  //! W, 5.B3-8: §4.7's no-player target on the Restore's rows; why: the reason, for the log
  size_t NoPlayerTarget(const std::vector<RESOLUTION_INFO>& rows,
                        const DISPLAYSTATE::GuiInputs& gui,
                        std::string& why);
  //! W: P5-9's timer, armed at a span's opening
  void ArmHotplugRetry();
  void PostHotplugRetryTick(uint64_t gen, std::chrono::milliseconds after);
  void HotplugRetryTick(uint64_t gen);
  //! main: RES_DESKTOP's entry, for W's Restore target when a reconnect's live mode is not in its
  //! table (RefreshResolutions keeps the slot then)
  void PublishMainSlot();
  //! main: hotplugworker_setafter's settings resolution change, when due
  void TestSetAfter();
  std::atomic_bool m_jobQueued{false};
  std::atomic<int64_t> m_setAfterDueMs{0};
  std::mutex m_slotMutex;
  RESOLUTION_INFO m_mainSlot;
  //! 5.B3-8 (§4.7): RES_DESKTOP's mode at the move's start (an unrouted connector's "dummy_l"
  //! entry included), set by main before any W hotplug job; W replaces it once with the boot
  //! vout mode's row (m_wSessionVout)
  DISPLAYSTATE::ModeFacts m_sessionDesktopMode;
  //! 5.B3-8: the boot vout mode and its frac_rate_policy while the session's desktop mode is
  //! another, until a reconnect's table has it; guarded by m_slotMutex
  std::string m_wSessionVout;
  int m_wSessionVoutFrac{-1};
  // W only
  uint64_t m_wUpTo{0};
  uint64_t m_wReplies{0};
  unsigned int m_wLastAct{0}; //!< the hpd_cb_seq of W's last act
  bool m_wDisconnectedRead{false}; //!< hpd_state source: the last read was disconnected
  uint64_t m_wDisconnectedAt{0}; //!< the receipts counted just after that read
  std::optional<DISPLAYSTATE::ModeFacts> m_wVideoMode; //!< HotplugEvent's m_videoModeAtHotplug
  uint64_t m_wVideoModeReply{0}; //!< the last reply whose Restore targets it (0: none)
  //! W, read once per job at its deferral check (the start's row, then the flag, then GuiInputs)
  std::optional<DISPLAYSTATE::ModeFacts> m_wJobStartRow;
  DISPLAYSTATE::GuiInputs m_wJobGui;
  bool m_wJobGuiFresh{true}; //!< m_wJobGui carries main's last adopt (a record may be taken)
  bool m_wHas2160{false}; //!< W's last table
  //! 5.E2-11 D2.5: W's last table, by value
  std::vector<RESOLUTION_INFO> m_wTable;
  bool m_wCapsChangeTaken{false}; //!< transaction_capschange, once
  //! D2.1: a Restore at step 7 deferred to the open start (row 10b); true when deferred
  bool DeferRestore(SHotplugReply& reply, bool retry);
  void OwedRestoreCheck(const char* why);
  //! 5.B3-8: "desktop"'s Restore target, re-decided at each reconnect's caps step (published
  //! with W's caps); the session's desktop mode until the first. This and its reason are also
  //! written once by main, in StartHotplugOnW, before any W hotplug job
  DISPLAYSTATE::ModeFacts m_wDesktopMode;
  std::string m_wDesktopModeWhy; //!< why it is what it is, for the target's log line
  bool m_wDeferred{false}; //!< the queued job waits for main's set (logged once)
  uint64_t m_wRetryGen{0};
  std::chrono::milliseconds m_wRetryDelay{1000};

  bool m_lostAtDisconnect{false};
  std::atomic_bool m_lostOpen{false};
  bool m_spanWalk{false}; //!< guarded by m_resourceSection
  std::atomic<int64_t> m_disconnectedSinceMs{0};
  XbmcThreads::EndTime<> m_lostRetry;
  std::chrono::milliseconds m_lostRetryDelay{1000};
  void HotplugEvent();
  void RefreshDisplayCapabilities();
  //! RefreshDisplayCapabilities' DV rows (5.B3-7b: main's reply handler sets them too)
  void SetDvVisibility(bool device_dv, bool sink_dv);
  //! the DV_LED value a sink with dv_cap takes (RefreshDisplayCapabilities' clamp; W decides it
  //! for its Restore from 5.B3-7b)
  static int DvLedClamp(int value, int dvCap);
  //! 5.V1-2: W publishes the caps to DisplayState; main waits
  void PublishDisplayCaps();
  static void FDEventCallback(int id, int fd, short revents, void *data);

  int m_fdMonitorId;

  struct udev *m_udev;
  struct callback_data m_callback_data;
  std::atomic<bool> m_hotplugPending{false};
  //! the playing video's mode at the first hotplug of a playback
  std::optional<RESOLUTION_INFO> m_videoModeAtHotplug;
};
