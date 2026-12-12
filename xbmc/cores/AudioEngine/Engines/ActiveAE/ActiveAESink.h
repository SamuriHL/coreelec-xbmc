/*
 *  Copyright (C) 2010-2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/AESinkFactory.h"
#include "cores/AudioEngine/Engines/ActiveAE/ActiveAEBuffer.h"
#include "cores/AudioEngine/Interfaces/AE.h"
#include "cores/AudioEngine/Interfaces/AESink.h"
#include "threads/CriticalSection.h"
#include "threads/Event.h"
#include "threads/SystemClock.h"
#include "threads/Thread.h"
#include "utils/ActorProtocol.h"
#include "utils/AMLUtils.h"
#include "utils/StringUtils.h"

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

class CAEBitstreamPacker;

namespace ActiveAE
{
using namespace Actor;

class CEngineStats;

struct SinkConfig
{
  AEAudioFormat format;
  CEngineStats *stats;
  const std::string *device;
};

struct SinkReply
{
  AEAudioFormat format;
  const std::string* device;
  float cacheTotal;
  float latency;
  bool hasVolume;
};

class CSinkControlProtocol : public Protocol
{
public:
  CSinkControlProtocol(std::string name, CEvent* inEvent, CEvent* outEvent)
    : Protocol(std::move(name), inEvent, outEvent)
  {
  }
  enum OutSignal
  {
    CONFIGURE,
    UNCONFIGURE,
    STREAMING,
    APPFOCUSED,
    RESERVE,
    IDLECLOSE,
    VOLUME,
    FLUSH,
    TIMEOUT,
    SETSILENCETIMEOUT,
    SETNOISETYPE,
    HOLDBURSTS,
    HOLD,
  };
  enum InSignal
  {
    ACC,
    ERR,
    STATS,
  };
};

class CSinkDataProtocol : public Protocol
{
public:
  CSinkDataProtocol(std::string name, CEvent* inEvent, CEvent* outEvent)
    : Protocol(std::move(name), inEvent, outEvent)
  {
  }
  enum OutSignal
  {
    SAMPLE = 0,
    DRAIN,
  };
  enum InSignal
  {
    RETURNSAMPLE,
    ACC,
  };
};

//! the reply to CSinkControlProtocol::HOLD
struct SinkHoldReply
{
  //! a bitstream: the buffers taken back, oldest first
  std::vector<CSampleBuffer*>* handBack;
  //! PCM: the pts of the first sample that does not play; 0 = not known
  double cutMs;
};

class CActiveAESink : private CThread
{
public:
  explicit CActiveAESink(CEvent *inMsgEvent);
  ~CActiveAESink();
  //! the scheduled start (CSampleBuffer::landEpoch) the output last landed
  unsigned int GetCommittedStart() const { return m_committedStart.load(); }
  //! the engine gave up on a scheduled start: buffers still tagged with it (or
  //! an earlier one) play as they come instead of landing (epochs only grow)
  void AbandonStart(unsigned int epoch) { m_abandonedStart = epoch; }
  //! the output that landed this start was closed and its queued audio with it: the next open
  //! lands it again. Engine thread, with the sink unconfigured (no landing in flight).
  void ForgetCommittedStart(unsigned int epoch)
  {
    m_committedStart.compare_exchange_strong(epoch, 0);
  }

  void EnumerateSinkList(bool force, std::string driver);
  void EnumerateOutputDevices(AEDeviceList &devices, bool passthrough);
  std::string ValidateOuputDevice(const std::string& device, bool passthrough) const;
  void Start();
  void Dispose();
  AEDeviceType GetDeviceType(const std::string &device);
  bool HasPassthroughDevice();
  bool SupportsFormat(const std::string &device, AEAudioFormat &format);
  bool DeviceExist(std::string driver, const std::string& device);
  bool NeedIecPack() const { return m_needIecPack; }
  CSinkControlProtocol m_controlPort;
  CSinkDataProtocol m_dataPort;

protected:
  void OnStartup() override;
  void Process() override;
  void OnExit() override;
  void StateMachine(int signal, Protocol* port, Message* msg);
  void PrintSinks(std::string& driver);
  void GetDeviceFriendlyName(const std::string& device);
  void OpenSink();
  void CloseSink(bool drain = true);
  void ReturnBuffers();
  void SetSilenceTimer();
  bool NeedIECPacking();

  unsigned int OutputSamples(CSampleBuffer* samples);
  void ShadowOnPins(CSampleBuffer* samples, unsigned int writtenFrames, const AEDelayStatus& status);
  void ClearShadowPins();
  void KeepShadowEnd(); //!< ISS27-D2: nothing audible, the last audible buffer's end kept
  std::atomic<unsigned int> m_committedStart{0};
  std::atomic<unsigned int> m_abandonedStart{0};
  bool m_shadowAudible = false;
  int64_t m_shadowEndPtsUs = 0; //!< ISS27-D2: the end of the last audible buffer published
  int64_t m_shadowEndPinsNs = 0;
  int64_t m_starvedSinceNs = 0; // silence written while the clock runs
  unsigned int m_starvedBuffers = 0;
  void SwapInit(CSampleBuffer* samples);
  //! a scheduled start: pad the output so this buffer's first sample leaves at
  //! its landNs; false if it can no longer land (it is then dropped). A PCM
  //! buffer that comes late lands its later samples: skipFrames of its head go.
  bool LandScheduled(CSampleBuffer* samples, unsigned int& skipFrames);
  //! write raw packed frames from the packer, retrying a full device
  bool WritePacked(unsigned int frames);
  //! write PCM silence, retrying a full device
  bool WriteZeros(unsigned int frames);
  //! the device's delay now, from readings over one position step; *atNs: their instant
  double DelayNow(int64_t& atNs);
  //! a user pause (design §16.22): take back the written buffers from pts
  //! fromMs on that have not played, and those not yet written; they go to
  //! m_handBack, oldest first, for the engine to queue again
  void Hold(double fromMs);
  //! the same for PCM: the device plays up to the cut, fades out over a few
  //! ms and is silent after; returns the pts at the cut (0: not known)
  double HoldPcm(double fromMs);
  //! PCM content written: its position and a copy, for HoldPcm
  void LogPcmWrite(CSampleBuffer* samples, unsigned int skipFrames, uint64_t writeStart);
  //! write the copy of [start, start + frames) fading to silence; the frames written
  unsigned int WriteFadeOut(uint64_t start, unsigned int frames);
  //! give the engine its reference to buffers the device has played
  void ReleasePlayed();
  //! give the engine every held reference (the device's positions end)
  void ReleaseHeld();
  void ReleaseBuffer(CSampleBuffer* samples);

  void GenerateNoise();

  CEvent m_outMsgEvent;
  CEvent *m_inMsgEvent;
  int m_state;
  bool m_bStateMachineSelfTrigger;
  std::chrono::milliseconds m_extTimeout;
  std::chrono::minutes m_silenceTimeOut{std::chrono::minutes::zero()};
  bool m_extError;
  std::chrono::milliseconds m_extSilenceTimeout;
  bool m_extAppFocused;
  bool m_extStreaming;
  //! a held session: pause bursts even before this sink has sent audio
  bool m_extHoldBursts = false;
  bool m_extReserved{false};
  std::chrono::duration<double> m_reservedCacheTotal{};
  std::chrono::duration<double> m_reservedLatency{};
  XbmcThreads::EndTime<> m_extSilenceTimer;

  CSampleBuffer m_sampleOfSilence;
  enum
  {
    CHECK_SWAP,
    NEED_CONVERT,
    NEED_BYTESWAP,
    SKIP_SWAP,
  } m_swapState;

  std::string m_deviceFriendlyName;
  std::string m_device;
  // Guards m_sinkInfoList only. EnumerateSinkList() rebuilds the list on the sink
  // thread while readers reach it straight from other threads - the settings GUI
  // calls EnumerateOutputDevices() with no message hop - so the vector must never
  // be enumerated while it is being rewritten. Never held across sink probing.
  mutable CCriticalSection m_sinkInfoLock;
  std::vector<AE::AESinkInfo> m_sinkInfoList;
  std::unique_ptr<IAESink> m_sink;
  AEAudioFormat m_sinkFormat, m_requestedFormat;
  CEngineStats *m_stats;
  float m_volume;
  int m_sinkLatency;
  std::unique_ptr<CAEBitstreamPacker> m_packer;
  bool m_needIecPack{false};
  bool m_streamNoise;
  //! buffers written and held until they have played (CSampleBuffer::sinkHold)
  struct HeldWrite
  {
    uint64_t start; //!< the device frame of its first frame
    unsigned int frames;
    CSampleBuffer* samples;
    double ptsMs;
  };
  std::deque<HeldWrite> m_heldWrites;
  std::vector<CSampleBuffer*> m_handBack;
  bool m_lastHeld = false; //!< OutputSamples kept the buffer it was given
  //! E-AC-3 buffers gathered in the packer for a burst not yet written
  struct PendingPack
  {
    CSampleBuffer* samples;
    double ptsMs;
  };
  std::vector<PendingPack> m_packPending;
  //! PCM content written: positions only, the engine keeps the samples
  struct PcmWrite
  {
    uint64_t start;
    unsigned int frames;
    double ptsMs;
  };
  std::deque<PcmWrite> m_pcmWrites;
  //! what was written, by device frame (a ring), for the fade at a cut
  std::vector<uint8_t> m_pcmCopy;
};

}
