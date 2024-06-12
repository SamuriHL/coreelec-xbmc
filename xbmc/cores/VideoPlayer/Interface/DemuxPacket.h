/*
 *  Copyright (C) 2012-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "TimingConstants.h"
#include "addons/kodi-dev-kit/include/kodi/c-api/addon-instance/inputstream/demux_packet.h"

#define DMX_SPECIALID_STREAMINFO DEMUX_SPECIALID_STREAMINFO
#define DMX_SPECIALID_STREAMCHANGE DEMUX_SPECIALID_STREAMCHANGE

#ifdef __cplusplus
extern "C"
{
#endif /* __cplusplus */

  struct DemuxPacket : DEMUX_PACKET
  {
    DemuxPacket()
    {
      pData = nullptr;
      iSize = 0;
      iStreamId = -1;
      isDualStream = false;
      isELPackage = false;
      demuxerId = -1;
      iGroupId = -1;
      subtitlePlane = -1;

      pSideData = nullptr;
      iSideDataElems = 0;

      pts = DVD_NOPTS_VALUE;
      dts = DVD_NOPTS_VALUE;
      duration = 0;
      dispTime = 0;
      recoveryPoint = false;
      timelineRestartSeq = 0;
      demuxDts = DVD_NOPTS_VALUE;

      subtitlePlane = -1;

      cryptoInfo = nullptr;
    }

    //! @brief PTS offset correction applied to the PTS and DTS.
    double m_ptsOffsetCorrection{0};
    //! @brief The part of m_ptsOffsetCorrection applied at glided (cc 5/6)
    //! Blu-ray seams, where it can also reach a parser-delayed outgoing frame.
    double m_seamOffsetCorrection{0};
    //! @brief Byte position of the PES the packet starts in, in the input
    //! stream's own position domain (-1: unknown).
    int64_t streamPos{-1};
    //! @brief The generation of streamPos's domain (the input stream's: Blu-ray
    //! title bytes restart with every playlist).
    uint32_t streamGen{0};
    //! @brief The packet's byte position in the file as the demuxer reports it
    //! (-1: unknown, as for a parsed frame after the first in a block).
    int64_t filePos{-1};
    //! @brief The stream's own dts in its 90 kHz time base, as read (INT64_MIN:
    //! none, or another time base).
    int64_t rawDts{INT64_MIN};
    //! @brief The demuxer's own dts, captured once at read time and never
    //! rewritten afterwards. dts/pts are the PLAYER's timeline: CheckContinuity
    //! shifts them by m_offset_pts at a discontinuity and blanks them to
    //! DVD_NOPTS_VALUE while a jump is unconfirmed. Neither is safe for
    //! associating packets that belong to the same coded frame, because those
    //! rewrites are applied per-stream and a Dolby Vision enhancement layer
    //! does not pass through CheckContinuity at all. Consumers that must match
    //! two streams frame-for-frame compare this instead.
    double demuxDts;
    //! @brief Non-zero on the first packet of a timeline restart (e.g. a
    //! Blu-ray seamless playitem boundary), carrying a per-jump sequence
    //! number. Stamped by CheckContinuity, which detects the jump before it
    //! rewrites the timestamps that would otherwise reveal it. A sequence
    //! number rather than a flag because the transport re-delivers the same
    //! packet - on every AddData retry, and on the VC_FLUSHED/VC_REOPEN replay
    //! - and a consumer must act on each jump exactly once.
    uint32_t timelineRestartSeq;
    //! @brief Indicate package is from a Dolby Vision dual stream source.
    bool isDualStream;
    //! @brief Indicate package is from a Dolby Vision enhancement layer.
    bool isELPackage;
    /// @brief The 3D MVC subtitle plane
    int subtitlePlane;

    //! @brief Empty packet replacing input the demuxer read and dropped.
    bool m_inputDropped{false};
  };

#ifdef __cplusplus
} /* extern "C" */
#endif /* __cplusplus */
