/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */


#include "AMLCodec.h"
#include "windowing/amlogic/GraphicsTick.h"

#include "cores/VideoPlayer/BDStageTrace.h"
#include "DynamicDll.h"

#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "cores/VideoPlayer/Process/ProcessInfo.h"
#include "cores/VideoPlayer/VideoRenderers/RenderFlags.h"
#include "cores/VideoPlayer/VideoRenderers/RenderManager.h"
#include "filesystem/File.h"
#include "ServiceBroker.h"
#include "settings/AdvancedSettings.h"
#include "settings/DisplaySettings.h"
#include "settings/MediaSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/AMLUtils.h"
#include "cores/VideoPlayer/VideoRenderers/VideoGeometry.h"
#include "utils/BitstreamConverter.h"
#include "utils/log.h"
#include "utils/PresentationTimeline.h"
#include "windowing/amlogic/DisplayState.h"
#include "windowing/amlogic/GraphicsRegime.h"
#include "windowing/amlogic/GuiSnapshot.h"
#include "windowing/amlogic/SettingsMirror.h"
#include "windowing/amlogic/ThreadRole.h"
#include "utils/StreamDetails.h"
#include "utils/StringUtils.h"
#include "utils/TimeUtils.h"
#include "windowing/amlogic/WinSystemAmlogic.h"
#include "windowing/amlogic/WireClassProbe.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include "platform/linux/SysfsPath.h"
#include "windowing/amlogic/OutputWorker.h"

#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <queue>
#include <vector>
#include <signal.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <linux/videodev2.h>
#include <sys/poll.h>
#include <chrono>
#include <thread>
#include "aom_integer.h"
#include "obu_util.h"

namespace
{

constexpr const char* MVHEVC_SWAP_VIEWS{"/sys/module/amvdec_h265/parameters/mvhevc_swap_views"};
constexpr int HEVC_HFR_BUFFER_MARGIN{20};

std::mutex pollSyncMutex;

// the DV layer switches: the sysfs node is the same kernel control as the CRTC property, without
// m_drmSection and a blocking commit (5.B1-6); outputworker_off keeps the property
void SetDvDebug(CAMLDisplay* display, const char* cmd)
{
  if (OUTPUT::COutputWorker::SwitchedOff())
  {
    display->aml_set_drmProperty("dv_debug", DRM_MODE_OBJECT_CRTC, cmd);
    return;
  }
  CSysfsPath("/sys/class/amdolby_vision/debug", std::string(cmd));
  CLog::Log(LOGINFO, "CAMLCodec: dv_debug '{}' via sysfs", cmd);
}

}

// amcodec include
extern "C" {
#include <amcodec/codec.h>
}  // extern "C"

CEvent g_aml_sync_event;

class PosixFile
{
public:
  PosixFile() :
    m_fd(-1)
  {
  }

  PosixFile(int fd) :
    m_fd(fd)
  {
  }

  ~PosixFile()
  {
    if (m_fd >= 0)
     close(m_fd);
  }

  int Fd() const { return m_fd; }

  bool Open(const std::string &pathName, int flags)
  {
    m_fd = open(pathName.c_str(), flags);
    return m_fd >= 0;
  }

  int GetDescriptor() const { return m_fd; }

  int IOControl(unsigned long request, void *param)
  {
    return ioctl(m_fd, request, param);
  }

private:
  int m_fd;
};

typedef struct {
  bool          noblock;
  int           video_pid;
  int           video_type;
  stream_type_t stream_type;
  unsigned int  format;
  unsigned int  width;
  unsigned int  height;
  unsigned int  rate;
  unsigned int  extra;
  unsigned int  status;
  unsigned int  ratio;
  unsigned long long ratio64;
  void          *param;
  dec_mode_t    dec_mode;
  enum FRAME_BASE_VIDEO_PATH video_path;
  unsigned int  dv_enable;
} aml_generic_param;

class DllLibamCodecInterface
{
public:
  virtual ~DllLibamCodecInterface() {};

  virtual int codec_init(codec_para_t *pcodec)=0;
  virtual int codec_close(codec_para_t *pcodec)=0;
  virtual int codec_reset(codec_para_t *pcodec)=0;
  virtual int codec_pause(codec_para_t *pcodec)=0;
  virtual int codec_resume(codec_para_t *pcodec)=0;
  virtual int codec_write(codec_para_t *pcodec, void *buffer, int len)=0;
  virtual int codec_checkin_pts_us64(codec_para_t *pcodec, unsigned long long pts)=0;
  virtual int codec_checkin_hdr10p_data(codec_para_t *pcodec)=0;
  virtual int codec_get_vbuf_state(codec_para_t *pcodec, struct buf_status *buf)=0;
  virtual int codec_get_vdec_state(codec_para_t *pcodec, struct vdec_status *vdec)=0;
  virtual int codec_get_vdec_info(codec_para_t *pcodec, struct vdec_info *vdec) = 0;

  virtual int codec_init_cntl(codec_para_t *pcodec)=0;
  virtual int codec_poll_cntl(codec_para_t *pcodec)=0;
  virtual int codec_set_cntl_mode(codec_para_t *pcodec, unsigned int mode)=0;
  virtual int codec_set_eos(codec_para_t *pcodec, int is_eos)=0;
  virtual int codec_set_cntl_avthresh(codec_para_t *pcodec, unsigned int avthresh)=0;
  virtual int codec_set_cntl_syncthresh(codec_para_t *pcodec, unsigned int syncthresh)=0;

  virtual int codec_set_av_threshold(codec_para_t *pcodec, int threshold)=0;
  virtual int codec_set_video_delay_limited_ms(codec_para_t *pcodec,int delay_ms)=0;
  virtual int codec_get_video_delay_limited_ms(codec_para_t *pcodec,int *delay_ms)=0;
  virtual int codec_get_video_cur_delay_ms(codec_para_t *pcodec,int *delay_ms)=0;
};

class DllLibAmCodec : public DllDynamic, DllLibamCodecInterface
{
  // libamcodec is static linked into libamcodec.so
  DECLARE_DLL_WRAPPER(DllLibAmCodec, "libamcodec.so")

  DEFINE_METHOD1(int, codec_init,               (codec_para_t *p1))
  DEFINE_METHOD1(int, codec_close,              (codec_para_t *p1))
  DEFINE_METHOD1(int, codec_reset,              (codec_para_t *p1))
  DEFINE_METHOD1(int, codec_pause,              (codec_para_t *p1))
  DEFINE_METHOD1(int, codec_resume,             (codec_para_t *p1))
  DEFINE_METHOD3(int, codec_write,              (codec_para_t *p1, void *p2, int p3))
  DEFINE_METHOD2(int, codec_checkin_pts_us64,   (codec_para_t *p1, unsigned long long p2))
  DEFINE_METHOD1(int, codec_checkin_hdr10p_data,(codec_para_t *p1))
  DEFINE_METHOD2(int, codec_get_vbuf_state,     (codec_para_t *p1, struct buf_status * p2))
  DEFINE_METHOD2(int, codec_get_vdec_state,     (codec_para_t *p1, struct vdec_status * p2))
  DEFINE_METHOD2(int, codec_get_vdec_info,      (codec_para_t *p1, struct vdec_info * p2))

  DEFINE_METHOD1(int, codec_init_cntl,          (codec_para_t *p1))
  DEFINE_METHOD1(int, codec_poll_cntl,          (codec_para_t *p1))
  DEFINE_METHOD2(int, codec_set_cntl_mode,      (codec_para_t *p1, unsigned int p2))
  DEFINE_METHOD2(int, codec_set_eos,            (codec_para_t *p1, int p2))
  DEFINE_METHOD2(int, codec_set_cntl_avthresh,  (codec_para_t *p1, unsigned int p2))
  DEFINE_METHOD2(int, codec_set_cntl_syncthresh,(codec_para_t *p1, unsigned int p2))

  DEFINE_METHOD2(int, codec_set_av_threshold,   (codec_para_t *p1, int p2))
  DEFINE_METHOD2(int, codec_set_video_delay_limited_ms, (codec_para_t *p1, int p2))
  DEFINE_METHOD2(int, codec_get_video_delay_limited_ms, (codec_para_t *p1, int *p2))
  DEFINE_METHOD2(int, codec_get_video_cur_delay_ms, (codec_para_t *p1, int *p2))

  BEGIN_METHOD_RESOLVE()
    RESOLVE_METHOD(codec_init)
    RESOLVE_METHOD(codec_close)
    RESOLVE_METHOD(codec_reset)
    RESOLVE_METHOD(codec_pause)
    RESOLVE_METHOD(codec_resume)
    RESOLVE_METHOD(codec_write)
    RESOLVE_METHOD(codec_checkin_pts_us64)
    RESOLVE_METHOD(codec_checkin_hdr10p_data)
    RESOLVE_METHOD(codec_get_vbuf_state)
    RESOLVE_METHOD(codec_get_vdec_state)
    RESOLVE_METHOD(codec_get_vdec_info)

    RESOLVE_METHOD(codec_init_cntl)
    RESOLVE_METHOD(codec_poll_cntl)
    RESOLVE_METHOD(codec_set_cntl_mode)
    RESOLVE_METHOD(codec_set_eos)
    RESOLVE_METHOD(codec_set_cntl_avthresh)
    RESOLVE_METHOD(codec_set_cntl_syncthresh)

    RESOLVE_METHOD(codec_set_av_threshold)
    RESOLVE_METHOD(codec_set_video_delay_limited_ms)
    RESOLVE_METHOD(codec_get_video_delay_limited_ms)
    RESOLVE_METHOD(codec_get_video_cur_delay_ms)
  END_METHOD_RESOLVE()

public:
  void codec_init_para(aml_generic_param *p_in, codec_para_t *p_out)
  {
    memset(p_out, 0x00, sizeof(codec_para_t));

    // direct struct usage, we do not know which flavor
    // so just use what we get from headers and pray.
    p_out->handle             = -1; //init to invalid
    p_out->cntl_handle        = -1;
    p_out->sub_handle         = -1;
    p_out->audio_utils_handle = -1;
    p_out->has_video          = 1;
    p_out->noblock            = p_in->noblock;
    p_out->video_pid          = p_in->video_pid;
    p_out->video_type         = p_in->video_type;
    p_out->stream_type        = p_in->stream_type;
    p_out->am_sysinfo.format  = p_in->format;
    p_out->am_sysinfo.width   = p_in->width;
    p_out->am_sysinfo.height  = p_in->height;
    p_out->am_sysinfo.rate    = p_in->rate;
    p_out->am_sysinfo.extra   = p_in->extra;
    p_out->am_sysinfo.status  = p_in->status;
    p_out->am_sysinfo.ratio   = p_in->ratio;
    p_out->am_sysinfo.ratio64 = p_in->ratio64;
    p_out->am_sysinfo.param   = p_in->param;
    p_out->dec_mode           = p_in->dec_mode;
    p_out->video_path         = p_in->video_path;
    p_out->dv_enable          = p_in->dv_enable;
  }
};

//-----------------------------------------------------------------------------------
//-----------------------------------------------------------------------------------
// AppContext - Application state
#define MODE_3D_DISABLE         0x00000000
#define MODE_3D_ENABLE          0x00000001
#define MODE_3D_FA              0x00000020
#define MODE_3D_LR              0x00000101
#define MODE_3D_LR_SWITCH       0x00000501
#define MODE_3D_BT              0x00000201
#define MODE_3D_BT_SWITCH       0x00000601
#define MODE_3D_TO_2D_L         0x00000200
#define MODE_3D_TO_2D_R         0x00000400
#define MODE_3D_TO_2D_T         0x00000202
#define MODE_3D_TO_2D_B         0x00000a02
#define MODE_3D_OUT_TB          0x00010000
#define MODE_3D_OUT_LR          0x00020000
#define MODE_3D_IN_LR           0x00000004
#define MODE_3D_IN_TB           0x00000008
#define MODE_3D_FULL_LRTB       0x00000040
#define MODE_3D_FP              0x04000000

#define PTS_FREQ        90000
#define UNIT_FREQ       96000
#define AV_SYNC_THRESH  PTS_FREQ*30

#define TRICKMODE_NONE  0x00
#define TRICKMODE_I     0x01
#define TRICKMODE_FFFB  0x02

static const uint64_t UINT64_0 = 0x8000000000000000ULL;

#define EXTERNAL_PTS    (1)
#define SYNC_OUTSIDE    (2)
#define KEYFRAME_PTS_ONLY 0x100

#define CODEC_TAG_RV30  (0x30335652)
#define CODEC_TAG_RV40  (0x30345652)

#define RW_WAIT_TIME    (5 * 1000) // 20ms

#define P_PRE           (0x02000000)
#define F_PRE           (0x03000000)
#define PLAYER_SUCCESS          (0)
#define PLAYER_FAILED           (-(P_PRE|0x01))
#define PLAYER_NOMEM            (-(P_PRE|0x02))
#define PLAYER_EMPTY_P          (-(P_PRE|0x03))

#define PLAYER_WR_FAILED        (-(P_PRE|0x21))
#define PLAYER_WR_EMPTYP        (-(P_PRE|0x22))
#define PLAYER_WR_FINISH        (P_PRE|0x1)

#define PLAYER_PTS_ERROR        (-(P_PRE|0x31))
#define PLAYER_UNSUPPORT        (-(P_PRE|0x35))
#define PLAYER_CHECK_CODEC_ERROR  (-(P_PRE|0x39))

#define HDR_BUF_SIZE 1024
typedef struct hdr_buf {
    char *data;
    int size;
} hdr_buf_t;

#define DOLBY_VISION_LL_DISABLE (unsigned int)(0)
#define DOLBY_VISION_LL_YUV422  (unsigned int)(1)

#define AMDV_FOLLOW_SINK        (unsigned int)(0)
#define AMDV_FOLLOW_SOURCE      (unsigned int)(1)
#define AMDV_FORCE_OUTPUT_MODE  (unsigned int)(2)

#define AMDV_OUTPUT_MODE_IPT         (unsigned int)(0)
#define AMDV_OUTPUT_MODE_IPT_TUNNEL  (unsigned int)(1)
#define AMDV_OUTPUT_MODE_BYPASS      (unsigned int)(5)

typedef struct am_packet {
    AVPacket      avpkt;
    uint64_t      avpts;
    uint64_t      avdts;
    int           avduration;
    int           isvalid;
    int           newflag;
    int           pts_checkedin;
    uint64_t      lastpts;
    unsigned char *data;
    unsigned char *buf;
    int           data_size;
    /* Bytes codec_write accepted out of THIS access unit before a hard error.
       Non-zero means the codec is holding a partial AU: the caller must not
       simply re-send the unit, because AddData rebuilds it from pData/iSize
       and the accepted bytes would be spliced in twice. */
    int           partial_write;
    int           buf_size;
    hdr_buf_t     *hdr;
    codec_para_t  *codec;
} am_packet_t;

typedef enum {
    AM_STREAM_UNKNOWN = 0,
    AM_STREAM_TS,
    AM_STREAM_PS,
    AM_STREAM_ES,
    AM_STREAM_RM,
    AM_STREAM_AUDIO,
    AM_STREAM_VIDEO,
} pstream_type;

typedef struct am_private_t
{
  am_packet_t       am_pkt;
  hdr_buf_t         hdr_buf;
  aml_generic_param gcodec;
  codec_para_t      vcodec;

  pstream_type      stream_type;
  int               check_first_pts;

  vformat_t         video_format;
  int               video_pid;
  unsigned int      video_codec_id;
  unsigned int      video_codec_tag;
  vdec_type_t       video_codec_type;
  unsigned int      video_width;
  unsigned int      video_height;
  unsigned int      video_ratio;
  unsigned int      video_ratio64;
  unsigned int      video_rate;
  unsigned int      video_rotation_degree;
  FFmpegExtraData   extradata;
  DllLibAmCodec     *m_dll;

  int               dumpfile;
  bool              dumpdemux;
  bool              nonblocking; //!< a stream worker's decoder: no EAGAIN sleep
} am_private_t;

typedef struct vframe_states
{
  int vf_pool_size;
  int buf_free_num;
  int buf_recycle_num;
  int buf_avail_num;
} vframe_states_t;

/*************************************************************************/
/*************************************************************************/
void dumpfile_open(am_private_t *para)
{
  if (para->dumpdemux)
  {
    static int amcodec_dumpid = 0;
    char dump_path[128] = {0};
    sprintf(dump_path, "/temp/dump_amcodec-%d.dat", amcodec_dumpid++);

    para->dumpfile = open(dump_path, O_CREAT | O_RDWR, 0666);
  }
}
void dumpfile_close(am_private_t *para)
{
  if (para->dumpdemux && para->dumpfile != -1)
    close(para->dumpfile), para->dumpfile = -1;
}
void dumpfile_write(am_private_t *para, void* buf, int bufsiz)
{
  if (!buf)
  {
    CLog::Log(LOGERROR, "dumpfile_write: wtf ? buf is null, bufsiz({:d})", bufsiz);
    return;
  }

  if (para->dumpdemux && para->dumpfile != -1)
    write(para->dumpfile, buf, bufsiz);
}

static vformat_t codecid_to_vformat(enum AVCodecID id)
{
  vformat_t format;
  switch (id)
  {
    case AV_CODEC_ID_MPEG1VIDEO:
    case AV_CODEC_ID_MPEG2VIDEO:
      format = VFORMAT_MPEG12;
      break;
    case AV_CODEC_ID_H263:
    case AV_CODEC_ID_MPEG4:
    case AV_CODEC_ID_H263P:
    case AV_CODEC_ID_H263I:
    case AV_CODEC_ID_MSMPEG4V2:
    case AV_CODEC_ID_MSMPEG4V3:
    case AV_CODEC_ID_FLV1:
      format = VFORMAT_MPEG4;
      break;
    case AV_CODEC_ID_RV10:
    case AV_CODEC_ID_RV20:
    case AV_CODEC_ID_RV30:
    case AV_CODEC_ID_RV40:
      format = VFORMAT_REAL;
      break;
    case AV_CODEC_ID_H264:
      format = VFORMAT_H264;
      break;
    /*
    case AV_CODEC_ID_H264MVC:
      // H264 Multiview Video Coding (3d blurays)
      format = VFORMAT_H264MVC;
      break;
    */
    case AV_CODEC_ID_MJPEG:
      format = VFORMAT_MJPEG;
      break;
    case AV_CODEC_ID_VC1:
    case AV_CODEC_ID_WMV3:
      format = VFORMAT_VC1;
      break;
    case AV_CODEC_ID_VP9:
      format = VFORMAT_VP9;
      break;
    case AV_CODEC_ID_AV1:
      format = VFORMAT_AV1;
      break;
    case AV_CODEC_ID_AVS:
    case AV_CODEC_ID_CAVS:
      format = VFORMAT_AVS;
      break;
    case AV_CODEC_ID_AVS2:
      format = VFORMAT_AVS2;
      break;
    case AV_CODEC_ID_AVS3:
      format = VFORMAT_AVS3;
      break;
    case AV_CODEC_ID_HEVC:
      format = VFORMAT_HEVC;
      break;
    case AV_CODEC_ID_VVC:
      format = VFORMAT_H266;
      break;

    default:
      format = VFORMAT_UNSUPPORT;
      break;
  }

  CLog::Log(LOGDEBUG, "codecid_to_vformat, id({:d}) -> vformat({:d})", (int)id, format);
  return format;
}

static vdec_type_t codec_tag_to_vdec_type(unsigned int codec_tag)
{
  vdec_type_t dec_type;
  switch (codec_tag)
  {
    case CODEC_TAG_MJPEG:
    case CODEC_TAG_mjpeg:
    case CODEC_TAG_jpeg:
    case CODEC_TAG_mjpa:
      // mjpeg
      dec_type = VIDEO_DEC_FORMAT_MJPEG;
      break;
    case CODEC_TAG_XVID:
    case CODEC_TAG_xvid:
    case CODEC_TAG_XVIX:
      // xvid
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case CODEC_TAG_COL1:
    case CODEC_TAG_DIV3:
    case CODEC_TAG_MP43:
      // divx3.11
      dec_type = VIDEO_DEC_FORMAT_MPEG4_3;
      break;
    case CODEC_TAG_DIV4:
    case CODEC_TAG_DIVX:
      // divx4
      dec_type = VIDEO_DEC_FORMAT_MPEG4_4;
      break;
    case CODEC_TAG_DIV5:
    case CODEC_TAG_DX50:
    case CODEC_TAG_M4S2:
    case CODEC_TAG_FMP4:
      // divx5
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case CODEC_TAG_DIV6:
      // divx6
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case CODEC_TAG_MP4V:
    case CODEC_TAG_RMP4:
    case CODEC_TAG_MPG4:
    case CODEC_TAG_mp4v:
    case AV_CODEC_ID_MPEG4:
      // mp4
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case AV_CODEC_ID_H263:
    case CODEC_TAG_H263:
    case CODEC_TAG_h263:
    case CODEC_TAG_s263:
    case CODEC_TAG_F263:
      // h263
      dec_type = VIDEO_DEC_FORMAT_H263;
      break;
    case CODEC_TAG_AVC1:
    case CODEC_TAG_avc1:
    case CODEC_TAG_H264:
    case CODEC_TAG_h264:
    case CODEC_TAG_AMVC:
    case CODEC_TAG_MVC1:
    case AV_CODEC_ID_H264:
      // h264
      dec_type = VIDEO_DEC_FORMAT_H264;
      break;
    /*
    case AV_CODEC_ID_H264MVC:
      dec_type = VIDEO_DEC_FORMAT_H264;
      break;
    */
    case AV_CODEC_ID_RV30:
    case CODEC_TAG_RV30:
      // realmedia 3
      dec_type = VIDEO_DEC_FORMAT_REAL_8;
      break;
    case AV_CODEC_ID_RV40:
    case CODEC_TAG_RV40:
      // realmedia 4
      dec_type = VIDEO_DEC_FORMAT_REAL_9;
      break;
    case CODEC_TAG_WMV3:
      // wmv3
      dec_type = VIDEO_DEC_FORMAT_WMV3;
      break;
    case AV_CODEC_ID_VC1:
    case CODEC_TAG_VC_1:
    case CODEC_TAG_WVC1:
    case CODEC_TAG_WMVA:
      // vc1
      dec_type = VIDEO_DEC_FORMAT_WVC1;
      break;
    case AV_CODEC_ID_VP6F:
      // vp6
      dec_type = VIDEO_DEC_FORMAT_SW;
      break;
    case AV_CODEC_ID_VP9:
      dec_type = VIDEO_DEC_FORMAT_VP9;
      break;
    case AV_CODEC_ID_CAVS:
    case AV_CODEC_ID_AVS:
      // avs
      dec_type = VIDEO_DEC_FORMAT_AVS;
      break;
    case AV_CODEC_ID_AVS2:
      // avs2
      dec_type = VIDEO_DEC_FORMAT_AVS2;
      break;
    case AV_CODEC_ID_AVS3:
      // avs3
      dec_type = VIDEO_DEC_FORMAT_AVS3;
      break;
    case AV_CODEC_ID_HEVC:
      // h265
      dec_type = VIDEO_DEC_FORMAT_HEVC;
      break;
    case AV_CODEC_ID_VVC:
      // h266
      dec_type = VIDEO_DEC_FORMAT_H266;
      break;
    default:
      dec_type = VIDEO_DEC_FORMAT_UNKNOW;
      break;
  }

  CLog::Log(LOGDEBUG, "codec_tag_to_vdec_type, {:s} -> vdec_type({:d})",
    codec_tag > 0xffffff ? StringUtils::Format("codec_tag({:4.4s})", (char *)&codec_tag) : StringUtils::Format("codec_id({:d})", codec_tag), dec_type);
  return dec_type;
}

static void am_packet_init(am_packet_t *pkt)
{
  memset(&pkt->avpkt, 0, sizeof(AVPacket));
  pkt->avpts      = 0;
  pkt->avdts      = 0;
  pkt->avduration = 0;
  pkt->isvalid    = 0;
  pkt->newflag    = 1;
  pkt->pts_checkedin = 0;
  pkt->lastpts    = UINT64_0;
  pkt->data       = NULL;
  pkt->buf        = NULL;
  pkt->data_size  = 0;
  pkt->buf_size   = 0;
  pkt->hdr        = NULL;
  pkt->codec      = NULL;
}

void am_packet_release(am_packet_t *pkt)
{
  if (pkt->buf != NULL)
    free(pkt->buf), pkt->buf= NULL;
  if (pkt->hdr != NULL)
  {
    if (pkt->hdr->data != NULL)
      free(pkt->hdr->data), pkt->hdr->data = NULL;
    free(pkt->hdr), pkt->hdr = NULL;
  }
  av_buffer_unref(&pkt->avpkt.buf);
  pkt->codec = NULL;
}

int check_in_pts(am_private_t *para, am_packet_t *pkt)
{
  if (para->stream_type == AM_STREAM_ES
    && UINT64_0 != pkt->avpts
    && para->m_dll->codec_checkin_pts_us64(pkt->codec, pkt->avpts) != 0)
  {
    CLog::Log(LOGDEBUG, "ERROR check in pts error!");
    return PLAYER_PTS_ERROR;
  }
  return PLAYER_SUCCESS;
}

static int write_header(am_private_t *para, am_packet_t *pkt)
{
    int write_bytes = 0, len = 0;

    if (pkt->hdr && pkt->hdr->size > 0) {
        if ((NULL == pkt->codec) || (NULL == pkt->hdr->data)) {
            CLog::Log(LOGDEBUG, "[write_header]codec null!");
            return PLAYER_EMPTY_P;
        }
        //some wvc1 es data not need to add header
        if (para->video_format == VFORMAT_VC1 && para->video_codec_type == VIDEO_DEC_FORMAT_WVC1) {
            if ((pkt->data) && (pkt->data_size >= 4)
              && (pkt->data[0] == 0) && (pkt->data[1] == 0)
              && (pkt->data[2] == 1) && (pkt->data[3] == 0xd || pkt->data[3] == 0xf)) {
                return PLAYER_SUCCESS;
            }
        }
        int eagain_retries = 0;
        while (1) {
            write_bytes = para->m_dll->codec_write(pkt->codec, pkt->hdr->data + len, pkt->hdr->size - len);
            if (write_bytes < 0 || write_bytes > (pkt->hdr->size - len)) {
                if (-errno != AVERROR(EAGAIN)) {
                    CLog::Log(LOGDEBUG, "ERROR:write header failed!");
                    return PLAYER_WR_FAILED;
                } else {
                    if (++eagain_retries > 100) {
                        CLog::Log(LOGDEBUG, "ERROR:write header timed out (EAGAIN)!");
                        return PLAYER_WR_FAILED;
                    }
                    usleep(RW_WAIT_TIME);
                    continue;
                }
            } else {
                dumpfile_write(para, pkt->hdr->data, write_bytes);
                len += write_bytes;
                if (len == pkt->hdr->size) {
                    break;
                }
            }
        }
    }
    return PLAYER_SUCCESS;
}

int check_avbuffer_enough(am_private_t *para, am_packet_t *pkt)
{
    return 1;
}

int write_av_packet(am_private_t *para, am_packet_t *pkt)
{
  //CLog::Log(LOGDEBUG, "write_av_packet, pkt->isvalid({:d}), pkt->data({:p}), pkt->data_size({:d})",
  //  pkt->isvalid, pkt->data, pkt->data_size);

    int write_bytes = 0, len = 0, ret;
    unsigned char *buf;
    int size;

    // do we need to check in pts or write the header ?
    if (pkt->newflag) {
        if (pkt->isvalid) {
            ret = check_in_pts(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                CLog::Log(LOGDEBUG, "check in pts failed");
                return PLAYER_WR_FAILED;
            }
        }
        if (write_header(para, pkt) == PLAYER_WR_FAILED) {
            CLog::Log(LOGDEBUG, "[{}]write header failed!", __FUNCTION__);
            return PLAYER_WR_FAILED;
        }
        if (pkt->data_size && para->vcodec.dec_mode == STREAM_TYPE_STREAM)
          pkt->newflag = 0;
        pkt->pts_checkedin = 1;
    }
    else if (para->vcodec.dec_mode == STREAM_TYPE_STREAM &&
             para->video_format == VFORMAT_HEVC &&
             pkt->isvalid && pkt->data_size && !pkt->pts_checkedin)
    {
        // STREAM mode cleared newflag after the first packet, which made the
        // pts checkin ONE-SHOT for the whole decode session: the kernel pts
        // server holds a single record, every subsequent frame's lookup
        // misses, vh265 emits pts 0, and the amlvideo bridge fabricates the
        // frame labels by dead reckoning (seed + n*duration) from an
        // accumulator that nothing resets across a mid-playback stream
        // reopen. Any seed-vs-content mismatch planted at a BD menu->feature
        // transition is then frozen into every label of the session - the
        // measured, stable ~824 ms audio-late offset (A2), invisible to all
        // of Kodi's sync accounting because the books are internally
        // consistent.
        //
        // Check in every AU's real pts (FRAME mode has always done this -
        // the clear at the top of this block is STREAM-gated), paired with
        // the AU's own stream offset because this runs before the data
        // write below. Per-frame lookups then HIT inside ptsserv's
        // 2500-byte window and the labels carry content truth end to end;
        // the fabrication path becomes unreachable and a boundary seed
        // error cannot displace anything. Guarded per-AU so the EAGAIN
        // retry path cannot check the same AU in twice; failure is
        // deliberately non-fatal - a missed checkin just means that one
        // frame falls back to the old behaviour.
        check_in_pts(para, pkt);
        pkt->pts_checkedin = 1;
    }

    buf = pkt->data;
    size = pkt->data_size ;
    if (size == 0 && pkt->isvalid) {
        pkt->isvalid = 0;
        pkt->data_size = 0;
    }

    while (size > 0 && pkt->isvalid) {
        write_bytes = para->m_dll->codec_write(pkt->codec, buf, size);
        if (write_bytes < 0 || write_bytes > size) {
            CLog::Log(LOGDEBUG, "write codec data failed, write_bytes({:d}), errno({:d}), size({:d})", write_bytes, errno, size);
            if (-errno != AVERROR(EAGAIN)) {
                // Tell the caller how much of this access unit the codec
                // already swallowed. Advancing pkt->data here would be a dead
                // store: AddData rebuilds the packet from pData/iSize on the
                // resubmit and overwrites both fields. Only the caller can act
                // on a partial write, and it must, because re-sending the whole
                // unit splices the accepted bytes in twice - a 60 KB AU that
                // short-writes 40 KB comes back as 40 KB of duplicated slice
                // data ahead of the unit, which the parser sees as corruption
                // while the retry logs as a success.
                pkt->partial_write = len;
                CLog::Log(LOGDEBUG, "write codec data failed! ({:d} of {:d} bytes accepted first)",
                  len, len + size);
                return PLAYER_WR_FAILED;
            } else {
                // adjust for any data we already wrote into codec.
                // we sleep a bit then exit as we will get called again
                // with the same pkt because pkt->isvalid has not been cleared.
                pkt->data += len;
                pkt->data_size -= len;
                if (!para->nonblocking)
                  usleep(RW_WAIT_TIME);
                CLog::Log(LOGDEBUG, "Codec buffer full, try after {:d} ms, len({:d})",
                  RW_WAIT_TIME / 1000, len);
                return PLAYER_SUCCESS;
            }
        } else {
            dumpfile_write(para, buf, write_bytes);
            // keep track of what we write into codec from this pkt
            // in case we get hit with EAGAIN.
            len += write_bytes;
            if (len == pkt->data_size) {
                pkt->isvalid = 0;
                pkt->data_size = 0;
                break;
            } else if (len < pkt->data_size) {
                buf += write_bytes;
                size -= write_bytes;
            } else {
                // Unreachable: write_bytes > size is already caught above, so
                // len cannot exceed data_size here. Left as a failure return
                // rather than given the partial_write treatment - len > size
                // would make that count a lie, and there is nothing to
                // reconcile if the branch cannot be taken.
                return PLAYER_WR_FAILED;
            }
        }
    }

    return PLAYER_SUCCESS;
}

/*************************************************************************/
static int m4s2_dx50_mp4v_add_header(am_private_t *para, unsigned char *buf, int size,  am_packet_t *pkt)
{
  hdr_buf_t *hdr = &para->hdr_buf;

  if (size > hdr->size) {
      free(hdr->data), hdr->data = NULL;
      hdr->size = 0;

      hdr->data = (char*)malloc(size);
      if (!hdr->data) {
          CLog::Log(LOGDEBUG, "[m4s2_dx50_add_header] NOMEM!");
          return PLAYER_FAILED;
      }
  }

  hdr->size = size;
  memcpy(hdr->data, buf, size);
  return PLAYER_SUCCESS;
}

static int m4s2_dx50_mp4v_write_header(am_private_t *para, am_packet_t *pkt)
{
    CLog::Log(LOGDEBUG, "m4s2_dx50_mp4v_write_header");
    return m4s2_dx50_mp4v_add_header(para, para->extradata.GetData(), para->extradata.GetSize(), pkt);
}

static int mjpeg_data_prefeeding(am_packet_t *pkt)
{
    const unsigned char mjpeg_addon_data[] = {
        0xff, 0xd8, 0xff, 0xc4, 0x01, 0xa2, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02,
        0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x01, 0x00, 0x03, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x10,
        0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00,
        0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31,
        0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1,
        0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
        0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29,
        0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
        0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
        0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79,
        0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95,
        0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9,
        0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4,
        0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8,
        0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1,
        0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0x11, 0x00, 0x02, 0x01,
        0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77,
        0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51,
        0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1,
        0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24,
        0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a,
        0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
        0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66,
        0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82,
        0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96,
        0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa,
        0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
        0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9,
        0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4,
        0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa
    };

    if (pkt->hdr->data) {
        memcpy(pkt->hdr->data, &mjpeg_addon_data, sizeof(mjpeg_addon_data));
        pkt->hdr->size = sizeof(mjpeg_addon_data);
    } else {
        CLog::Log(LOGDEBUG, "[mjpeg_data_prefeeding]No enough memory!");
        return PLAYER_FAILED;
    }
    return PLAYER_SUCCESS;
}

static int mjpeg_write_header(am_private_t *para, am_packet_t *pkt)
{
    mjpeg_data_prefeeding(pkt);
    if (1) {
        pkt->codec = &para->vcodec;
    } else {
        CLog::Log(LOGDEBUG, "[mjpeg_write_header]invalid codec!");
        return PLAYER_EMPTY_P;
    }
    pkt->newflag = 1;
    write_av_packet(para, pkt);
    return PLAYER_SUCCESS;
}

static int divx3_data_prefeeding(am_packet_t *pkt, unsigned w, unsigned h)
{
    unsigned i = (w << 12) | (h & 0xfff);
    unsigned char divx311_add[10] = {
        0x00, 0x00, 0x00, 0x01,
        0x20, 0x00, 0x00, 0x00,
        0x00, 0x00
    };
    divx311_add[5] = (i >> 16) & 0xff;
    divx311_add[6] = (i >> 8) & 0xff;
    divx311_add[7] = i & 0xff;

    if (pkt->hdr->data) {
        memcpy(pkt->hdr->data, divx311_add, sizeof(divx311_add));
        pkt->hdr->size = sizeof(divx311_add);
    } else {
        CLog::Log(LOGDEBUG, "[divx3_data_prefeeding]No enough memory!");
        return PLAYER_FAILED;
    }
    return PLAYER_SUCCESS;
}

static int divx3_write_header(am_private_t *para, am_packet_t *pkt)
{
    CLog::Log(LOGDEBUG, "divx3_write_header");
    divx3_data_prefeeding(pkt, para->video_width, para->video_height);
    if (1) {
        pkt->codec = &para->vcodec;
    } else {
        CLog::Log(LOGDEBUG, "[divx3_write_header]invalid codec!");
        return PLAYER_EMPTY_P;
    }
    pkt->newflag = 1;
    write_av_packet(para, pkt);
    return PLAYER_SUCCESS;
}

static int h264_add_header(unsigned char *buf, int size, am_packet_t *pkt)
{
    if (size > HDR_BUF_SIZE)
    {
        free(pkt->hdr->data);
        pkt->hdr->data = (char *)malloc(size);
        if (!pkt->hdr->data)
            return PLAYER_NOMEM;
    }

    memcpy(pkt->hdr->data, buf, size);
    pkt->hdr->size = size;
    return PLAYER_SUCCESS;
}

static int h264_write_header(am_private_t *para, am_packet_t *pkt)
{
    // CLog::Log(LOGDEBUG, "h264_write_header");
    int ret = h264_add_header(para->extradata.GetData(), para->extradata.GetSize(), pkt);
    if (ret == PLAYER_SUCCESS) {
        //if (ctx->vcodec) {
        if (1) {
            pkt->codec = &para->vcodec;
        } else {
            //CLog::Log(LOGDEBUG, "[pre_header_feeding]invalid video codec!");
            return PLAYER_EMPTY_P;
        }

        pkt->newflag = 1;
        ret = write_av_packet(para, pkt);
    }
    return ret;
}

static int hevc_add_header(unsigned char *buf, int size,  am_packet_t *pkt)
{
    if (size > HDR_BUF_SIZE)
    {
        free(pkt->hdr->data);
        pkt->hdr->data = (char *)malloc(size);
        if (!pkt->hdr->data)
            return PLAYER_NOMEM;
    }

    memcpy(pkt->hdr->data, buf, size);
    pkt->hdr->size = size;
    return PLAYER_SUCCESS;
}

static int hevc_write_header(am_private_t *para, am_packet_t *pkt)
{
    int ret = -1;

    if (para->extradata) {
      ret = hevc_add_header(para->extradata.GetData(), para->extradata.GetSize(), pkt);
    } else {
      if (pkt->hdr) {
          if (pkt->hdr->data) {
              free(pkt->hdr->data);
              pkt->hdr->data = NULL;
          }
          free(pkt->hdr);
          pkt->hdr = NULL;
      }
    }

    if (ret == PLAYER_SUCCESS) {
      pkt->codec = &para->vcodec;
      pkt->newflag = 1;
      ret = write_av_packet(para, pkt);
    }

    return ret;
}

int vvc_add_frame_dec_info(am_private_t *para)
{
  size_t size = para->extradata.GetSize();
  size_t data_pos = 0;

  if (size)
  {
    uint8_t *header_data = para->extradata.GetData();

    if (header_data[0] == 0xff && (header_data[1] & 0xf0) == 0x0)
    {
      uint16_t unit_size;
      uint8_t array_nb, num_sublayers, num_bytes_constraint_info, ptl_sublayer_level_present_flags;
      static const uint8_t nalu_header[4] = {0, 0, 0, 1};
      // skip several fields of VVCDecoderConfigurationRecord
      // extradata point to 00 after FF, 8b
      header_data++;
      // ols_idx, num_sublayers , constant_frame_rate, chroma_format_idc, 16b
      num_sublayers = ((header_data[0] << 8 | header_data[1]) >> 4) & 0x7;
      header_data += 2;
      // bit_depth_minus8, 8b
      header_data++;
      // num_bytes_constraint_info, 8b
      num_bytes_constraint_info = header_data[0] & 0x3f;
      header_data++;
      // general_profile_idc, general_tier_flag, 8b
      // general_level_idc, 8b
      header_data += 2;
      // constraint_info, 8b * num_bytes_constraint_info
      header_data += num_bytes_constraint_info;
      // ptl_sublayer_level_present_flag, 8b
      ptl_sublayer_level_present_flags = *header_data++ & 0x3f;
      for (int i = num_sublayers - 2; i >= 0; i--)
          if ((ptl_sublayer_level_present_flags >> 1) & 0x1)
              header_data++;
      // ptl_num_sub_profiles, 8b
      // max_picture_width, 16b
      // max_picture_height, 16b
      // avg_frame_rate, 16b
      header_data += 7;
      // num_of_arrays, 8b
      array_nb = *header_data++;

      while (array_nb--)
      {
        header_data++; // array_completeness
        header_data += 2; // nal header 0x00 0x01
        unit_size = header_data[0] << 8 | header_data[1];
        header_data += 2; // nal unit size
        char *grown = (char *)realloc(para->hdr_buf.data, data_pos + unit_size + 4);
        if (!grown)
        {
          CLog::Log(LOGDEBUG, "[vvc_add_frame_dec_info] NOMEM!");
          free(para->hdr_buf.data);
          para->hdr_buf.data = NULL;
          para->hdr_buf.size = 0;
          return PLAYER_NOMEM;
        }
        para->hdr_buf.data = grown;
        memcpy(para->hdr_buf.data + data_pos, nalu_header, 4);
        memcpy(para->hdr_buf.data + data_pos + 4, header_data, unit_size);
        header_data += unit_size;
        data_pos += unit_size + 4;
      }
    }
    else if (header_data[0] == 0x0 && header_data[1] == 0x0 && header_data[2] == 0x1)
    {
      para->hdr_buf.data = (char *)malloc(size);
      if (!para->hdr_buf.data)
      {
        CLog::Log(LOGDEBUG, "[vvc_add_frame_dec_info] NOMEM!");
        para->hdr_buf.size = 0;
        return PLAYER_NOMEM;
      }
      memcpy(para->hdr_buf.data, header_data, size);
      data_pos = size;
    }

    para->hdr_buf.size = data_pos;
  }

  return PLAYER_SUCCESS;
}

int mpeg12_add_frame_dec_info(am_private_t *para)
{
  am_packet_t *pkt = &para->am_pkt;
  int ret;

  pkt->avpkt.data = pkt->data;
  pkt->avpkt.size = pkt->data_size;

  av_buffer_unref(&pkt->avpkt.buf);
  ret = av_grow_packet(&(pkt->avpkt), 4);
  if (ret < 0)
  {
    CLog::Log(LOGDEBUG, "ERROR!!! grow_packet for apk failed.!!!");
    return ret;
  }

  pkt->data = pkt->avpkt.data;
  pkt->data_size = pkt->avpkt.size;

  uint8_t *fdata = pkt->data + pkt->data_size - 4;
  fdata[0] = 0x00;
  fdata[1] = 0x00;
  fdata[2] = 0x01;
  fdata[3] = 0x00;

  return PLAYER_SUCCESS;
}

char obu_type_name[16][32] = {
  "UNKNOWN",
  "OBU_SEQUENCE_HEADER",
  "OBU_TEMPORAL_DELIMITER",
  "OBU_FRAME_HEADER",
  "OBU_TILE_GROUP",
  "OBU_METADATA",
  "OBU_FRAME",
  "OBU_REDUNDANT_FRAME_HEADER",
  "OBU_TILE_LIST",
  "UNKNOWN",
  "UNKNOWN",
  "UNKNOWN",
  "UNKNOWN",
  "UNKNOWN",
  "UNKNOWN",
  "OBU_PADDING"
};

char meta_type_name[6][32] = {
  "OBU_METADATA_TYPE_RESERVED_0",
  "OBU_METADATA_TYPE_HDR_CLL",
  "OBU_METADATA_TYPE_HDR_MDCV",
  "OBU_METADATA_TYPE_SCALABILITY",
  "OBU_METADATA_TYPE_ITUT_T35",
  "OBU_METADATA_TYPE_TIMECODE"
};

typedef struct DataBuffer {
    const uint8_t *data;
    size_t size;
} DataBuffer;

int av1_parser_frame(
    int is_annexb,
    uint8_t *data,
    const uint8_t *data_end,
    uint8_t *dst_data,
    uint32_t *frame_len,
    uint8_t *meta_buf,
    uint32_t *meta_len) {
    int frame_decoding_finished = 0;
    uint32_t obu_size = 0;
    ObuHeader obu_header;
    memset(&obu_header, 0, sizeof(obu_header));
    int seen_frame_header = 0;
    uint8_t header[20] = {
        0x00, 0x00, 0x01, 0x54,
        0xFF, 0xFF, 0xFE, 0xAB,
        0x00, 0x00, 0x00, 0x01,
        0x41, 0x4D, 0x4C, 0x56,
        0xD0, 0x82, 0x80, 0x00
    };
    uint8_t *p = NULL;
    uint32_t rpu_size = 0;

    // decode frame as a series of OBUs
    while (!frame_decoding_finished) {
        //      struct read_bit_buffer rb;
        size_t payload_size = 0;
        size_t header_size = 0;
        size_t bytes_read = 0;
        size_t bytes_written = 0;
        const size_t bytes_available = data_end - data;
        unsigned int i;
        OBU_METADATA_TYPE meta_type;
        uint64_t type;

        if (bytes_available == 0 && !seen_frame_header) {
            break;
        }

        int status =
            aom_read_obu_header_and_size(data, bytes_available, is_annexb,
                &obu_header, &payload_size, &bytes_read);

        if (status != 0) {
            return -1;
        }

        // Note: aom_read_obu_header_and_size() takes care of checking that this
        // doesn't cause 'data' to advance past 'data_end'.

        if ((size_t)(data_end - data - bytes_read) < payload_size) {
            return -1;
        }

        CLog::Log(LOGDEBUG, "\tobu {} len {:d}+{:d}", obu_type_name[obu_header.type], bytes_read, payload_size);

        obu_size = bytes_read + payload_size + 4;

        if (!is_annexb) {
            obu_size = bytes_read + payload_size + 4;
            header_size = 20;
            aom_uleb_encode_fixed_size(obu_size, 4, 4, header + 16, &bytes_written);
        }
        else {
            obu_size = bytes_read + payload_size;
            header_size = 16;
        }
        header[0] = ((obu_size + 4) >> 24) & 0xff;
        header[1] = ((obu_size + 4) >> 16) & 0xff;
        header[2] = ((obu_size + 4) >> 8) & 0xff;
        header[3] = ((obu_size + 4) >> 0) & 0xff;
        header[4] = header[0] ^ 0xff;
        header[5] = header[1] ^ 0xff;
        header[6] = header[2] ^ 0xff;
        header[7] = header[3] ^ 0xff;
        memcpy(dst_data, header, header_size);
        dst_data += header_size;
        memcpy(dst_data, data, bytes_read + payload_size);
        dst_data += bytes_read + payload_size;

        data += bytes_read;
        *frame_len += 20 + bytes_read + payload_size;

        switch (obu_header.type) {
        case OBU_TEMPORAL_DELIMITER:
            seen_frame_header = 0;
            break;
        case OBU_SEQUENCE_HEADER:
            // The sequence header should not change in the middle of a frame.
            if (seen_frame_header) {
                return -1;
            }
            break;
        case OBU_FRAME_HEADER:
            if (data_end == data + payload_size) {
                frame_decoding_finished = 1;
            }
            else {
                seen_frame_header = 1;
            }
            break;
        case OBU_REDUNDANT_FRAME_HEADER:
        case OBU_FRAME:
            if (obu_header.type == OBU_REDUNDANT_FRAME_HEADER) {
                if (!seen_frame_header) {
                    return -1;
                }
            }
            else {
                // OBU_FRAME_HEADER or OBU_FRAME.
                if (seen_frame_header) {
                    return -1;
                }
            }
            if (obu_header.type == OBU_FRAME) {
                if (data_end == data + payload_size) {
                    frame_decoding_finished = 1;
                    seen_frame_header = 0;
                }
            }
            break;

        case OBU_TILE_GROUP:
            if (!seen_frame_header) {
                return -1;
            }
            if (data + payload_size == data_end)
                frame_decoding_finished = 1;
            if (frame_decoding_finished)
                seen_frame_header = 0;
            break;
        case OBU_METADATA:
            aom_uleb_decode(data, 8, &type, &bytes_read);
            if (type < 6)
                meta_type = static_cast<OBU_METADATA_TYPE>(type);
            else
                meta_type = OBU_METADATA_TYPE_AOM_RESERVED_0;
            p = data + bytes_read;
            CLog::Log(LOGDEBUG, "\tmeta type {} {:d}+{:d}",
                      type < 6 ? meta_type_name[type] : "RESERVED", bytes_read,
                      payload_size - bytes_read);

            if (meta_type == OBU_METADATA_TYPE_ITUT_T35 && meta_buf != NULL) {
                if ((p[0] == 0xb5) /* country code */
                    && ((p[1] == 0x00) && (p[2] == 0x3b)) /* terminal_provider_code */
                    && ((p[3] == 0x00) && (p[4] == 0x00) && (p[5] == 0x08) && (p[6] == 0x00))) { /* terminal_provider_oriented_code */
                    CLog::Log(LOGDEBUG, "\t\tdolbyvison rpu");
                    meta_buf[0] = meta_buf[1] = meta_buf[2] = 0;
                    meta_buf[3] = 0x01;    meta_buf[4] = 0x19;

                    if (p[11] & 0x10) {
                        rpu_size = 0x100;
                        rpu_size |= (p[11] & 0x0f) << 4;
                        rpu_size |= (p[12] >> 4) & 0x0f;
                        if (p[12] & 0x08) {
                            CLog::Log(LOGDEBUG, "\tmeta rpu in obu exceed 512 bytes");
                            break;
                        }
                        for (i = 0; i < rpu_size; i++) {
                            meta_buf[5 + i] = (p[12 + i] & 0x07) << 5;
                            meta_buf[5 + i] |= (p[13 + i] >> 3) & 0x1f;
                        }
                        rpu_size += 5;
                    }
                    else {
                        rpu_size = (p[10] & 0x1f) << 3;
                        rpu_size |= (p[11] >> 5) & 0x07;
                        for (i = 0; i < rpu_size; i++) {
                            meta_buf[5 + i] = (p[11 + i] & 0x0f) << 4;
                            meta_buf[5 + i] |= (p[12 + i] >> 4) & 0x0f;
                        }
                        rpu_size += 5;
                    }
                    *meta_len = rpu_size;
                }
            }
            else if (meta_type == OBU_METADATA_TYPE_HDR_CLL) {
                CLog::Log(LOGDEBUG, "\t\thdr10 cll:");
                CLog::Log(LOGDEBUG, "\t\tmax_cll = {:x}", (p[0] << 8) | p[1]);
                CLog::Log(LOGDEBUG, "\t\tmax_fall = {:x}", (p[2] << 8) | p[3]);
            }
            else if (meta_type == OBU_METADATA_TYPE_HDR_MDCV) {
                CLog::Log(LOGDEBUG, "\t\thdr10 primaries[r,g,b] =");
                for (i = 0; i < 3; i++) {
                    CLog::Log(LOGDEBUG, "\t\t {:x}, {:x}",
                        (p[i * 4] << 8) | p[i * 4 + 1],
                        (p[i * 4 + 2] << 8) | p[i * 4 + 3]);
                }
                CLog::Log(LOGDEBUG, "\t\twhite point = {:x}, {:x}", (p[12] << 8) | p[13], (p[14] << 8) | p[15]);
                CLog::Log(LOGDEBUG, "\t\tmaxl = {:x}", (p[16] << 24) | (p[17] << 16) | (p[18] << 8) | p[19]);
                CLog::Log(LOGDEBUG, "\t\tminl = {:x}", (p[20] << 24) | (p[21] << 16) | (p[22] << 8) | p[23]);
            }
                break;
        case OBU_TILE_LIST:
            break;
        case OBU_PADDING:
            break;
        default:
            // Skip unrecognized OBUs
            break;
        }

        data += payload_size;
    }

    return 0;
}

int av1_add_frame_dec_info(am_private_t *para)
{
  int ret;
  am_packet_t *pkt = &para->am_pkt;

  unsigned int dst_frame_size = 0;
  uint8_t *dst_data = (uint8_t *)calloc(1, pkt->data_size + 4096);
  av1_parser_frame(0, pkt->data, pkt->data + pkt->data_size, dst_data, &dst_frame_size, NULL, NULL);

  if (dst_frame_size - pkt->data_size > 0)
  {
    pkt->avpkt.data = pkt->data;
    pkt->avpkt.size = pkt->data_size;

    av_buffer_unref(&pkt->avpkt.buf);
    ret = av_grow_packet(&(pkt->avpkt), dst_frame_size - pkt->data_size);
    if (ret < 0)
    {
      CLog::Log(LOGDEBUG, "ERROR!!! grow_packet for apk failed.!!!");
      return ret;
    }

    pkt->data = pkt->avpkt.data;
    pkt->data_size = dst_frame_size;
    memcpy(pkt->data, dst_data, dst_frame_size);
  }
  free(dst_data);

  return PLAYER_SUCCESS;
}

int vp9_update_frame_header(am_packet_t *pkt)
{
  int dsize = pkt->data_size;
  unsigned char *buf = pkt->data;
  unsigned char marker;
  int frame_number;
  int cur_frame, cur_mag, mag, index_sz, offset[9], size[8], tframesize[9];
  int mag_ptr;
  int ret;
  unsigned char *old_header = NULL;
  int total_datasize = 0;

  pkt->avpkt.data = pkt->data;
  pkt->avpkt.size = pkt->data_size;

  if (buf == NULL || dsize <= 0)
    return PLAYER_SUCCESS; /*something error. skip add header*/

  marker = buf[dsize - 1];

  if ((marker & 0xe0) == 0xc0)
  {
    frame_number = (marker & 0x7) + 1;
    mag = ((marker >> 3) & 0x3) + 1;
    index_sz = 2 + mag * frame_number;
    CLog::Log(LOGDEBUG, " frame_number : {:d}, mag : {:d}; index_sz : {:d}", frame_number, mag, index_sz);
    offset[0] = 0;
    mag_ptr = dsize - mag * frame_number - 2;
    if (mag_ptr < 0)
      return PLAYER_SUCCESS; /*superframe index doesn't fit in packet, skip add header*/
    if (buf[mag_ptr] != marker)
    {
      CLog::Log(LOGDEBUG, " Wrong marker2 : 0x{:X} --> 0x{:X}", marker, buf[mag_ptr]);
      return PLAYER_SUCCESS;
    }

    mag_ptr++;

    for (cur_frame = 0; cur_frame < frame_number; cur_frame++)
    {
      size[cur_frame] = 0; // or size[0] = bytes_in_buffer - 1; both OK

      for (cur_mag = 0; cur_mag < mag; cur_mag++)
      {
        size[cur_frame] = size[cur_frame]|(buf[mag_ptr] << (cur_mag*8));
        mag_ptr++;
      }

      offset[cur_frame+1] = offset[cur_frame] + size[cur_frame];

      if (cur_frame == 0)
        tframesize[cur_frame] = size[cur_frame];
      else
        tframesize[cur_frame] = tframesize[cur_frame - 1] + size[cur_frame];

      total_datasize += size[cur_frame];
    }
  }
  else
  {
    frame_number = 1;
    offset[0] = 0;
    size[0] = dsize; // or size[0] = bytes_in_buffer - 1; both OK
    total_datasize += dsize;
    tframesize[0] = dsize;
  }

  if (total_datasize > dsize)
  {
    CLog::Log(LOGDEBUG, "DATA overflow : 0x{:X} --> 0x{:X}", total_datasize, dsize);
    return PLAYER_SUCCESS;
  }

  if (frame_number >= 1)
  {
    /*
    if only one frame ,can used headers.
    */
    int need_more = total_datasize + frame_number * 16 - dsize;

    av_buffer_unref(&pkt->avpkt.buf);
    ret = av_grow_packet(&(pkt->avpkt), need_more);
    if (ret < 0)
    {
      CLog::Log(LOGDEBUG, "ERROR!!! grow_packet for apk failed.!!!");
      return ret;
    }

    pkt->data = pkt->avpkt.data;
    pkt->data_size = pkt->avpkt.size;
  }

  for (cur_frame = frame_number - 1; cur_frame >= 0; cur_frame--)
  {
    AVPacket *avpkt = &(pkt->avpkt);
    int framesize = size[cur_frame];
    int oldframeoff = tframesize[cur_frame] - framesize;
    int outheaderoff = oldframeoff + cur_frame * 16;
    uint8_t *fdata = avpkt->data + outheaderoff;
    uint8_t *old_framedata = avpkt->data + oldframeoff;
    memmove(fdata + 16, old_framedata, framesize);
    framesize += 4;/*add 4. for shift.....*/

    /*add amlogic frame headers.*/
    fdata[0] = (framesize >> 24) & 0xff;
    fdata[1] = (framesize >> 16) & 0xff;
    fdata[2] = (framesize >> 8) & 0xff;
    fdata[3] = (framesize >> 0) & 0xff;
    fdata[4] = ((framesize >> 24) & 0xff) ^0xff;
    fdata[5] = ((framesize >> 16) & 0xff) ^0xff;
    fdata[6] = ((framesize >> 8) & 0xff) ^0xff;
    fdata[7] = ((framesize >> 0) & 0xff) ^0xff;
    fdata[8] = 0;
    fdata[9] = 0;
    fdata[10] = 0;
    fdata[11] = 1;
    fdata[12] = 'A';
    fdata[13] = 'M';
    fdata[14] = 'L';
    fdata[15] = 'V';
    framesize -= 4;/*del 4 to real framesize for check.....*/

    if (!old_header)
    {
      // nothing
    }
    else if (old_header > fdata + 16 + framesize)
    {
      CLog::Log(LOGDEBUG, "data has gaps,set to 0");
      memset(fdata + 16 + framesize, 0, (old_header - fdata + 16 + framesize));
    }
    else if (old_header < fdata + 16 + framesize)
      CLog::Log(LOGDEBUG, "ERROR!!! data over writed!!!! over write {:d}", fdata + 16 + framesize - old_header);

    old_header = fdata;
  }

  return PLAYER_SUCCESS;
}

static int wmv3_write_header(am_private_t *para, am_packet_t *pkt)
{
    CLog::Log(LOGDEBUG, "wmv3_write_header");
    unsigned i, check_sum = 0;
    size_t wmv3_extra = para->extradata.GetSize();
    if (wmv3_extra > HDR_BUF_SIZE - 26)
        wmv3_extra = HDR_BUF_SIZE - 26;
    unsigned data_len = wmv3_extra + 4;

    pkt->hdr->data[0] = 0;
    pkt->hdr->data[1] = 0;
    pkt->hdr->data[2] = 1;
    pkt->hdr->data[3] = 0x10;

    pkt->hdr->data[4] = 0;
    pkt->hdr->data[5] = (data_len >> 16) & 0xff;
    pkt->hdr->data[6] = 0x88;
    pkt->hdr->data[7] = (data_len >> 8) & 0xff;
    pkt->hdr->data[8] = data_len & 0xff;
    pkt->hdr->data[9] = 0x88;

    pkt->hdr->data[10] = 0xff;
    pkt->hdr->data[11] = 0xff;
    pkt->hdr->data[12] = 0x88;
    pkt->hdr->data[13] = 0xff;
    pkt->hdr->data[14] = 0xff;
    pkt->hdr->data[15] = 0x88;

    for (i = 4 ; i < 16 ; i++) {
        check_sum += pkt->hdr->data[i];
    }

    pkt->hdr->data[16] = (check_sum >> 8) & 0xff;
    pkt->hdr->data[17] =  check_sum & 0xff;
    pkt->hdr->data[18] = 0x88;
    pkt->hdr->data[19] = (check_sum >> 8) & 0xff;
    pkt->hdr->data[20] =  check_sum & 0xff;
    pkt->hdr->data[21] = 0x88;

    pkt->hdr->data[22] = (para->video_width >> 8) & 0xff;
    pkt->hdr->data[23] =  para->video_width & 0xff;
    pkt->hdr->data[24] = (para->video_height >> 8) & 0xff;
    pkt->hdr->data[25] =  para->video_height & 0xff;

    memcpy(pkt->hdr->data + 26, para->extradata.GetData(), wmv3_extra);
    pkt->hdr->size = wmv3_extra + 26;
    if (1) {
        pkt->codec = &para->vcodec;
    } else {
        CLog::Log(LOGDEBUG, "[wmv3_write_header]invalid codec!");
        return PLAYER_EMPTY_P;
    }
    pkt->newflag = 1;
    return write_av_packet(para, pkt);
}

static int wvc1_write_header(am_private_t *para, am_packet_t *pkt)
{
    CLog::Log(LOGDEBUG, "wvc1_write_header");
    size_t wvc1_extra = para->extradata.GetSize();
    if (wvc1_extra < 1) {
        CLog::Log(LOGDEBUG, "[wvc1_write_header] empty extradata!");
        // Left describing nothing rather than whatever malloc returned: the header
        // is only freed on the success path, so an error return leaves it live and
        // write_header decides on this field.
        pkt->hdr->size = 0;
        return PLAYER_EMPTY_P;
    }
    wvc1_extra -= 1;
    if (wvc1_extra > HDR_BUF_SIZE)
        wvc1_extra = HDR_BUF_SIZE;
    memcpy(pkt->hdr->data, para->extradata.GetData() + 1, wvc1_extra);
    pkt->hdr->size = wvc1_extra;
    if (1) {
        pkt->codec = &para->vcodec;
    } else {
        CLog::Log(LOGDEBUG, "[wvc1_write_header]invalid codec!");
        return PLAYER_EMPTY_P;
    }
    pkt->newflag = 1;
    return write_av_packet(para, pkt);
}

static int mpeg_add_header(am_private_t *para, am_packet_t *pkt)
{
    CLog::Log(LOGDEBUG, "mpeg_add_header");
#define STUFF_BYTES_LENGTH     (256)
    int size;
    unsigned char packet_wrapper[] = {
        0x00, 0x00, 0x01, 0xe0,
        0x00, 0x00,                                /* pes packet length */
        0x81, 0xc0, 0x0d,
        0x20, 0x00, 0x00, 0x00, 0x00, /* PTS */
        0x1f, 0xff, 0xff, 0xff, 0xff, /* DTS */
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff
    };

    size = para->extradata.GetSize() + sizeof(packet_wrapper);
    packet_wrapper[4] = size >> 8 ;
    packet_wrapper[5] = size & 0xff ;
    memcpy(pkt->hdr->data, packet_wrapper, sizeof(packet_wrapper));
    size = sizeof(packet_wrapper);
    //CLog::Log(LOGDEBUG, "[mpeg_add_header:{:d}]wrapper size={:d}",__LINE__,size);
    memcpy(pkt->hdr->data + size, para->extradata.GetData(), para->extradata.GetSize());
    size += para->extradata.GetSize();
    //CLog::Log(LOGDEBUG, "[mpeg_add_header:{:d}]wrapper+seq size={:d}",__LINE__,size);
    memset(pkt->hdr->data + size, 0xff, STUFF_BYTES_LENGTH);
    size += STUFF_BYTES_LENGTH;
    pkt->hdr->size = size;
    //CLog::Log(LOGDEBUG, "[mpeg_add_header:{:d}]hdr_size={:d}",__LINE__,size);
    if (1) {
        pkt->codec = &para->vcodec;
    } else {
        CLog::Log(LOGDEBUG, "[mpeg_add_header]invalid codec!");
        return PLAYER_EMPTY_P;
    }

    pkt->newflag = 1;
    return write_av_packet(para, pkt);
}

int pre_header_feeding(am_private_t *para, am_packet_t *pkt)
{
    int ret;
    if (para->stream_type == AM_STREAM_ES) {
        if (pkt->hdr == NULL) {
            pkt->hdr = (hdr_buf_t*)malloc(sizeof(hdr_buf_t));
            if (!pkt->hdr) {
                return PLAYER_NOMEM;
            }
            pkt->hdr->data = (char *)malloc(HDR_BUF_SIZE);
            if (!pkt->hdr->data) {
                //CLog::Log(LOGDEBUG, "[pre_header_feeding] NOMEM!");
                free(pkt->hdr);
                pkt->hdr = NULL;
                return PLAYER_NOMEM;
            }
        }

        if (para->video_format == VFORMAT_H264 ||
            para->video_format == VFORMAT_H264_4K2K ||
            para->video_format == VFORMAT_H264MVC) {
            ret = h264_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if ((VFORMAT_MPEG4 == para->video_format) && (VIDEO_DEC_FORMAT_MPEG4_3 == para->video_codec_type)) {
            ret = divx3_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if ((CODEC_TAG_M4S2 == para->video_codec_tag)
                || (CODEC_TAG_DX50 == para->video_codec_tag)
                || (CODEC_TAG_mp4v == para->video_codec_tag)) {
            ret = m4s2_dx50_mp4v_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        /*
        } else if ((AVI_FILE == para->file_type)
                && (VIDEO_DEC_FORMAT_MPEG4_3 != para->vstream_info.video_codec_type)
                && (VFORMAT_H264 != para->vstream_info.video_format)
                && (VFORMAT_VC1 != para->vstream_info.video_format)) {
            ret = avi_write_header(para);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        */
        } else if (CODEC_TAG_WMV3 == para->video_codec_tag) {
            CLog::Log(LOGDEBUG, "CODEC_TAG_WMV3 == para->video_codec_tag");
            ret = wmv3_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if ((CODEC_TAG_WVC1 == para->video_codec_tag)
                || (CODEC_TAG_VC_1 == para->video_codec_tag)
                || (CODEC_TAG_WMVA == para->video_codec_tag)) {
            if (para->extradata.GetSize() > 4 && !para->extradata.GetData()[0] && !para->extradata.GetData()[1] &&
                para->extradata.GetData()[2] == 0x01 && para->extradata.GetData()[3] == 0x0f && ((para->extradata.GetData()[4] & 0x03) == 0x03))
            {
                CLog::Log(LOGDEBUG, "CODEC_TAG_WVC1 == para->video_codec_tag, using wmv3_write_header");
                ret = wmv3_write_header(para, pkt);
            }
            else
            {
                CLog::Log(LOGDEBUG, "CODEC_TAG_WVC1 == para->video_codec_tag");
                ret = wvc1_write_header(para, pkt);
            }
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        /*
        } else if ((MKV_FILE == para->file_type) &&
                  ((VFORMAT_MPEG4 == para->vstream_info.video_format)
                || (VFORMAT_MPEG12 == para->vstream_info.video_format))) {
            ret = mkv_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        */
        } else if (VFORMAT_MJPEG == para->video_format) {
            ret = mjpeg_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if (VFORMAT_HEVC == para->video_format) {
            ret = hevc_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if (VFORMAT_H266 == para->video_format) {
            ret = vvc_add_frame_dec_info(para);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        }

        if (pkt->hdr) {
            if (pkt->hdr->data) {
                free(pkt->hdr->data);
                pkt->hdr->data = NULL;
            }
            free(pkt->hdr);
            pkt->hdr = NULL;
        }
    }
    else if (para->stream_type == AM_STREAM_PS) {
        if (pkt->hdr == NULL) {
            pkt->hdr = (hdr_buf_t*)malloc(sizeof(hdr_buf_t));
            if (!pkt->hdr) {
                CLog::Log(LOGDEBUG, "[pre_header_feeding] NOMEM!");
                return PLAYER_NOMEM;
            }
            pkt->hdr->data = (char*)malloc(HDR_BUF_SIZE);
            if (!pkt->hdr->data) {
                CLog::Log(LOGDEBUG, "[pre_header_feeding] NOMEM!");
                free(pkt->hdr);
                pkt->hdr = NULL;
                return PLAYER_NOMEM;
            }
        }
        if (( AV_CODEC_ID_MPEG1VIDEO == para->video_codec_id)
          || (AV_CODEC_ID_MPEG2VIDEO == para->video_codec_id)) {
            ret = mpeg_add_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        }
        if (pkt->hdr) {
            if (pkt->hdr->data) {
                free(pkt->hdr->data);
                pkt->hdr->data = NULL;
            }
            free(pkt->hdr);
            pkt->hdr = NULL;
        }
    }
    return PLAYER_SUCCESS;
}

int divx3_prefix(am_packet_t *pkt)
{
#define DIVX311_CHUNK_HEAD_SIZE 13
    const unsigned char divx311_chunk_prefix[DIVX311_CHUNK_HEAD_SIZE] = {
        0x00, 0x00, 0x00, 0x01, 0xb6, 'D', 'I', 'V', 'X', '3', '.', '1', '1'
    };
    if ((pkt->hdr != NULL) && (pkt->hdr->data != NULL)) {
        free(pkt->hdr->data);
        pkt->hdr->data = NULL;
    }

    if (pkt->hdr == NULL) {
        pkt->hdr = (hdr_buf_t*)malloc(sizeof(hdr_buf_t));
        if (!pkt->hdr) {
            CLog::Log(LOGDEBUG, "[divx3_prefix] NOMEM!");
            return PLAYER_FAILED;
        }

        pkt->hdr->data = NULL;
        pkt->hdr->size = 0;
    }

    pkt->hdr->data = (char*)malloc(DIVX311_CHUNK_HEAD_SIZE + 4);
    if (pkt->hdr->data == NULL) {
        CLog::Log(LOGDEBUG, "[divx3_prefix] NOMEM!");
        return PLAYER_FAILED;
    }

    memcpy(pkt->hdr->data, divx311_chunk_prefix, DIVX311_CHUNK_HEAD_SIZE);

    pkt->hdr->data[DIVX311_CHUNK_HEAD_SIZE + 0] = (pkt->data_size >> 24) & 0xff;
    pkt->hdr->data[DIVX311_CHUNK_HEAD_SIZE + 1] = (pkt->data_size >> 16) & 0xff;
    pkt->hdr->data[DIVX311_CHUNK_HEAD_SIZE + 2] = (pkt->data_size >>  8) & 0xff;
    pkt->hdr->data[DIVX311_CHUNK_HEAD_SIZE + 3] = pkt->data_size & 0xff;

    pkt->hdr->size = DIVX311_CHUNK_HEAD_SIZE + 4;
    pkt->newflag = 1;

    return PLAYER_SUCCESS;
}

int set_header_info(am_private_t *para)
{
  am_packet_t *pkt = &para->am_pkt;

  //if (pkt->newflag)
  {
    //if (pkt->hdr)
    //  pkt->hdr->size = 0;

    if (para->video_format == VFORMAT_MPEG4)
    {
      if (para->video_codec_type == VIDEO_DEC_FORMAT_MPEG4_3)
      {
        return divx3_prefix(pkt);
      }
      else if (para->video_codec_type == VIDEO_DEC_FORMAT_H263)
      {
        return PLAYER_UNSUPPORT;
      }
    } else if (para->video_format == VFORMAT_VC1) {
        if (para->video_codec_type == VIDEO_DEC_FORMAT_WMV3) {
            unsigned i, check_sum = 0, data_len = 0;

            if ((pkt->hdr != NULL) && (pkt->hdr->data != NULL)) {
                free(pkt->hdr->data);
                pkt->hdr->data = NULL;
            }

            if (pkt->hdr == NULL) {
                pkt->hdr = (hdr_buf_t*)malloc(sizeof(hdr_buf_t));
                if (!pkt->hdr) {
                    return PLAYER_FAILED;
                }

                pkt->hdr->data = NULL;
                pkt->hdr->size = 0;
            }

            if (pkt->avpkt.flags) {
                pkt->hdr->data = (char*)malloc(para->extradata.GetSize() + 26 + 22);
                if (pkt->hdr->data == NULL) {
                    return PLAYER_FAILED;
                }

                pkt->hdr->data[0] = 0;
                pkt->hdr->data[1] = 0;
                pkt->hdr->data[2] = 1;
                pkt->hdr->data[3] = 0x10;

                data_len = para->extradata.GetSize() + 4;
                pkt->hdr->data[4] = 0;
                pkt->hdr->data[5] = (data_len >> 16) & 0xff;
                pkt->hdr->data[6] = 0x88;
                pkt->hdr->data[7] = (data_len >> 8) & 0xff;
                pkt->hdr->data[8] =  data_len & 0xff;
                pkt->hdr->data[9] = 0x88;

                pkt->hdr->data[10] = 0xff;
                pkt->hdr->data[11] = 0xff;
                pkt->hdr->data[12] = 0x88;
                pkt->hdr->data[13] = 0xff;
                pkt->hdr->data[14] = 0xff;
                pkt->hdr->data[15] = 0x88;

                for (i = 4 ; i < 16 ; i++) {
                    check_sum += pkt->hdr->data[i];
                }

                pkt->hdr->data[16] = (check_sum >> 8) & 0xff;
                pkt->hdr->data[17] =  check_sum & 0xff;
                pkt->hdr->data[18] = 0x88;
                pkt->hdr->data[19] = (check_sum >> 8) & 0xff;
                pkt->hdr->data[20] =  check_sum & 0xff;
                pkt->hdr->data[21] = 0x88;

                pkt->hdr->data[22] = (para->video_width  >> 8) & 0xff;
                pkt->hdr->data[23] =  para->video_width  & 0xff;
                pkt->hdr->data[24] = (para->video_height >> 8) & 0xff;
                pkt->hdr->data[25] =  para->video_height & 0xff;

                memcpy(pkt->hdr->data + 26, para->extradata.GetData(), para->extradata.GetSize());

                check_sum = 0;
                data_len = para->extradata.GetSize() + 26;
            } else {
                pkt->hdr->data = (char*)malloc(22);
                if (pkt->hdr->data == NULL) {
                    return PLAYER_FAILED;
                }
            }

            pkt->hdr->data[data_len + 0]  = 0;
            pkt->hdr->data[data_len + 1]  = 0;
            pkt->hdr->data[data_len + 2]  = 1;
            pkt->hdr->data[data_len + 3]  = 0xd;

            pkt->hdr->data[data_len + 4]  = 0;
            pkt->hdr->data[data_len + 5]  = (pkt->data_size >> 16) & 0xff;
            pkt->hdr->data[data_len + 6]  = 0x88;
            pkt->hdr->data[data_len + 7]  = (pkt->data_size >> 8) & 0xff;
            pkt->hdr->data[data_len + 8]  =  pkt->data_size & 0xff;
            pkt->hdr->data[data_len + 9]  = 0x88;

            pkt->hdr->data[data_len + 10] = 0xff;
            pkt->hdr->data[data_len + 11] = 0xff;
            pkt->hdr->data[data_len + 12] = 0x88;
            pkt->hdr->data[data_len + 13] = 0xff;
            pkt->hdr->data[data_len + 14] = 0xff;
            pkt->hdr->data[data_len + 15] = 0x88;

            for (i = data_len + 4 ; i < data_len + 16 ; i++) {
                check_sum += pkt->hdr->data[i];
            }

            pkt->hdr->data[data_len + 16] = (check_sum >> 8) & 0xff;
            pkt->hdr->data[data_len + 17] =  check_sum & 0xff;
            pkt->hdr->data[data_len + 18] = 0x88;
            pkt->hdr->data[data_len + 19] = (check_sum >> 8) & 0xff;
            pkt->hdr->data[data_len + 20] =  check_sum & 0xff;
            pkt->hdr->data[data_len + 21] = 0x88;

            pkt->hdr->size = data_len + 22;
            pkt->newflag = 1;
        } else if (para->video_codec_type == VIDEO_DEC_FORMAT_WVC1) {
            if ((pkt->hdr != NULL) && (pkt->hdr->data != NULL)) {
                free(pkt->hdr->data);
                pkt->hdr->data = NULL;
            }

            if (pkt->hdr == NULL) {
                pkt->hdr = (hdr_buf_t*)malloc(sizeof(hdr_buf_t));
                if (!pkt->hdr) {
                    CLog::Log(LOGDEBUG, "[wvc1_prefix] NOMEM!");
                    return PLAYER_FAILED;
                }

                pkt->hdr->data = NULL;
                pkt->hdr->size = 0;
            }

            pkt->hdr->data = (char*)malloc(4);
            if (pkt->hdr->data == NULL) {
                CLog::Log(LOGDEBUG, "[wvc1_prefix] NOMEM!");
                return PLAYER_FAILED;
            }

            pkt->hdr->data[0] = 0;
            pkt->hdr->data[1] = 0;
            pkt->hdr->data[2] = 1;
            pkt->hdr->data[3] = 0xd;
            pkt->hdr->size = 4;
            pkt->newflag = 1;
        }
    }
    else if (para->video_format == VFORMAT_VP9) {
      vp9_update_frame_header(pkt);
    }
    else if (para->vcodec.dec_mode == STREAM_TYPE_FRAME && para->video_format == VFORMAT_AV1) {
      av1_add_frame_dec_info(para);
    }
    else if (para->vcodec.dec_mode == STREAM_TYPE_FRAME && para->video_format == VFORMAT_MPEG12)
      mpeg12_add_frame_dec_info(para);

  }
  return PLAYER_SUCCESS;
}

// calc padding if needed to match up pkt size
static inline int calc_chunk_size(int size)
{
// arch/arm64/include/asm/cache.h
#define L1_CACHE_SHIFT         (6)
#define L1_CACHE_BYTES         (1 << L1_CACHE_SHIFT)
//arch/arm64/include/asm/page-def.h
#define PAGE_SIZE              (4096)
//drivers/frame_provider/decoder/utils/vdec_input.c
#define MIN_FRAME_PADDING_SIZE ((int)(L1_CACHE_BYTES))

  int need_padding_size = MIN_FRAME_PADDING_SIZE;
  if (size < PAGE_SIZE) {
    need_padding_size += PAGE_SIZE - ((size + need_padding_size) & (PAGE_SIZE - 1));
  } else {
    /*to 64 bytes aligned;*/
    if (size & 0x3f)
      need_padding_size += 64 - (size & 0x3f);
  }
  return (size + need_padding_size);
}

/*************************************************************************/
CAMLCodec::CAMLCodec(CProcessInfo &processInfo)
  : m_opened(false)
  , m_speed(DVD_PLAYSPEED_NORMAL)
  , m_cur_pts(DVD_NOPTS_VALUE)
  , m_last_pts(DVD_NOPTS_VALUE)
  , m_bufferIndex(-1)
  , m_state(0)
  , m_processInfo(processInfo)
{
  am_private = new am_private_t();
  m_dll = new DllLibAmCodec;
  if(!m_dll->Load())
    CLog::Log(LOGWARNING, "CAMLCodec::CAMLCodec libamcodec.so not found");
  am_private->m_dll = m_dll;
  am_private->vcodec.handle             = -1; //init to invalid
  am_private->vcodec.cntl_handle        = -1;
  am_private->vcodec.sub_handle         = -1;
  am_private->vcodec.audio_utils_handle = -1;
}


CAMLCodec::~CAMLCodec()
{
  if (m_shadowAxisEvals)
    CLog::Log(LOGINFO, "GEOMDIAG shadowA codec: axis evals {} diffs {} records {}",
              m_shadowAxisEvals, m_shadowAxisDiffs, m_shadowAxisRecords);
  delete am_private;
  am_private = NULL;
  delete m_dll, m_dll = NULL;
}

float CAMLCodec::OMXPtsToSeconds(int omxpts)
{
  return static_cast<float>(omxpts) / PTS_FREQ;
}

int CAMLCodec::OMXDurationToNs(int duration)
{
  return static_cast<int>(static_cast<float>(duration) / PTS_FREQ * 1000000 );
}

int CAMLCodec::GetAmlDuration() const
{
  return am_private ? (am_private->video_rate * PTS_FREQ) / UNIT_FREQ : 0;
};

// docs/real_player_disc_session_design.md 4.1: the stream parser
// completes an access unit only once the next one starts, and fetches in
// quanta, so a segment's last pictures stay inside the decoder when no more
// input comes. On a drain that ends the stream (a close; never the stillframe
// squeeze, after which input may resume), once the decoder has consumed what
// it can (GetPicture), start one more (empty) access unit - an access unit
// delimiter - and push it past the fetch quantum with filler. Written earlier,
// while the segment's remaining input is still queued, it does not release the
// last pictures (Halo S2, phase 1 gate).
void CAMLCodec::SetDrain(bool drain, bool endOfStream, bool inputEnd)
{
  if (drain && !m_drain)
    m_drainInputMoved = std::chrono::steady_clock::now();
  m_drain = drain;
  m_drainEos = drain && (endOfStream || m_drainEos);
  m_drainInputEnd = drain && (inputEnd || m_drainInputEnd);
  if (!drain)
  {
    m_endReached = false;
    m_drainPadded = false;
    // input resumes without a flush (a growing recording, a stream that comes
    // back): the stopped decoder needs a reset before it is written to
    if (m_decoderEos)
      m_resetAfterEos = true;
    ClearDecoderEos();
  }
}

// The decoder flushes its reorder buffer (vh265 DEC_RESULT_EOS ->
// flush_output) only once told the input has ended and it has run out of it;
// without that a segment's last pictures (Halo S2: four) never come out.
void CAMLCodec::SignalDecoderEos()
{
  if (m_decoderEos || !m_opened || !am_private)
    return;
  // the stream path for HEVC only, as the padding; the frame path at the end of
  // a file only, so that a disc's segment joins stay as they are
  if (am_private->gcodec.dec_mode == STREAM_TYPE_STREAM ? am_private->video_format != VFORMAT_HEVC
                                                        : !m_drainInputEnd)
    return;
  m_decoderEos = true;
  m_dll->codec_set_eos(&am_private->vcodec, 1);
  CLog::Log(LOGDEBUG, "CAMLCodec::SignalDecoderEos - end of input signalled");
}

// Book-keeping only: a decoder that has reached its end of stream stays
// stopped (vh265 hevc->eos) until it is reinitialised, which a Reset does.
void CAMLCodec::ClearDecoderEos()
{
  if (!m_decoderEos || !m_opened || !am_private)
    return;
  m_decoderEos = false;
  m_dll->codec_set_eos(&am_private->vcodec, 0);
}

void CAMLCodec::WriteDrainPadding()
{
  if (m_drainPadded || !m_opened || !am_private ||
      am_private->gcodec.dec_mode != STREAM_TYPE_STREAM || am_private->video_format != VFORMAT_HEVC)
    return;

  constexpr size_t fillerPayload = 32 * 1024;
  std::vector<uint8_t> pad;
  pad.reserve(16 + fillerPayload);
  // AUD: nal_unit_type 35, pic_type 2 (any slice type) + rbsp stop bit
  const uint8_t aud[] = {0x00, 0x00, 0x00, 0x01, 0x46, 0x01, 0x50};
  pad.insert(pad.end(), std::begin(aud), std::end(aud));
  // FD_NUT: nal_unit_type 38, 0xFF payload, rbsp stop bit
  const uint8_t fd[] = {0x00, 0x00, 0x01, 0x4C, 0x01};
  pad.insert(pad.end(), std::begin(fd), std::end(fd));
  pad.insert(pad.end(), fillerPayload, 0xFF);
  pad.push_back(0x80);

  m_drainPadded = true;
  m_drainInputMoved = std::chrono::steady_clock::now();
  size_t written = 0;
  for (int tries = 0; written < pad.size() && tries < 50; ++tries)
  {
    const int n = m_dll->codec_write(&am_private->vcodec, pad.data() + written,
                                     static_cast<int>(pad.size() - written));
    if (n > 0)
      written += n;
    else
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  CLog::Log(LOGINFO, "CAMLCodec::WriteDrainPadding - wrote {} of {} bytes", written,
            pad.size());
}

bool CAMLCodec::OpenDecoder(CDVDStreamInfo &hints, bool doviIsFEL, bool isDualStream)
{
  // the stream's speed, set before the open (a start's caching pause comes
  // first): applied once the decoder is open, below. Overwritten here, the
  // decoder ran its last-frame timer through that pause (P4-38)
  const int speedBeforeOpen = m_speed;
  m_speedFix = aml_codec_speed_fix();
  m_speed = DVD_PLAYSPEED_NORMAL;
  m_drain = false;
  m_drainPadded = false;
  m_drainInputEnd = false;
  m_endReached = false;
  m_decoderEos = false;
  BDSTAGE::DecoderOpen();
  m_cur_pts = DVD_NOPTS_VALUE;
  m_softTelecine = false;
  m_filmAnchor = m_filmLastRaw = m_filmLastOut = DVD_NOPTS_VALUE;
  m_dst_rect.SetRect(0, 0, 0, 0);
  m_zoom = -1.0f;
  m_contrast = -1;
  m_brightness = -1;
  m_vadj1_enabled = false;
  m_hints = hints;
  m_openWidth = m_hints.width;
  m_openHeight = m_hints.height;
  m_state = 0;
  m_hints.pClock = hints.pClock;
  m_tp_last_frame = std::chrono::steady_clock::now();
  m_decoder_timeout = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderTimeout;
  m_buffer_level_ready = false;
  m_skipBufferFillGate = false;
  m_abort = false;
  m_starve_bypass = false;
  m_no_data_since_reset = true;
  m_probe_idle_start = m_probe_last_poll = m_tp_last_frame;
  // Must NOT also be cleared in Reset(): the write-failure recovery calls
  // Reset() itself, so clearing there would restart the give-up deadline on
  // every attempt and it could never expire.
  m_wrFailActive = false;
  // Mirror of CBitstreamConverter's tiny-IDR padding gate; see m_felIdrPadding.
  m_felIdrPadding = doviIsFEL;
  m_dvDecodeEnabled = false;
  m_park_start = {};
  m_park_reported = false;
  m_park_last_data_len = -1;
  {
    std::lock_guard<std::mutex> lock(m_amlVideoFileMutex);
    m_sessionGen++;
    m_outstanding.clear();
    m_releaseInOrder = aml_presentation_validated();
  }

  // The kernel's 4:2:0 -> 4:4:4 formatter sites chroma by the stream's chroma
  // location (common_drivers patch 0031, design: Silverbak). Written at every
  // open, never at close: a close/open pair across a disc stream change must
  // not reprogram the formatter twice under a held frame. Unspecified (0)
  // keeps the stock phase, which is also the spec default (type 0).
  CSysfsPath("/sys/module/aml_media/parameters/vfmt_chroma_loc",
             static_cast<int>(hints.chromaLocation));
  CLog::Log(LOGDEBUG,
            "CAMLCodec::OpenDecoder - chroma location {} (AVChromaLocation; 3 = topleft)",
            static_cast<int>(hints.chromaLocation));

  if (!OpenAmlVideo(hints))
  {
    CLog::Log(LOGERROR, "CAMLCodec::OpenDecoder - cannot open amlvideo device");
    return false;
  }

  // a FEL composite needs the video layer switched on afresh (disable_video
  // 1 -> 0); under a kept picture the layer stays on, ShowMainVideo(true) hits
  // its cache and the DV output stays black (M3GAN intro MEL -> FEL menu).
  // Dual-stream MEL joins take the keep fine (M3GAN's screensaver clip). Tear
  // down as a plain close does and let this join go black.
  m_felKeepStage = 0;
  if (aml_frame_kept() && (hints.dovi.dv_profile == 4 || hints.dovi.dv_profile == 7) &&
      doviIsFEL && aml_test_hook("felkeep_on"))
  {
    // TEST (open-issues item 5): the reset waits for this decoder's first
    // frame, so the joined picture stays until then instead of black
    m_felKeepStage = 1;
    CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder - FEL open keeps the joined picture to its first frame (test)");
  }
  else if (aml_frame_kept() && (hints.dovi.dv_profile == 4 || hints.dovi.dv_profile == 7) &&
      doviIsFEL && aml_test_hook("felkeep_plain"))
  {
    // TEST (open-issues item 5): no reset at all, as across a seek
    CLog::Log(LOGINFO,
              "CAMLCodec::OpenDecoder - FEL open keeps the joined picture, no reset (test)");
  }
  else if (aml_frame_kept() && (hints.dovi.dv_profile == 4 || hints.dovi.dv_profile == 7) &&
      doviIsFEL)
  {
    aml_drop_kept_frame("the next stream composites an enhancement layer");
    auto* display =
        static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem())->GetAmlDisplay();
    SetDvDebug(display, "enable_fel 0");
    SetDvDebug(display, "enable_mel 0");
    SetDvDebug(display, "force_unmap");
  }

  // a picture kept across the reinit stays until this decoder's first frame
  if (!aml_frame_kept())
    ShowMainVideo(false);

  am_packet_init(&am_private->am_pkt);
  // default stream type
  am_private->stream_type      = AM_STREAM_ES;
  // handle hints.
  am_private->video_width      = hints.width;
  am_private->video_height     = hints.height;
  am_private->video_codec_id   = hints.codec;
  am_private->video_codec_tag  = hints.codec_tag;

  am_private->video_pid        = -1;

  // handle video ratio
  AVRational video_ratio       = av_d2q(1, SHRT_MAX);
  //if (!hints.forced_aspect)
  //  video_ratio = av_d2q(hints.aspect, SHRT_MAX);
  am_private->video_ratio      = ((int32_t)video_ratio.num << 16) | video_ratio.den;
  am_private->video_ratio64    = ((int64_t)video_ratio.num << 32) | video_ratio.den;

  // handle video rate — UNIT_FREQ (96000) / fps gives the decoder tick count
  // per frame.  Common values:
  //   23.976fps → 4004,  24fps → 4000,  25fps → 3840,
  //   29.97fps  → 3203,  30fps → 3200,  50fps → 1920,  59.94fps → 1602
  if (hints.fpsrate > 0 && hints.fpsscale != 0)
  {
    am_private->video_rate = 0.5f + (float)UNIT_FREQ * hints.fpsscale / hints.fpsrate;
  }
  else
    am_private->video_rate = 0.5f + (float)UNIT_FREQ * 1001 / 30000; // ~29.97fps fallback

  // Interlaced content reported at field rate needs converting to frame rate
  // for the decoder firmware.  video_rate <= 1920 means >~48 fields/s:
  //   PAL  50i:    1920 → 3840  (25fps)
  //   NTSC 59.94i: 1602 → 3203  (29.97fps)
  //   NTSC 60i:    1600 → 3200  (30fps)
  // Recalculate from source (fpsscale * 2) to avoid rounding error from
  // doubling the already-rounded field rate.  Gate on hints.interlaced to
  // avoid halving genuine progressive content (720p50, 1080p50, etc.).
  if (hints.interlaced && am_private->video_rate <= 1920)
  {
    CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder video_rate exception");
    am_private->video_rate = 0.5f + (float)UNIT_FREQ * hints.fpsscale * 2 / hints.fpsrate;
  }

  // SD H.264 in mp4/avi containers can report wrong fps due to unreliable
  // container-level timing metadata (60fps or 30fps instead of 23.976fps).
  // Gate on codec_tag != 0: mp4 ('avc1') and avi ('H264') set a FourCC,
  // while MKV/TS leave it at 0 and derive timing from the stream itself.
  if (hints.codec == AV_CODEC_ID_H264 && hints.codec_tag != 0 && hints.width <= 720)
  {
    // 59.94fps (video_rate 1602) → actually 23.976fps (video_rate 4004)
    if (am_private->video_rate == 1602)
    {
      CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder video_rate exception");
      am_private->video_rate = 0.5f + (float)UNIT_FREQ * 1001 / 24000;
    }
    // ~29.97-30fps (video_rate 3200-3210) → actually 23.976fps (video_rate 4004)
    else if (am_private->video_rate >= 3200 && am_private->video_rate <= 3210)
    {
      CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder video_rate exception");
      am_private->video_rate = 0.5f + (float)UNIT_FREQ * 1001 / 24000;
    }
  }

  // handle orientation
  am_private->video_rotation_degree = 0;
  if (hints.orientation == 90)
    am_private->video_rotation_degree = 1;
  else if (hints.orientation == 180)
    am_private->video_rotation_degree = 2;
  else if (hints.orientation == 270)
    am_private->video_rotation_degree = 3;
  // handle extradata
  am_private->video_format      = codecid_to_vformat(hints.codec);
  if ((am_private->video_format == VFORMAT_H264)
    && (hints.width > 1920 || hints.height > 1088)
    && (aml_support_h264_4k2k() == AML_HAS_H264_4K2K))
  {
    am_private->video_format = VFORMAT_H264_4K2K;
  }
  else if ((am_private->video_format == VFORMAT_H264) &&
          ((am_private->video_codec_tag == CODEC_TAG_AMVC) ||
           (am_private->video_codec_tag == CODEC_TAG_MVC1)))
  {
    am_private->video_format = VFORMAT_H264MVC;
  }

  if (am_private->video_format != VFORMAT_H264MVC && !m_hevcMvPairDoubleWrite &&
      (m_hints.stereo_mode == "block_lr" || m_hints.stereo_mode == "block_rl"))
    m_hints.stereo_mode = "mono";

  switch (am_private->video_format)
  {
    default:
      am_private->extradata = hints.extradata;
      break;
    case VFORMAT_REAL:
    case VFORMAT_MPEG12:
      break;
  }

  if (am_private->stream_type == AM_STREAM_ES && am_private->video_codec_tag != 0)
    am_private->video_codec_type = codec_tag_to_vdec_type(am_private->video_codec_tag);
  else if (am_private->video_codec_type == VIDEO_DEC_FORMAT_UNKNOW)
    am_private->video_codec_type = codec_tag_to_vdec_type(am_private->video_codec_id);

  CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder "
    "hints.width({:d}), hints.height({:d}), hints.codec({:d}){:s}",
    hints.width, hints.height, hints.codec,
    hints.codec_tag ? StringUtils::Format(", hints.codec_tag({:4.4s})", (char *)&hints.codec_tag) : StringUtils::Format(", codec_id({:d})", am_private->video_codec_id));
  CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder hints.fpsrate({:d}), hints.fpsscale({:d}), video_rate({:d})",
    hints.fpsrate, hints.fpsscale, am_private->video_rate);
  CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder hints.aspect({:f}), video_ratio.num({:d}), video_ratio.den({:d})",
    hints.aspect, video_ratio.num, video_ratio.den);
  CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder hints.orientation({:d}), hints.forced_aspect({:d}), hints.extrasize({:d})",
    hints.orientation, hints.forced_aspect, hints.extradata.GetSize());

  std::string hdrType = CStreamDetails::HdrTypeToString(hints.hdrType);
  if (hdrType.size())
    CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder hdr type: {}", hdrType);

  if (hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
    CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder DOVI: version {:d}.{:d}, profile {:d}{}",
      hints.dovi.dv_version_major, hints.dovi.dv_version_minor, hints.dovi.dv_profile,
      (hints.dovi.dv_profile == 4 || hints.dovi.dv_profile == 7) ?
      (doviIsFEL ? ", full enhancement layer" : ", minimum enhancement layer") : "");

  m_processInfo.SetVideoDAR(hints.aspect);
  CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder decoder timeout: {:d}s",
    m_decoder_timeout);

  // default video codec params
  am_private->gcodec.noblock     = 0;
  am_private->gcodec.video_pid   = am_private->video_pid;
  am_private->gcodec.video_type  = am_private->video_format;
  am_private->gcodec.stream_type = STREAM_TYPE_ES_VIDEO;
  am_private->gcodec.format      = am_private->video_codec_type;
  am_private->gcodec.width       = am_private->video_width;
  am_private->gcodec.height      = am_private->video_height;
  am_private->gcodec.rate        = am_private->video_rate;
  am_private->gcodec.ratio       = am_private->video_ratio;
  am_private->gcodec.ratio64     = am_private->video_ratio64;
  am_private->gcodec.param       = NULL;
  am_private->gcodec.dec_mode    = STREAM_TYPE_FRAME;
  am_private->gcodec.video_path  = FRAME_BASE_PATH_AMLVIDEO_AMVIDEO;

  // enable Dolby Vision driver when 'dovi.ko' is available
  bool device_support_dv(aml_support_dolby_vision());
  MAINCOUPLING("CAMLDisplay aml_display_support_dv");
  bool display_support_dv(
      DISPLAYSTATE::Dv(static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem())
                           ->GetAmlDisplay()
                           ->aml_display_support_dv()));
  bool user_dv_disable(OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISABLE));
  // VS10 engine can output SDR/HDR10 to a non-DV display, so allow the DV core
  // to be enabled even when the display itself does not advertise DV support.
  bool vs10_active(aml_dv_get_vs10_pending() != DOLBY_VISION_OUTPUT_MODE_BYPASS);
  // phase 5 step 5.E1b (log only): the same decision from inputs taken now
  AmlDvInputs dvIn;
  dvIn.deviceSupportsDv = device_support_dv;
  dvIn.userDisabled = user_dv_disable;
  dvIn.streamIsDv = hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION;
  dvIn.dvProfile = hints.dovi.dv_profile;
  dvIn.dvBlCompat = hints.dovi.dv_bl_signal_compatibility_id;
  dvIn.displaySupportsDv = display_support_dv;
  // read only where the decision uses it, as the branch below does
  dvIn.displaySupportsPq = !display_support_dv && aml_display_support_hdr_pq();
  dvIn.vs10Pending = aml_dv_get_vs10_pending();
  dvIn.playerLed = OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) == AML_DV_PLAYER_LED;
  dvIn.stockConvert = OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_NONDV_STOCKCONVERT);
  dvIn.discSession = aml_dv_disc_session();
  dvIn.presentationValidated = aml_presentation_validated();
  dvIn.fileEngageOff = XFILE::CFile::Exists("special://profile/dvfile_engage_off");
  const AmlDvDecision dvShadow = aml_dv_resolve_output(dvIn);
  AmlDvDecision dvActual;
  // a native DV open below turns HDR10+ off; nothing else turns it back on
  const bool displaySupportsHdr10Plus =
      DISPLAYSTATE::HdrCaps(CServiceBroker::GetWinSystem()->GetDisplayHDRCapabilities())
          .SupportsHDR10Plus();
  bool dv_enable(device_support_dv && !user_dv_disable &&
    hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
    (display_support_dv || hints.dovi.dv_profile == 5 ||
     (hints.dovi.dv_profile == 20 && hints.dovi.dv_bl_signal_compatibility_id == 0) ||
     vs10_active));
  // the condition gcodec.dv_enable is written under below
  m_dvDecodeEnabled = dv_enable && hints.dovi.dv_profile != 0;
  // real DV source (VS10 conversions carry the DV label with profile 0): read
  // by a live VS10 Original to keep the core only for a DV source
  aml_dv_set_source_is_dv(hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
                          hints.dovi.dv_profile != 0);
  CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder Amlogic device {} support DV, DV is {} by user, display {} support DV, DV system is {}",
    device_support_dv ? "does" : "does not", user_dv_disable ? "disabled" : "enabled",
    display_support_dv ? "does" : "does not", dv_enable ? "enabled" : "disabled");

  auto* AmlDisplay =
      static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem())->GetAmlDisplay();

  // The video-plane output mode this stream resolves to (recorded below and read
  // by CRendererAML::Configure to gate the GUI/OSD PQ encoding). BYPASS = the DV
  // core is not forcing an output, i.e. native SDR/HDR10/HLG passthrough.
  // DvApply (5.B1-8): the DV writes as one W job; V waits, so the job may use its locals
  OUTPUT::COutputWorker::Get().Run(
      OUTPUT::Lane::DECODER, "dv apply",
      [&]
      {
        // 5.G2 GT-6 (user ruling 2026-11-22, "VS10 + disc segments"): a decoder open in a
        // route session (a disc's segment change DV <-> non-DV) whose output changes the regime
        // takes C's OSD hold over these writes; bounded under V's 1 s wait for this job
        DISPLAYSTATE::COsdHoldScope hold(
            [&]
            {
              return DISPLAYSTATE::PredictStreamTag(
                  hints.hdrType, hints.colorTransferCharacteristic, dvShadow.outputMode);
            },
            "dv apply", dvShadow.outputMode, 500);
        unsigned int dv_output_mode = DOLBY_VISION_OUTPUT_MODE_BYPASS;
        if (displaySupportsHdr10Plus)
          AmlDisplay->aml_set_drmProperty("enable_hdr10plus", DRM_MODE_OBJECT_CRTC, 1);
        if (dv_enable)
        {
          // enable Dolby Vision
          AmlDisplay->aml_set_drmProperty("dv_enable", DRM_MODE_OBJECT_CRTC, 1);

          // optional VSVDB max-luminance override (force_vsvdb/vsvdb_data), or clear it
          aml_dv_apply_vsvdb();

          // kernel 0050: only the title's own RPU may go out in its own format
          aml_dv_set_source_native(hints.dovi.dv_profile != 0 && m_dvSourceNative);

          // use player led mode when enabled
          const bool ll_player_led =
              (OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) == AML_DV_PLAYER_LED ||
               !display_support_dv);
          const unsigned int ll_want =
              ll_player_led ? DOLBY_VISION_LL_YUV422 : DOLBY_VISION_LL_DISABLE;
          AmlDisplay->aml_set_drmProperty("dv_ll_policy", DRM_MODE_OBJECT_CRTC, ll_want);
          dvActual.llPolicy = ll_want;
          // This decoder open is the ONLY place the LED choice reaches the driver:
          // CloseDecoder never resets dolby_vision_ll_policy and aml_dv_set_vs10_mode()
          // never re-asserts it, so between streams it is whatever the last DV open
          // left. That makes a silently-dropped write indistinguishable from a stale
          // one in the field, so read the module param back rather than trusting the
          // DRM property round-trip, and say so when they disagree.
          {
            CSysfsPath ll_policy{"/sys/module/aml_media/parameters/dolby_vision_ll_policy"};
            const int ll_got = ll_policy.Exists() ? ll_policy.Get<int>().value_or(-1) : -1;
            CLog::Log(ll_got == static_cast<int>(ll_want) ? LOGDEBUG : LOGWARNING,
                      "CAMLCodec::OpenDecoder - DV {} led: dolby_vision_ll_policy requested {}, "
                      "reads back {}", ll_player_led ? "player" : "TV", ll_want, ll_got);
          }

          // setup Dolby Vision VS-Engine for non DV media
          if (hints.dovi.dv_profile == 0)
          {
            AmlDisplay->aml_set_drmProperty("dv_policy", DRM_MODE_OBJECT_CRTC, AMDV_FORCE_OUTPUT_MODE);
            dvActual.policy = AMDV_FORCE_OUTPUT_MODE;
            unsigned int vs10_mode = aml_dv_resolve_tunnel_mode(aml_dv_get_vs10_pending());
            if (vs10_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS)
            {
              // VS10 engine: force the user-selected output mode for this source type
              // (SDR/HDR10/DV) rather than always converting to DV.
              AmlDisplay->aml_set_drmProperty("dv_mode", DRM_MODE_OBJECT_CRTC, vs10_mode);
              if (vs10_mode == DOLBY_VISION_OUTPUT_MODE_HDR10)
                aml_dv_set_hdr10_osd_brightness(OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_OSD_BRIGHTNESS));
              dv_output_mode = vs10_mode;
            }
            else if (OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) == AML_DV_PLAYER_LED)
            {
              AmlDisplay->aml_set_drmProperty("dv_mode", DRM_MODE_OBJECT_CRTC, AMDV_OUTPUT_MODE_IPT);
              dv_output_mode = DOLBY_VISION_OUTPUT_MODE_IPT;
            }
            else
            {
              AmlDisplay->aml_set_drmProperty("dv_mode", DRM_MODE_OBJECT_CRTC,
                                              AMDV_OUTPUT_MODE_IPT_TUNNEL);
              dv_output_mode = DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;
            }
          }
          else
          {
            AmlDisplay->aml_set_drmProperty("enable_hdr10plus", DRM_MODE_OBJECT_CRTC, 0);
            am_private->gcodec.dv_enable = 1;
            // VS10 for native DV sources: optionally convert DV to SDR/HDR10 output
            // (vs10.dv = SDR/HDR10). Default (IPT/native) leaves the DV tunnel intact.
            unsigned int vs10_mode = aml_dv_get_vs10_pending();
            // A non-DV display can't show the native DV tunnel, so a DV source left at
            // the default "native" output is a black/broken picture -- notably profile
            // 5, which has no HDR10 base layer to fall back to (profile 7/8 get their
            // RPU stripped upstream and degrade to HDR10). Coerce native/bypass to a
            // display-compatible VS10 conversion: HDR10 if the panel takes PQ, else SDR.
            //
            // Unless the user has handed that job to CoreELEC's own path. Upstream
            // 5591768488 sets dolby_vision_ll_policy = LL_YUV422 whenever the sink
            // cannot take DV (written above), intending the core to map to the best
            // format the display reports. Forcing an output mode here overrides that,
            // so the two cannot be judged against each other while both run. With the
            // setting on we leave the mode alone and let the LL policy drive; the core
            // stays engaged either way, which is what makes the comparison possible on
            // profile 7/8 as well as profile 5.
            const bool stock_convert = OUTPUT::CSettingsMirror::Get().GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_NONDV_STOCKCONVERT);
            if (!aml_display_support_dv() && stock_convert)
            {
              CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder - non-DV display: leaving the "
                        "conversion to CoreELEC (ll_policy), VS10 output mode not forced");
            }
            else if (!aml_display_support_dv() &&
                vs10_mode != DOLBY_VISION_OUTPUT_MODE_SDR10 &&
                vs10_mode != DOLBY_VISION_OUTPUT_MODE_HDR10)
              vs10_mode = aml_display_support_hdr_pq() ? DOLBY_VISION_OUTPUT_MODE_HDR10
                                                       : DOLBY_VISION_OUTPUT_MODE_SDR10;
            if (vs10_mode == DOLBY_VISION_OUTPUT_MODE_SDR10 || vs10_mode == DOLBY_VISION_OUTPUT_MODE_HDR10)
            {
              CSysfsPath("/sys/module/aml_media/parameters/dolby_vision_policy", AMDV_FORCE_OUTPUT_MODE);
              dvActual.policy = AMDV_FORCE_OUTPUT_MODE;
              CSysfsPath("/sys/class/amdolby_vision/dv_mode", (vs10_mode + 1) % 6);
              if (vs10_mode == DOLBY_VISION_OUTPUT_MODE_HDR10)
                aml_dv_set_hdr10_osd_brightness(OUTPUT::CSettingsMirror::Get().GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_OSD_BRIGHTNESS));
              dv_output_mode = vs10_mode;
            }
            else if (stock_convert && !aml_display_support_dv())
            {
              // CoreELEC's path drives the conversion from the LL policy written
              // above, so put the core back to following the source rather than
              // leaving whatever a previous stream (or the disc-session pre-engage)
              // left in dolby_vision_policy - a stale FORCE_OUTPUT_MODE would keep
              // forcing the previous mode and make the comparison meaningless.
              CSysfsPath("/sys/module/aml_media/parameters/dolby_vision_policy", AMDV_FOLLOW_SOURCE);
              dvActual.policy = AMDV_FOLLOW_SOURCE;
              // What the sink actually ends up receiving, for the GUI/OSD encoding
              // gate: upstream maps to the best format the display reports, so PQ
              // when the panel takes PQ and SDR otherwise. Reporting IPT_TUNNEL here
              // would PQ-encode the OSD over an SDR output.
              dv_output_mode = aml_display_support_hdr_pq() ? DOLBY_VISION_OUTPUT_MODE_HDR10
                                                            : DOLBY_VISION_OUTPUT_MODE_SDR10;
            }
            else
            {
              // Native DV output (tunnel left intact): the sink receives a PQ signal.
              dv_output_mode = DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;
              // Left to the first frame, the kernel raises DV after the start: it holds
              // the picture two vsyncs for the VSIF and the sink re-locks while the
              // clock runs. Engage it at the mode set instead, as a disc session does.
              if (!aml_dv_disc_session() && aml_presentation_validated() &&
                  !XFILE::CFile::Exists("special://profile/dvfile_engage_off"))
              {
                aml_dv_request_file_engage();
                dvActual.fileEngage = true;
              }
            }
          }

          // a close that kept its picture (design 4.3) skipped the layer reset; the
          // dual-layer branch below writes both switches itself
          if (aml_frame_kept() && hints.dovi.dv_profile != 4 && hints.dovi.dv_profile != 7)
          {
            SetDvDebug(AmlDisplay, "enable_fel 0");
            SetDvDebug(AmlDisplay, "enable_mel 0");
          }

          if (hints.dovi.dv_profile == 4 || hints.dovi.dv_profile == 7)
          {
            // Stream path for FEL, and for dual-stream (disc) MEL titles: the
            // frame-based vh265 input path mishandles the EOS NAL that closes every
            // m2ts segment (over-decode error storm, ~1s of dropped frames per
            // playitem boundary = judder, and a possible decoder wedge on a
            // FEL->MEL reopen), while the stream-based path discards it and keeps
            // decoding. Single-stream MEL (MKV remuxes carry no in-stream EOS) and
            // menu clips (stills; validated seamless/keep-alive path) stay on the
            // frame path.
            // both layer switches are written at every open: a close that kept its
            // picture (design 4.3) skips the reset to 0
            SetDvDebug(AmlDisplay,
                       doviIsFEL || (isDualStream && !hints.stills) ? "enable_fel 1" : "enable_fel 0");
            SetDvDebug(AmlDisplay,
                       doviIsFEL || (isDualStream && !hints.stills) ? "enable_mel 1" : "enable_mel 0");
            if (doviIsFEL || (isDualStream && !hints.stills))
            {
              am_private->gcodec.dec_mode = STREAM_TYPE_STREAM;
              // Dual-stream DV is fed one short m2ts segment at a time (disc
              // playitems, or a file-played BL+EL rip), so the stream buffer can
              // reach EOS long before the 90%-full readiness gate in AddData is
              // satisfiable — frames then decode but are never dequeued and playback
              // wedges in a starve/reopen loop. Skip the fill gate for ALL
              // dual-stream DV; single-track FEL/MEL remuxes keep it.
              m_skipBufferFillGate = isDualStream;
            }
          }
        }
        // Mirror of the guarded write in CloseDecoder, and reachable in-session: an
        // HDR10/HDR10+ menu-domain segment is pre-engaged for DV, then the HDR10+
        // conversion candidate check forces vs10Mode back to BYPASS and declines the
        // DOLBYVISION hint - so this else fires while the session still holds DV
        // engaged. Disabling here gates amdolby_vision_proc() off entirely, so the
        // hold can never be cleared and the mode stays at IPT_TUNNEL: the segment
        // plays a DV wire over an HDR10 decode, and an abnormal exit there needs a
        // reboot to recover.
        else if (!aml_dv_disc_engaged())
          AmlDisplay->aml_set_drmProperty("dv_enable", DRM_MODE_OBJECT_CRTC, 0);

        // 5.G2 GT-2: the facts W resolves the published class from (the stream's pictures
        // carry these hints)
        DISPLAYSTATE::NoteRegimeStream(hints.hdrType, hints.colorTransferCharacteristic);
        // Publish the resolved output mode so CRendererAML::Configure encodes the
        // GUI/OSD to match the actual signal the sink receives this stream.
        aml_dv_set_output_mode(dv_output_mode, DISPLAYSTATE::DV_WRITER_DV_APPLY);
        dvActual.enable = dv_enable;
        dvActual.outputMode = dv_output_mode;
        {
          const bool match = dvShadow.enable == dvActual.enable &&
                             dvShadow.llPolicy == dvActual.llPolicy &&
                             dvShadow.policy == dvActual.policy &&
                             dvShadow.outputMode == dvActual.outputMode &&
                             dvShadow.fileEngage == dvActual.fileEngage;
          CLog::Log(LOGINFO,
                    "RESOLVE dv shadow: {} enable {}/{} ll {}/{} policy {}/{} output {}/{} engage {}/{} "
                    "(profile {}, vs10 {}, display dv {} pq {}, player-led {}, stock {})",
                    match ? "MATCH" : "DIFF", dvShadow.enable, dvActual.enable, dvShadow.llPolicy,
                    dvActual.llPolicy, dvShadow.policy, dvActual.policy, dvShadow.outputMode,
                    dvActual.outputMode, dvShadow.fileEngage, dvActual.fileEngage, dvIn.dvProfile,
                    dvIn.vs10Pending, dvIn.displaySupportsDv, dvIn.displaySupportsPq, dvIn.playerLed,
                    dvIn.stockConvert);
        }

        // Key the target overrides on the same resolved mode, not the requested VS10
        // mode: the legacy HDR2DV/SDR2DV toggle and the HDR10+ -> DV conversion leave
        // the pending mode at BYPASS while the branches above still output DV.
        aml_dv_apply_target_overrides(dv_output_mode);
        WIRECLASS::CWireClassProbe::Get().SetDecoderSource(WIRECLASS::FromHdrType(hints.hdrType));
        WIRECLASS::CWireClassProbe::Get().Notify("decoder open", WIRECLASS::Source::UNKNOWN);
      },
      0, std::chrono::milliseconds(1000));

  // DEC_CONTROL_FLAG_DISABLE_FAST_POC
  CSysfsPath("/sys/module/amvdec_h264/parameters/dec_control", 4);

  switch(am_private->video_format)
  {
    default:
      break;
    case VFORMAT_MPEG4:
      am_private->gcodec.param = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | KEYFRAME_PTS_ONLY);
      break;
    case VFORMAT_H264MVC:
      am_private->gcodec.dec_mode = STREAM_TYPE_SINGLE;
      [[fallthrough]];
    case VFORMAT_H264:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_H264;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      // h264 in an avi file
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
    case VFORMAT_H264_4K2K:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_H264_4K2K;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      // h264 in an avi file
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
    case VFORMAT_REAL:
      am_private->stream_type = AM_STREAM_RM;
      am_private->gcodec.noblock = 1;
      am_private->gcodec.stream_type = STREAM_TYPE_RM;
      am_private->gcodec.ratio = 0x100;
      am_private->gcodec.ratio64 = 0;
      {
        static unsigned short tbl[9] = {0};
        if (VIDEO_DEC_FORMAT_REAL_8 == am_private->video_codec_type)
        {
          am_private->gcodec.extra = am_private->extradata.GetData()[1] & 7;
          tbl[0] = (((am_private->gcodec.width  >> 2) - 1) << 8)
                 | (((am_private->gcodec.height >> 2) - 1) & 0xff);
          unsigned int j;
          for (unsigned int i = 1; i <= am_private->gcodec.extra; i++)
          {
            j = 2 * (i - 1);
            tbl[i] = ((am_private->extradata.GetData()[8 + j] - 1) << 8) | ((am_private->extradata.GetData()[8 + j + 1] - 1) & 0xff);
          }
        }
        am_private->gcodec.param = &tbl;
      }
      break;
    case VFORMAT_VC1:
      // vc1 in an avi file
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)KEYFRAME_PTS_ONLY;
      am_private->gcodec.dec_mode = STREAM_TYPE_SINGLE;
      break;
    case VFORMAT_HEVC:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_HEVC;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      if (am_private->gcodec.dec_mode == STREAM_TYPE_STREAM)
        CSysfsPath("/sys/module/amvdec_h265/parameters/nal_skip_policy", 1);
      else
        CSysfsPath("/sys/module/amvdec_h265/parameters/nal_skip_policy", 2);
      break;
    case VFORMAT_H266:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_H266;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
    case VFORMAT_VP9:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_VP9;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
    case VFORMAT_AV1:
      // disable fb decoder if lower than 8k
      if (aml_get_cpufamily_id() >= AML_S5)
      {
        if (hints.width < 7680 || hints.height < 4320)
          CSysfsPath("/sys/module/amvdec_av1_fb/parameters/front_back_mode", 0);
        else
          CSysfsPath("/sys/module/amvdec_av1_fb/parameters/front_back_mode", 1);
      }
      break;
  }
  am_private->gcodec.param = (void *)((std::uintptr_t)am_private->gcodec.param | (am_private->video_rotation_degree << 16));

  // translate from generic to firmware version dependent
  m_dll->codec_init_para(&am_private->gcodec, &am_private->vcodec);

  std::string config_data = GetHDRStaticMetadata(dv_enable);
  if (m_hevcMvPairDoubleWrite)
  {
    config_data += StringUtils::Format("{}hevc_mv_pair:{};hevc_double_write_mode:{}",
                                       config_data.empty() ? "" : ";", m_hevcMvPairPocOffset,
                                       m_hevcMvPairDoubleWrite.load());
    m_hevcMvPairSwap = HevcMvPairSwap();
    CSysfsPath(MVHEVC_SWAP_VIEWS, m_hevcMvPairSwap ? 1 : 0);
  }

  // Above 30 fps the render queue holds most of the stock 16-buffer pool, so
  // a stretch needing more reference frames stalls the decoder on a free
  // buffer and the lead drains. Ask for the driver's 24-buffer cap.
  if (am_private->video_format == VFORMAT_HEVC && aml_presentation_validated() &&
      m_hints.fpsscale > 0 && m_hints.fpsrate > 30 * m_hints.fpsscale)
  {
    config_data += StringUtils::Format("{}parm_buffer_margin:{}",
                                       config_data.empty() ? "" : ";", HEVC_HFR_BUFFER_MARGIN);
    CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder HEVC {:.3f} fps: decoder buffer margin {}",
              static_cast<double>(m_hints.fpsrate) / m_hints.fpsscale, HEVC_HFR_BUFFER_MARGIN);
  }

  // Film the demuxer found soft-telecined: the driver sends whole frames.
  if (am_private->video_format == VFORMAT_VC1 && hints.softTelecine && aml_presentation_validated())
  {
    m_softTelecine = true;
    config_data += StringUtils::Format("{}parm_vc1_progressive:1", config_data.empty() ? "" : ";");
    CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder VC-1 soft telecine: progressive frames");
  }

  if (!config_data.empty())
  {
    am_private->vcodec.config_len = static_cast<int>(config_data.size());
    am_private->vcodec.config = (char*)malloc(config_data.size() + 1);
    if (am_private->vcodec.config)
    {
      config_data.copy(am_private->vcodec.config, config_data.size());
      am_private->vcodec.config[am_private->vcodec.config_len] = '\0';
    }
    else
    {
      am_private->vcodec.config_len = 0;
      CLog::Log(LOGERROR, "CAMLCodec::OpenDecoder - config alloc failed");
    }
  }

  if (am_private->vcodec.dec_mode == STREAM_TYPE_SINGLE)
  {
    m_defaultVfmMap = GetVfmMap("default");
    SetVfmMap("default", "decoder amlvideo deinterlace amvideo");
  }

  int ret = m_dll->codec_init(&am_private->vcodec);
  if (ret != CODEC_ERROR_NONE)
  {
    CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder codec init failed, ret=0x{:x}", -ret);
    return false;
  }

  am_private->dumpdemux = false;
  dumpfile_open(am_private);

  m_dll->codec_pause(&am_private->vcodec);

  m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
  m_dll->codec_set_video_delay_limited_ms(&am_private->vcodec, 1000);

  m_dll->codec_set_cntl_avthresh(&am_private->vcodec, AV_SYNC_THRESH);
  m_dll->codec_set_cntl_syncthresh(&am_private->vcodec, 0);
  // disable tsync, we are playing video disconnected from audio.
  CSysfsPath("/sys/class/tsync/enable", 0);

  am_private->am_pkt.codec = &am_private->vcodec;
  am_private->hdr_buf.size = 0;
  free(am_private->hdr_buf.data);
  am_private->hdr_buf.data = NULL;
  pre_header_feeding(am_private, &am_private->am_pkt);

  // 5.H: main's published GUI row (m_Resolution's), today's read before main's first publish;
  // SetVideoRect overwrites it with the first video rect
  GUISNAPSHOT::SSnapshot gui;
  if (GUISNAPSHOT::Read(gui) && gui.valid)
    m_display_rect = CRect(0, 0, gui.rawRow.width, gui.rawRow.height);
  else
  {
    MAINCOUPLING("CDisplaySettings GetCurrentResolutionInfo");
    m_display_rect = CRect(0, 0, CDisplaySettings::GetInstance().GetCurrentResolutionInfo().iWidth, CDisplaySettings::GetInstance().GetCurrentResolutionInfo().iHeight);
  }

  CSysfsPath("/sys/class/video/freerun_mode", 1);

  m_opened = true;
  m_diagOpenTime = std::chrono::steady_clock::now();
  m_diagGetPictureCalls = 0;
  m_diagPictures = 0;
  m_diagRateChanges = 0;
  for (auto& bin : m_diagRateUs)
    bin = 0;
  m_diagRateMaxUs = 0;
  // vcodec is open, update speed if it was
  // changed before VideoPlayer called OpenDecoder.
  SetSpeed(m_speedFix ? speedBeforeOpen : m_speed);
  SetPollDevice(am_private->vcodec.cntl_handle);

  return true;
}

bool CAMLCodec::OpenAmlVideo(const CDVDStreamInfo &hints)
{
  PosixFilePtr amlVideoFile = std::make_shared<PosixFile>();
  if (!amlVideoFile->Open("/dev/video10", O_RDONLY | O_NONBLOCK))
  {
    CLog::Log(LOGERROR, "CAMLCodec::OpenAmlVideo - cannot open V4L amlvideo device /dev/video10: {}", strerror(errno));
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(m_amlVideoFileMutex);
    m_amlVideoFile = amlVideoFile;
  }

  return true;
}

bool CAMLCodec::Enable_vadj1(void)
{
  // test (geometrytick_vadj1fail): the first n enables fail, process-wide
  static std::atomic<int> s_testFailed{0};
  if (s_testFailed.load() < aml_geometrytick_hooks().vadj1FailCalls)
  {
    CLog::Log(LOGWARNING, "GEOMETRYTICK test: vadj1 enable {} failed",
              s_testFailed.fetch_add(1) + 1);
    return false;
  }
  struct vpp_pq_ctrl_s vpp_pq_ctrl = {};
  struct pq_ctrl_s pq_ctrl = {};
  vpp_pq_ctrl.length = sizeof(struct pq_ctrl_s);
  vpp_pq_ctrl.ptr = (void *)&pq_ctrl;

  PosixFilePtr amvecm = std::make_shared<PosixFile>();
  if (!amvecm->Open("/dev/amvecm", O_RDWR))
  {
    CLog::Log(LOGERROR, "CAMLCodec::Enable_vadj1 - cannot open amvecm driver /dev/amvecm: {}", strerror(errno));
    return false;
  }

  if (amvecm->IOControl(AMVECM_IOC_G_PQ_CTRL, &vpp_pq_ctrl) < 0)
  {
    CLog::Log(LOGERROR, "CAMLCodec::Enable_vadj1 - AMVECM_IOC_G_PQ_CTRL failed: {}", strerror(errno));
    return false;
  }

  // enable vadj1 brightness and contrast control
  if (pq_ctrl.vadj1_en != 1)
  {
    pq_ctrl.vadj1_en = 1;

    if (amvecm->IOControl(AMVECM_IOC_S_PQ_CTRL, &vpp_pq_ctrl) < 0)
    {
      CLog::Log(LOGERROR, "CAMLCodec::Enable_vadj1 - AMVECM_IOC_S_PQ_CTRL failed: {}", strerror(errno));
      return false;
    }

    CLog::Log(LOGINFO, "CAMLCodec::Enable_vadj1 - vadj1 brightness/contrast control got enabled");
  }

  return true;
}

std::string CAMLCodec::GetVfmMap(const std::string &name)
{
  std::string vfmMap;
  CSysfsPath map{"/sys/class/vfm/map"};
  if (map.Exists())
    vfmMap = map.Get<std::string>().value_or("");
  std::vector<std::string> sections = StringUtils::Split(vfmMap, '\n');
  std::string sectionMap;
  for (size_t i = 0; i < sections.size(); ++i)
  {
    size_t brace = sections[i].find('{');
    if (brace == std::string::npos)
      continue;
    std::string id = sections[i].substr(0, brace);
    StringUtils::Trim(id);
    if (!id.empty() && StringUtils::EndsWith(id, name) &&
        (id.size() == name.size() || id[id.size() - name.size() - 1] == ' '))
    {
      sectionMap = sections[i];
      break;
    }
  }

  if (sectionMap.empty())
    return sectionMap;

  size_t openingBracePos = sectionMap.find('{') + 1;
  sectionMap = sectionMap.substr(openingBracePos, sectionMap.size() - openingBracePos - 1);
  for (char digit = '0'; digit <= '9'; ++digit)
    StringUtils::Replace(sectionMap, std::string("(") + digit + ")", "");
  StringUtils::Trim(sectionMap);

  return sectionMap;
}

void CAMLCodec::SetVfmMap(const std::string &name, const std::string &map)
{
  CSysfsPath vfm_map{"/sys/class/vfm/map"};
  if (vfm_map.Exists())
  {
    vfm_map.Set("rm " + name);
    vfm_map.Set("add " + name + " " + map);
  }
}

void CAMLCodec::CloseDecoder()
{
  WIRECLASS::CWireClassProbe::Get().SetDecoderSource(WIRECLASS::Source::UNKNOWN);
  aml_dv_set_source_is_dv(false);
  m_dvDecodeEnabled = false;
  // TEST (felkeep_on): closed before its first frame - the kept picture goes
  // as a plain FEL open would have dropped it
  if (m_felKeepStage.exchange(0) == 1)
    aml_drop_kept_frame("FEL closed before its first frame (test)");
  auto* AmlDisplay =
      static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem())->GetAmlDisplay();

  SetPollDevice(-1);

  // a mid-play reopen's new session makes the frame-locked writer apply it again
  if (m_fullStereoFramePacking)
    aml_set_3d_video_mode(MODE_3D_DISABLE, false, 3);

  // never leave vcodec ff/rw or paused.
  if (m_speed != DVD_PLAYSPEED_NORMAL)
  {
    //m_dll->codec_resume(&am_private->vcodec);
    m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
  }

  // TeardownPre and TeardownPost (5.B1-9): the DV writes either side of codec_close run as W
  // jobs while this thread waits; the reads go with the writes they guard, so no other W job
  // runs between them. The decoder's own close stays here.
  int dolby_vision_policy = 0;
  bool dv_enabled = false;
  bool fileEngaged = false;
  OUTPUT::COutputWorker::Get().Run(
      OUTPUT::Lane::DECODER, "teardown pre",
      [&]
      {
        dolby_vision_policy = AmlDisplay->aml_get_drmProperty("dv_policy", DRM_MODE_OBJECT_CRTC);
        dv_enabled = AmlDisplay->aml_get_drmProperty("dv_enable", DRM_MODE_OBJECT_CRTC);
        CLog::Log(LOGDEBUG, "CAMLCodec::CloseDecoder");

        // A file's DV engage is released below, once the decoder is closed and the
        // video is off; until then it is held like a disc session's.
        aml_dv_cancel_file_engage_request();
        fileEngaged = aml_dv_file_engaged();

        // disable Dolby Vision VS-Engine for non DV media
        //
        // Skipped while the disc session holds DV engaged. This write is what costs a
        // sink re-lock per segment: dolby_vision_mode = BYPASS arms the bypass branch
        // of amdolby_vision_process_v2_stb(), which a few vsyncs later runs
        // send_hdmi_pkt(..., FORMAT_SDR) and enable_amdv(0) - and enable_amdv(0) is
        // where kernel patch 0005 clears the session VSIF hold and emits the very
        // DOVI->SDR transition patch 0002 exists to swallow. Nothing re-arms the hold
        // afterwards, so one BYPASS write drops DV signalling for the REST of the
        // session: measured 16 "switching signal to SDR" in a single disc session,
        // each a multi-second sink re-lock. On a 5-second menu that is the whole
        // segment.
        //
        // THE ORDERING INVARIANT, learned the hard way: dolby_vision_mode may only be
        // changed while dolby_vision_enable is true. set_amdv_mode() bails out on
        // !dolby_vision_enable, so a mode write against a disabled core is silently
        // dropped. An earlier version of this fix guarded only this write and left the
        // dv_enable=0 below unconditional - so the session ended with the core
        // disabled and the mode still latched at IPT_TUNNEL, the HDMI link still
        // carrying the DV wire format while the GUI painted SDR into it. Both writes
        // are therefore guarded together, and aml_dv_release_disc_engage() performs
        // the whole teardown in order at session end.
        if (dv_enabled && dolby_vision_policy == AMDV_FORCE_OUTPUT_MODE && !aml_dv_disc_engaged() &&
            !fileEngaged)
          AmlDisplay->aml_set_drmProperty("dv_mode", DRM_MODE_OBJECT_CRTC, AMDV_OUTPUT_MODE_BYPASS);
        aml_dv_set_output_mode(DOLBY_VISION_OUTPUT_MODE_BYPASS, DISPLAYSTATE::DV_WRITER_TEARDOWN);
        aml_dv_apply_target_overrides(DOLBY_VISION_OUTPUT_MODE_BYPASS);
        // Clear the VS10-HDR10 OSD graphics peak: amdv_graphic_max is a module param
        // (survives the stream) and a nonzero value overrides the kernel's per-format
        // graphics table for every mode, so a leak here dims/brightens the OSD of all
        // later streams, native DV included. The donor reset it in aml_dv_off().
        aml_dv_set_hdr10_osd_brightness(0);
      },
      0, std::chrono::milliseconds(1000));

  // design 4.3: a disc join keeps the last picture on screen until the next
  // decoder's first frame; the kernel keeps it through the unregister only
  // with blackout_policy 0 (the same keep Reset() uses across a seek)
  const bool keepFrame = aml_keep_frame_take_arm();
  if (keepFrame)
  {
    CSysfsPath("/sys/class/video/blackout_policy", 0);
    CLog::Log(LOGINFO, "CAMLCodec::CloseDecoder - keeping the last picture across the reinit");
  }

  m_dll->codec_close(&am_private->vcodec);
  dumpfile_close(am_private);
  if (m_opened)
  {
    // 5.V3-1 (log only): V3-4 samples the rate once per call
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                         m_diagOpenTime)
                               .count();
    const uint64_t calls = m_diagGetPictureCalls.load(std::memory_order_relaxed);
    CLog::Log(LOGINFO,
              "GEOMDIAG GetPicture calls {} pictures {} over {:.1f} s: {:.1f} calls/s; rate "
              "changes {}",
              calls, m_diagPictures.load(std::memory_order_relaxed), seconds,
              seconds > 0.0 ? static_cast<double>(calls) / seconds : 0.0,
              m_diagRateChanges.load(std::memory_order_relaxed));
    uint64_t samples = 0;
    for (const auto& bin : m_diagRateUs)
      samples += bin.load(std::memory_order_relaxed);
    if (samples > 0)
    {
      // p99 as the upper edge of the bin holding the 99th percentile; 1010 = over 1 ms
      uint64_t seen = 0;
      size_t bin = 0;
      for (; bin < m_diagRateUs.size(); ++bin)
      {
        seen += m_diagRateUs[bin].load(std::memory_order_relaxed);
        if (seen * 100 >= samples * 99)
          break;
      }
      CLog::Log(LOGINFO, "GEOMDIAG rate sample on V us: n {} p99 {} max {}", samples,
                (bin + 1) * 10, m_diagRateMaxUs.load(std::memory_order_relaxed));
    }
  }
  m_opened = false;

  am_packet_release(&am_private->am_pkt);
  am_private->extradata = {};
  free(am_private->hdr_buf.data);
  am_private->hdr_buf.data = NULL;

  if (am_private->vcodec.config)
  {
    free(am_private->vcodec.config);
    am_private->vcodec.config = NULL;
  }

  // return tsync to default so external apps work
  CSysfsPath("/sys/class/tsync/enable", 1);
  OUTPUT::COutputWorker::Get().Run(
      OUTPUT::Lane::DECODER, "teardown post",
      [&]
      {
        // disable Dolby Vision driver
        if (dv_enabled)
        {
          // The transition needs a few display frames before the core powers down.
          //
          // Skipped while a disc session is live: the session latch deliberately
          // holds the DV core engaged across menu<->title segment swaps (that is
          // what stops the sink re-locking on every segment), so the status never
          // reaches 0 there and waiting would only burn the full bound on each swap.
          //
          // Gated on the same predicate as the BYPASS write above too: status only
          // falls to 0 because that write drove the transition, and on the
          // stock_convert && !display_support_dv path OpenDecoder leaves the policy at
          // FOLLOW_SOURCE, so nothing drives it and this would burn the full bound at
          // every close. The ceiling stays upstream's m_decoder_timeout: the kernel
          // needs MAX_TRANSITION_DELAY (5) vsyncs and the test fires on the sixth -
          // 250.3ms at 23.976 - so a 200ms bound could expire before the teardown ran.
          std::chrono::time_point<std::chrono::steady_clock> now(std::chrono::steady_clock::now());
          if (!aml_dv_disc_session() && dolby_vision_policy == AMDV_FORCE_OUTPUT_MODE && !fileEngaged)
          {
            while (AmlDisplay->aml_get_drmProperty("dv_status", DRM_MODE_OBJECT_CRTC) != 0 &&
                   (std::chrono::steady_clock::now() - now) < std::chrono::seconds(m_decoder_timeout))
              usleep(10000); // wait 10ms
          }

          // a kept picture keeps VD1 on (the keeper's toggle mode), so the core
          // stays up and this would burn the whole bound at every join
          while (!keepFrame &&
                 AmlDisplay->aml_get_drmProperty("dv_video_on", DRM_MODE_OBJECT_CRTC) == 1 &&
                 (std::chrono::steady_clock::now() - now) < std::chrono::seconds(m_decoder_timeout))
            usleep(10000); // wait 10ms

          if (aml_dv_file_engaged())
            aml_dv_release_file_engage();

          // Same session guard as the dv_mode write above, plus one of its own:
          // native-DV OpenDecoder never writes dv_policy back, so a per-segment
          // FOLLOW_SOURCE here is never restored and the session would spend the rest
          // of its life under the wrong policy.
          if (dolby_vision_policy == AMDV_FORCE_OUTPUT_MODE && !aml_dv_disc_engaged())
            AmlDisplay->aml_set_drmProperty("dv_policy", DRM_MODE_OBJECT_CRTC, AMDV_FOLLOW_SOURCE);
          else if (dolby_vision_policy != AMDV_FORCE_OUTPUT_MODE)
            AmlDisplay->aml_set_drmProperty("enable_hdr10plus", DRM_MODE_OBJECT_CRTC, 1);

          // stop injecting a custom VSVDB so the desktop/other apps see the real
          // EDID - but NOT while a disc session is live: the clear writes
          // force_vsvdb=0 + a full EDID reload, and the next OpenDecoder re-injects
          // with a second reload - two multi-second sink re-latches per menu<->title
          // transition with the max-lum override enabled (review finding A7). The
          // disc-session release path (aml_dv_set_disc_session(false) at disc
          // close) runs the clear then.
          if (!aml_dv_disc_session())
            aml_dv_clear_vsvdb();
          else
            CLog::Log(LOGDEBUG, "CAMLCodec::CloseDecoder - disc session live: VSVDB injection held");

          // Paired with the dv_mode guard above: disabling the core here while the
          // session still holds the mode at IPT_TUNNEL would strand it there, because
          // every later mode write is dropped against a disabled core. The session
          // release path drops the mode first and then disables, in that order.
          if (!aml_dv_disc_engaged())
            AmlDisplay->aml_set_drmProperty("dv_enable", DRM_MODE_OBJECT_CRTC, 0);
        }
        else if (aml_dv_file_engaged())
          aml_dv_release_file_engage();
      },
      0,
      std::chrono::seconds(
          CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderTimeout) +
          std::chrono::seconds(2));

  // the core stays as it is under a kept picture: the next OpenDecoder sets
  // the layers again (a FEL open resets them in full first), and an unmap
  // here would drop the kept frame's DV path
  if (!keepFrame)
  {
    SetDvDebug(AmlDisplay, "enable_fel 0");
    SetDvDebug(AmlDisplay, "enable_mel 0");
    SetDvDebug(AmlDisplay, "force_unmap");
    ShowMainVideo(false);
  }

  if (am_private->video_format == VFORMAT_H264MVC)
  {
    if (keepFrame)
      aml_keep_3d_video_mode();
    else
      aml_set_3d_video_mode(MODE_3D_DISABLE, false, 3);
  }

  CloseAmlVideo();

  if (keepFrame)
  {
    CSysfsPath("/sys/class/video/blackout_policy", 1);
    aml_set_frame_kept(true);
  }
}

void CAMLCodec::CloseAmlVideo()
{
  PosixFilePtr closing;
  {
    std::lock_guard<std::mutex> lock(m_amlVideoFileMutex);
    closing.swap(m_amlVideoFile);
    m_outstanding.clear();
  }
  closing.reset();

  if (am_private->vcodec.dec_mode == STREAM_TYPE_SINGLE)
  {
    SetVfmMap("default", m_defaultVfmMap);
    std::string().swap(m_defaultVfmMap);
  }
}

void CAMLCodec::Abort()
{
  m_abort = true;
}

void CAMLCodec::Reset()
{
  m_abort = false;
  m_pendingInput.clear();
  m_pendingWritten = 0;
  m_feedHoldoffUntil = {};

  CLog::Log(LOGDEBUG, "CAMLCodec::Reset");

  if (!m_opened)
    return;

  // a flush brings more input; the decoder must not think it has ended
  ClearDecoderEos();
  m_resetAfterEos = false;
  m_endReached = false;

  m_park_last_data_len = -1;
  SetPollDevice(-1);

  // frames decoded before the reset must not be queued into the reset decoder,
  // whose amlvideo FIFO the reset empties
  {
    std::lock_guard<std::mutex> lock(m_amlVideoFileMutex);
    m_sessionGen++;
    m_outstanding.clear();
  }

  // set the system blackout_policy to leave the last frame showing
  int blackout_policy = 0;
  CSysfsPath video_blackout_policy{"/sys/class/video/blackout_policy"};
  if (video_blackout_policy.Exists())
  {
    blackout_policy = video_blackout_policy.Get<int>().value_or(blackout_policy);
    video_blackout_policy.Set(0);
  }

  // restore the speed (some amcodec versions require this)
  if (m_speed != DVD_PLAYSPEED_NORMAL)
  {
    m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
  }
  m_dll->codec_pause(&am_private->vcodec);

  // reset the decoder
  m_dll->codec_reset(&am_private->vcodec);
  m_dll->codec_set_video_delay_limited_ms(&am_private->vcodec, 1000);

  dumpfile_close(am_private);
  dumpfile_open(am_private);

  // re-init our am_pkt
  am_packet_release(&am_private->am_pkt);
  am_packet_init(&am_private->am_pkt);
  am_private->am_pkt.codec = &am_private->vcodec;
  pre_header_feeding(am_private, &am_private->am_pkt);

  // restore the saved system blackout_policy value
  if (video_blackout_policy.Exists())
    video_blackout_policy.Set(blackout_policy);

  // reset some interal vars
  m_cur_pts = DVD_NOPTS_VALUE;
  m_last_pts = DVD_NOPTS_VALUE;
  m_filmAnchor = m_filmLastRaw = m_filmLastOut = DVD_NOPTS_VALUE;
  m_state = 0;
  m_buffer_level_ready = false;
  m_starve_bypass = false;
  m_no_data_since_reset = true;
  m_probe_idle_start = m_probe_last_poll = std::chrono::steady_clock::now();
  // the stall timeout measures this session, as after OpenDecoder: left stale,
  // the first poll after a flush could take the timeout branch (VC_FLUSHED,
  // twice in a row a full reopen) before the new segment has been fed
  m_tp_last_frame = m_probe_idle_start;
  // an idle-input park belongs to the session that was just flushed
  m_park_start = {};
  m_park_reported = false;

  SetSpeed(m_speed);

  SetPollDevice(am_private->vcodec.cntl_handle);
}

bool CAMLCodec::AddData(uint8_t *pData, size_t iSize, double dts, double pts)
{
  if (m_nonBlocking && InputBlocked())
    return false;

  if (m_resetAfterEos)
  {
    m_resetAfterEos = false;
    CLog::Log(LOGDEBUG, "CAMLCodec::AddData - input after end of stream: resetting the decoder");
    Reset();
  }
  if (iSize > 0)
  {
    m_no_data_since_reset = false;
    m_probe_input_seq++;
  }

  int data_len, free_len, size;
  int chunk_size = calc_chunk_size(iSize);
  float new_buffer_level = GetBufferLevel(chunk_size, data_len, free_len, size);
  bool streambuffer(am_private->gcodec.dec_mode == STREAM_TYPE_STREAM);

  if (!m_buffer_level_ready)
  {
    if (m_skipBufferFillGate)
    {
      // Segment-fed dual-stream DV can EOS below any fill threshold, so there
      // is no start gate: dequeue as soon as the stream path's 10% floor is
      // held. At 0 an easily decoded FEL stream is fed one access unit per
      // displayed frame and the EL picture completes after its BL is shown
      // (amdv "not found el"): the EL decoder only finishes a picture once the
      // next access unit is in the buffer. A tail below the floor is covered by
      // drain and the starve probe in GetPicture.
      m_buffer_level_ready = true;
      m_minimum_buffer_level = 10.0f;

      CSysfsPath pre_decode_buf_level{"/sys/module/amvdec_h265/parameters/pre_decode_buf_level"};
      if (pre_decode_buf_level.Exists())
        pre_decode_buf_level.Set(static_cast<uint32_t>(0x1000));
    }
    else
    {
      m_buffer_level_ready = (streambuffer ? (new_buffer_level > 90.0f) : (new_buffer_level > 5.0f));
      m_minimum_buffer_level = (streambuffer ? 10.0f : 5.0f);

      if (streambuffer)
      {
        CSysfsPath pre_decode_buf_level{"/sys/module/amvdec_h265/parameters/pre_decode_buf_level"};
        if (pre_decode_buf_level.Exists())
        {
          if (!m_buffer_level_ready)
            pre_decode_buf_level.Set(static_cast<uint32_t>(size / m_minimum_buffer_level));
          else
            pre_decode_buf_level.Set(static_cast<uint32_t>(0x1000));
        }
      }
    }
  }

  if (!m_opened || !pData || free_len == 0 || new_buffer_level >= 95.0f)
  {
    GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO,
      "CAMLCodec::{}: skip add data dl:{:d} fl:{:d} sz:{:d}({:d}) lv:{:.1f}% dts:{:.3f} pts:{:.3f}", __FUNCTION__,
      data_len,
      free_len,
      static_cast<unsigned int>(iSize),
      chunk_size,
      new_buffer_level,
      dts / DVD_TIME_BASE,
      pts / DVD_TIME_BASE
    );
    return false;
  }

  if (am_private->hdr_buf.size > 0)
  {
    CLog::Log(LOGDEBUG, "CAMLCodec::{}: feed extradata on first frame. extradata size: {:d}", __FUNCTION__,
      am_private->hdr_buf.size);

    am_packet_t *pkt = &am_private->am_pkt;
    pkt->data = pData;
    pkt->data_size = iSize;
    pkt->avpkt.data = pkt->data;
    pkt->avpkt.size = pkt->data_size;

    av_buffer_unref(&pkt->avpkt.buf);
    int ret = av_grow_packet(&(pkt->avpkt), am_private->hdr_buf.size);
    if (ret < 0)
    {
      CLog::Log(LOGDEBUG, "CAMLCodec::{}: ERROR!!! grow_packet for apk failed.!!!", __FUNCTION__);
      return false;
    }

    pkt->data = pkt->avpkt.data;
    pkt->data_size = pkt->avpkt.size;

    memmove(pkt->data + am_private->hdr_buf.size, pkt->data, iSize);
    memcpy(pkt->data, am_private->hdr_buf.data, am_private->hdr_buf.size);

    iSize += am_private->hdr_buf.size;
    am_private->hdr_buf.size = 0;
    free(am_private->hdr_buf.data);
    am_private->hdr_buf.data = NULL;
  }
  else
  {
    am_private->am_pkt.data = pData;
    am_private->am_pkt.data_size = iSize;
  }

  am_private->am_pkt.isvalid    = 1;
  am_private->am_pkt.avduration = 0;
  am_private->am_pkt.partial_write = 0;
  // new AU: its pts has not been checked in yet (see write_av_packet)
  am_private->am_pkt.pts_checkedin = 0;

  // handle pts
  // avpts/avdts are uint64_t and UINT64_0 is the "no timestamp" sentinel, so a
  // NEGATIVE pts must take this branch too: converting it saturates to 0, which
  // reads downstream as a valid timestamp of zero rather than as absent, and
  // that zero gets checked in to the ptsserver. Containers do present negative
  // timestamps (edit lists, a negative first pts).
  if (m_hints.ptsinvalid || pts == DVD_NOPTS_VALUE || pts < 0)
    am_private->am_pkt.avpts = UINT64_0;
  else
  {
    am_private->am_pkt.avpts = pts;
    m_state |= STATE_HASPTS;
  }

  // handle dts
  if (dts == DVD_NOPTS_VALUE || dts < 0)
    am_private->am_pkt.avdts = am_private->am_pkt.avpts;
  else
  {
    am_private->am_pkt.avdts = dts;

    // For VC1 AML decoder uses PTS only on I-Frames
    if (am_private->am_pkt.avpts == UINT64_0 && (((size_t)am_private->gcodec.param) & KEYFRAME_PTS_ONLY))
      am_private->am_pkt.avpts = am_private->am_pkt.avdts;
  }

  // We use this to determine the fill state if no PTS is given
  if (m_cur_pts == DVD_NOPTS_VALUE)
  {
    // No PTS given -> use first DTS for AML ptsserver initialization
    if ((m_state & STATE_HASPTS) == 0)
      am_private->am_pkt.avpts = am_private->am_pkt.avdts;
  }

  // some formats need header/data tweaks.
  // the actual write occurs once in write_av_packet
  // and is controlled by am_pkt.newflag.
  set_header_info(am_private);

  // loop until we write all into codec, am_pkt.isvalid
  // will get set to zero once everything is consumed.
  // PLAYER_SUCCESS means all is ok, not all bytes were written.
  int loop = 0;
  bool write_failed = false;
  if (m_nonBlocking)
  {
    // one attempt; a unit taken in part is kept and finished by later calls
    const int before = am_private->am_pkt.data_size;
    if (write_av_packet(am_private, &am_private->am_pkt) != PLAYER_SUCCESS)
      write_failed = true;
    else if (am_private->am_pkt.isvalid)
    {
      // kept even with nothing in yet: its pts is checked in, and a re-sent
      // unit would check it in again
      const size_t written = static_cast<size_t>(before - am_private->am_pkt.data_size);
      m_pendingInput.assign(am_private->am_pkt.data,
                            am_private->am_pkt.data + am_private->am_pkt.data_size);
      m_pendingWritten = written;
      m_pendingSince = std::chrono::steady_clock::now();
      am_private->am_pkt.data = m_pendingInput.data();
      am_private->am_pkt.avpkt.data = am_private->am_pkt.data;
      am_private->am_pkt.avpkt.size = am_private->am_pkt.data_size;
    }
    loop = 1;
  }
  while (!m_nonBlocking && am_private->am_pkt.isvalid && loop < 100)
  {
    // The packet is about to be discarded by the flush that set this, so stop
    // retrying. Not a write failure: no recovery is owed.
    if (m_abort)
    {
      CLog::Log(LOGDEBUG, LOGVIDEO, "CAMLCodec::{}: write loop aborted by flush", __FUNCTION__);
      return false;
    }

    // abort on any errors.
    if (write_av_packet(am_private, &am_private->am_pkt) != PLAYER_SUCCESS)
    {
      write_failed = true;
      break;
    }

    if (am_private->am_pkt.isvalid)
      CLog::Log(LOGDEBUG, "CAMLCodec::{} Decode: write_av_packet looping", __FUNCTION__);
    loop++;
  }
  if (loop == 100)
  {
    // Decoder got stuck; Reset
    Reset();
    return false;
  }

  // false means "retry this packet" (CVideoPlayerVideo sends it back), so a
  // persistent failure has to be bounded or the video thread spins on it: reset
  // the decoder every 250ms, and give the packet up after 2s.
  if (write_failed)
  {
    // A hard error AFTER the codec accepted part of this access unit leaves it
    // holding a fragment. Returning false here would resubmit the whole unit -
    // AddData rebuilds it from pData/iSize - splicing the accepted bytes in
    // twice, which the parser sees as corruption while the retry logs as a
    // success. Only a reset clears the fragment, so do that and give the unit
    // up: one lost access unit, self-limiting, instead of a duplicated one that
    // corrupts what follows. A failure that accepted NOTHING is untouched and
    // still takes the bounded retry below.
    if (am_private->am_pkt.partial_write > 0)
    {
      CLog::Log(LOGWARNING,
                "CAMLCodec::{}: codec write failed after accepting {} of {} bytes - resetting and "
                "dropping the access unit rather than re-sending it whole",
                __FUNCTION__, am_private->am_pkt.partial_write, iSize);
      am_private->am_pkt.partial_write = 0;
      am_private->am_pkt.isvalid = 0;
      am_private->am_pkt.data_size = 0;
      m_wrFailActive = false;
      Reset();
      return true;
    }

    const auto now = std::chrono::steady_clock::now();
    if (!m_wrFailActive)
    {
      m_wrFailActive = true;
      m_tpWrFailStart = now;
      m_tpWrFailLastReset = now;
      m_tpWrFailLastWarn = now;
    }
    else if (now - m_tpWrFailStart > std::chrono::milliseconds(2000))
    {
      CLog::Log(LOGERROR,
                "CAMLCodec::{}: codec write still failing after {}ms - dropping packet pts:{:.3f}",
                __FUNCTION__,
                std::chrono::duration_cast<std::chrono::milliseconds>(now - m_tpWrFailStart)
                    .count(),
                pts / DVD_TIME_BASE);
      m_wrFailActive = false;
      return true;
    }
    else if (now - m_tpWrFailLastReset > std::chrono::milliseconds(250))
    {
      if (now - m_tpWrFailLastWarn > std::chrono::milliseconds(1000))
      {
        m_tpWrFailLastWarn = now;
        CLog::Log(LOGWARNING, "CAMLCodec::{}: codec write failing for {}ms - resetting decoder",
                  __FUNCTION__,
                  std::chrono::duration_cast<std::chrono::milliseconds>(now - m_tpWrFailStart)
                      .count());
      }
      Reset();
      m_tpWrFailLastReset = std::chrono::steady_clock::now();
    }

    if (!m_nonBlocking)
      usleep(RW_WAIT_TIME);
    return false;
  }
  m_wrFailActive = false;
  if (iSize > 50000)
  {
    // wait 2ms to process larger packets
    if (m_nonBlocking)
      m_feedHoldoffUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
    else
      usleep(2000);
  }

  if (iSize > 0)
    GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO,
      "CAMLCodec::{}: dl:{:d} fl:{:d} sz:{:d}({:d}) lv:{:.1f}% dts:{:.3f} pts:{:.3f}", __FUNCTION__,
      data_len + chunk_size,
      free_len - chunk_size,
      static_cast<unsigned int>(iSize),
      chunk_size,
      new_buffer_level,
      dts / DVD_TIME_BASE,
      pts / DVD_TIME_BASE
    );
  return true;
}

int CAMLCodec::AddHDR10PData(uint8_t *pData, size_t iSize)
{
  am_private->vcodec.hdr10p_data.pointer = pData;
  am_private->vcodec.hdr10p_data.len = iSize;
  return m_dll->codec_checkin_hdr10p_data(&am_private->vcodec);
}

int CAMLCodec::m_pollDevice;

int CAMLCodec::PollFrame()
{
  std::lock_guard<std::mutex> lock(pollSyncMutex);
  if (m_pollDevice < 0)
    return 0;

  struct pollfd codec_poll_fd[1];
  std::chrono::time_point<std::chrono::steady_clock> now(std::chrono::steady_clock::now());

  codec_poll_fd[0].fd = m_pollDevice;
  codec_poll_fd[0].events = POLLOUT;

  poll(codec_poll_fd, 1, 50);
  aml_note_poll_return();
  g_aml_sync_event.Set();
  int elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - now).count();
  CLog::Log(LOGDEBUG, LOGAVTIMING, "CAMLCodec::PollFrame elapsed:{:.3f}ms", elapsed / 1000.0);
  return 1;
}

void CAMLCodec::SetPollDevice(int dev)
{
  std::lock_guard<std::mutex> lock(pollSyncMutex);
  m_pollDevice = dev;
}

int CAMLCodec::ReleaseFrame(const uint32_t index, bool drop, uint32_t sessionGen, bool* shown)
{
  int ret;
  if (shown)
    *shown = false;
  v4l2_buffer vbuf = v4l2_buffer();
  vbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  vbuf.index = index;

  // held across the generation check and the QBUF, so a concurrent reset or
  // reopen cannot slip in between them
  std::lock_guard<std::mutex> lock(m_amlVideoFileMutex);
  const PosixFilePtr& amlVideoFile = m_amlVideoFile;

  // runs on the render thread; the generation check refuses to QBUF a buffer
  // decoded in a PREVIOUS session into the new v4l session (a stale on-screen
  // frame released after a VC_REOPEN - review finding F7)
  if (!amlVideoFile)
    return 0;
  if (sessionGen != UINT32_MAX && sessionGen != m_sessionGen.load())
  {
    CLog::Log(LOGDEBUG, LOGVIDEO,
              "CAMLCodec::ReleaseFrame idx:{:d} - stale buffer from session {} "
              "(current {}), dropping", index, sessionGen, m_sessionGen.load());
    return 0;
  }

  // GT-D15: on C's thread per frame, through the route's log queue (no I/O on C)
  GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO, "CAMLCodec::ReleaseFrame idx:{:d}, drop:{:d}", index,
                        static_cast<int>(drop));

  if (!m_releaseInOrder)
  {
    if (drop)
      vbuf.flags |= V4L2_BUF_FLAG_DONE;
    if ((ret = amlVideoFile->IOControl(VIDIOC_QBUF, &vbuf)) < 0)
      CLog::Log(LOGERROR, "CAMLCodec::ReleaseFrame - VIDIOC_QBUF failed: {}", strerror(errno));
    else if (shown)
      *shown = !drop;
    return ret;
  }

  // amlvideo keeps the frames Kodi dequeued in one FIFO, and a QBUF pops it
  // from the head up to the queued index, giving every frame it pops that
  // QBUF's show or drop; an index no longer in it empties the FIFO. Frames
  // come back out of order (a frame the presenter skips is discarded after the
  // frame shown in its place), and that drop then emptied the FIFO: the frames
  // decoded ahead were lost and every later frame was shown under the label of
  // one up to 14 frames earlier, the picture that far ahead of the sound
  // (design 15.36). So frames go back strictly in FIFO order: a shown frame
  // first drops the older frames still out (they can no longer be shown), and
  // a dropped frame waits until the frames ahead of it are back.

  // the decoder can reset the FIFO itself (vmpeg12/vvc1 error recovery send
  // PROVIDER_RESET); it holds exactly the frames dequeued and not queued back,
  // the newest ones, so fewer than Kodi's list means the oldest are gone, and
  // queueing one of those back would empty it again
  int level = -1;
  if (amlVideoFile->IOControl(AMLVIDEO_IOC_GET_VFQ, &level) == 0 && level >= 0 &&
      static_cast<size_t>(level) < m_outstanding.size())
  {
    CLog::Log(LOGINFO, "CAMLCodec::ReleaseFrame - amlvideo holds {} frames, Kodi {}: resynced",
              level, m_outstanding.size());
    m_outstanding.erase(m_outstanding.begin(),
                        m_outstanding.end() - static_cast<std::ptrdiff_t>(level));
  }

  auto it = std::find_if(m_outstanding.begin(), m_outstanding.end(),
                         [index](const OutstandingFrame& f) { return f.index == index; });
  if (it == m_outstanding.end())
  {
    // already dropped by a later frame's show
    CLog::Log(LOGDEBUG, LOGVIDEO, "CAMLCodec::ReleaseFrame idx:{:d} - already queued back", index);
    return 0;
  }

  ret = 0;
  if (drop)
    it->dropped = true;
  else
  {
    for (auto older = m_outstanding.begin(); older != it; ++older)
    {
      if (!older->dropped)
        CLog::Log(LOGDEBUG, LOGVIDEO,
                  "CAMLCodec::ReleaseFrame idx:{:d} - dropped, idx:{:d} shown after it",
                  older->index, index);
      QueueBack(amlVideoFile, older->index, true);
    }
    m_outstanding.erase(m_outstanding.begin(), it);
    ret = QueueBack(amlVideoFile, index, false);
    if (shown)
      *shown = ret >= 0;
    m_outstanding.pop_front();
  }
  while (!m_outstanding.empty() && m_outstanding.front().dropped)
  {
    QueueBack(amlVideoFile, m_outstanding.front().index, true);
    m_outstanding.pop_front();
  }
  return ret;
}

int CAMLCodec::QueueBack(const PosixFilePtr& amlVideoFile, uint32_t index, bool drop)
{
  v4l2_buffer vbuf = v4l2_buffer();
  vbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  vbuf.index = index;
  if (drop)
    vbuf.flags |= V4L2_BUF_FLAG_DONE;
  const int ret = amlVideoFile->IOControl(VIDIOC_QBUF, &vbuf);
  if (ret < 0)
    CLog::Log(LOGERROR, "CAMLCodec::ReleaseFrame - VIDIOC_QBUF idx:{:d} failed: {}", index,
              strerror(errno));
  return ret;
}

float CAMLCodec::GetBufferLevel(int new_chunk, int &data_len, int &free_len, int &size)
{
  struct buf_status bs;
  float level = 0.0f;
  m_dll->codec_get_vbuf_state(&am_private->vcodec, &bs);

  data_len = bs.data_len;
  free_len = bs.free_len;
  size = bs.size;

  if (bs.free_len > 0)
  {
    if (bs.size)
      level = (float)((100.0f / (float)bs.size) * (bs.data_len + new_chunk));
  }
  else
    level = 100.0f;

  return level;
}

int CAMLCodec::DequeueBuffer()
{
  v4l2_buffer vbuf = v4l2_buffer();
  vbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

  PosixFilePtr amlVideoFile;
  {
    std::lock_guard<std::mutex> lock(m_amlVideoFileMutex);
    amlVideoFile = m_amlVideoFile;
  }

  if (!amlVideoFile)
    return -EBADF;

  int ret = (amlVideoFile->IOControl(VIDIOC_DQBUF, &vbuf) < 0) ? errno : 0;

  if (ret == 0)
  {
    m_last_pts = m_cur_pts;

    m_cur_pts =  static_cast<uint64_t>(static_cast<uint32_t>(vbuf.timestamp.tv_sec)) << 32;
    m_cur_pts += static_cast<uint32_t>(vbuf.timestamp.tv_usec);

    // The pictures keep their 3:2 field times (50 and 33 ms apart); a 23.976
    // display needs them 41.7 ms apart. Snap to the grid through the first
    // picture, re-anchored on a jump.
    if (m_softTelecine)
    {
      constexpr double FRAME = DVD_TIME_BASE * 1001.0 / 24000;
      const double raw = static_cast<double>(m_cur_pts);
      if (m_filmAnchor == DVD_NOPTS_VALUE || raw < m_filmLastRaw ||
          raw - m_filmLastRaw > DVD_TIME_BASE)
        m_filmAnchor = raw;
      double out = m_filmAnchor + std::round((raw - m_filmAnchor) / FRAME) * FRAME;
      if (m_filmLastOut != DVD_NOPTS_VALUE && out <= m_filmLastOut && raw > m_filmLastRaw)
        out = m_filmAnchor = raw;
      m_filmLastRaw = raw;
      m_filmLastOut = out;
      m_cur_pts = static_cast<uint64_t>(std::llround(out));
    }

    GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGAVTIMING, "CAMLCodec::DequeueBuffer: pts:{:.3f} idx:{:d}",
  			static_cast<double>(m_cur_pts) /  DVD_TIME_BASE, vbuf.index);

    m_bufferIndex = vbuf.index;
    if (m_releaseInOrder)
    {
      std::lock_guard<std::mutex> lock(m_amlVideoFileMutex);
      if (amlVideoFile == m_amlVideoFile)
        m_outstanding.push_back({vbuf.index, false});
    }
  }
  else if (ret != EAGAIN)
  {
    CLog::Log(LOGERROR, "CAMLCodec::DequeueBuffer - VIDIOC_DQBUF failed: {}", strerror(ret));
  }

  return ret;
}

CDVDVideoCodec::VCReturn CAMLCodec::GetPicture(VideoPicture *pVideoPicture)
{
  int ret = EAGAIN;
  int data_len, free_len, size;
  float buffer_level = GetBufferLevel(0, data_len, free_len, size);
  std::chrono::milliseconds elapsed_since_last_frame(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
    - m_tp_last_frame).count());
  bool streambuffer(am_private->gcodec.dec_mode == STREAM_TYPE_STREAM);
  // progress term for the parked stall clock below: a CHANGING data_len with
  // no frames out means the decoder is consuming input without producing
  // output (the eaten-GOP wedge class) - that must keep the stall timeout
  // running; only a STABLE small buffer is idle input (review finding A4)
  const int prev_data_len = m_park_last_data_len;
  m_park_last_data_len = data_len;
  // a drain's input settles over time, not between two back-to-back polls, and
  // only while it is being polled: a gap (the output held by a paused clock)
  // says nothing about the tail
  if (m_drain)
  {
    const auto now = std::chrono::steady_clock::now();
    if (data_len != prev_data_len || now - m_drainLastPoll > std::chrono::milliseconds(100))
      m_drainInputMoved = now;
    m_drainLastPoll = now;
  }
  // an ending stream starved at its tail - input stopped moving and less than
  // a fetch quantum's worth left (a stall with the output held keeps far more
  // queued): the parser holds the last access units
  // (after 300 ms, whatever is left: a tail whose last access unit is larger
  // than that, e.g. a FEL unit, is starved too)
  if (m_drainEos && m_drain && !m_drainPadded && !(m_drainInputEnd && !streambuffer))
  {
    const auto still = std::chrono::steady_clock::now() - m_drainInputMoved;
    if ((data_len < 65536 && still >= std::chrono::milliseconds(100)) ||
        still >= std::chrono::milliseconds(300))
    {
      CLog::Log(LOGDEBUG, "CAMLCodec::GetPicture - drain starved with {} bytes left", data_len);
      WriteDrainPadding();
      SignalDecoderEos();
    }
  }
  // frame mode: every access unit is complete, so the end is told at once
  const bool frameEnd = m_drain && m_drainInputEnd && !streambuffer;
  // (not to a decoder a seek has just reset: its next input would reset it again)
  if (frameEnd && !m_decoderEos && !m_no_data_since_reset)
  {
    SignalDecoderEos();
    m_drainInputMoved = std::chrono::steady_clock::now();
  }
  const bool drainInputSettled =
      m_drain && std::chrono::steady_clock::now() - m_drainInputMoved >=
                     std::chrono::milliseconds(frameEnd ? 200 : 500);

  // Ceiling below which a stable, non-advancing buffer counts as idle input
  // rather than a decoder stall. A padded FEL access unit is intentionally
  // larger than the 16K parser quantum this is derived from, so admit one
  // pad's worth on top: otherwise a still the padding fails to un-wedge stops
  // matching the idle branch and falls through to the flush - exactly the
  // outcome the park exists to prevent. Costs nothing when padding is off.
  const int idleInputLimit =
      m_drain ? 65536
              : (16384 + (m_felIdrPadding
                              ? static_cast<int>(CBitstreamConverter::DV_FEL_IDR_FILLER_PAYLOAD)
                              : 0));

  if (!m_opened)
    return CDVDVideoCodec::VC_ERROR;
  m_diagGetPictureCalls.fetch_add(1, std::memory_order_relaxed);
  // 5.V3-4 (Q10): the rate sampled before its readers here (frame_ms, the poll gap, the
  // duration, GetNextPoll)
  if (m_decoderSideOnV)
  {
    const auto t0 = std::chrono::steady_clock::now();
    ApplyDecoderRate();
    const uint32_t us = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    m_diagRateUs[std::min<uint32_t>(us / 10, 100)].fetch_add(1, std::memory_order_relaxed);
    if (us > m_diagRateMaxUs.load(std::memory_order_relaxed))
      m_diagRateMaxUs.store(us, std::memory_order_relaxed);
  }

  // While draining, always attempt the dequeue - drain means no further
  // input is coming, so the fill gates are moot and anything the hardware
  // has decoded must be presented. A short HDMV still segment (S&M
  // benchmark test pattern: one ~33K GOP) never crosses the 5% AddData
  // fill threshold, so m_buffer_level_ready stays false forever (it is
  // only evaluated in AddData and stills deliver no further packets) and
  // the data-based buffer_level never clears the minimum - the decoded
  // pattern would be stranded in the v4l queue (black plane under the IG
  // overlay). The fd is O_NONBLOCK: with nothing decoded the DQBUF fails
  // with EAGAIN and the EOF/stall handling below - including the parked
  // stall clock for the can't-decode still tail - proceeds exactly as
  // before.
  const bool level_gate_open =
      (m_buffer_level_ready && buffer_level > m_minimum_buffer_level) || m_drain;
  m_lastGateOpen = level_gate_open;

  // A segment can decode a picture without ever crossing the fill threshold and
  // without draining - a short single-stream clip, a menu segment, or the tail
  // of a dual-stream segment below the 10% floor. The gate then never opens, so
  // the picture is never dequeued and sits in the v4l queue while the plane
  // stays black. Probe below the gate once input has STOPPED - the decoder has
  // been fed and nothing new has arrived for a few frame periods - and once it
  // pays off keep dequeuing at the normal pace (the latch) until input resumes.
  // New input releases the latch: the floor is for a stream that is flowing,
  // and a stream that is flowing again gets it back.
  const int frame_ms = std::max(
      1, static_cast<int>((am_private->video_rate * 1000 + UNIT_FREQ - 1) / UNIT_FREQ));
  // Dual-stream DV waits as long as the player's own Stillframe squeeze (ten
  // frame periods): a shorter probe let an input hiccup (WiFi) dequeue a BL
  // before the next access unit had arrived, i.e. before its EL could
  // complete - the miss the 10% floor exists to prevent.
  // Before the session has started (the stream-mode 90% START fill not yet
  // reached) a probe that pays off also ends that start cushion for good - see
  // the promotion below - so there it waits for a full second without input:
  // a still or a short segment has stopped for good by then, while a WiFi/NAS
  // read gap while the fill builds usually has not.
  auto starve_probe_delay =
      std::max(std::chrono::milliseconds(100),
               std::chrono::milliseconds(frame_ms * (m_skipBufferFillGate ? 10 : 4)));
  // (Stream mode only: that is where the 90% start gate exists. Frame-mode
  // menu stills keep the short probe.)
  if (!m_buffer_level_ready && streambuffer)
  {
    // ...but never past the stall timeout: that clock runs from the last
    // picture (or the Reset), not from the last input, so input that stops
    // late in a slow fill would otherwise meet the flush below first. The
    // extension shrinks to what is left of decodertimeout, less 100 ms.
    const auto untilStallFlush = std::chrono::seconds(m_decoder_timeout) -
                                 elapsed_since_last_frame - std::chrono::milliseconds(100);
    starve_probe_delay = std::max(
        starve_probe_delay,
        std::min(std::chrono::milliseconds(1000),
                 std::chrono::duration_cast<std::chrono::milliseconds>(untilStallFlush)));
  }
  // The clock is wall time since the gate was last open or input last arrived -
  // not the time since the last picture, and not reset by gaps between polls:
  // once input stops, the video thread polls only every ten frame periods, so
  // any per-poll rule never fires. Input still arriving means the floor is
  // being reached (a start fills 1.5 MB in a few hundred ms and must not be
  // taken for a short segment). A probe during a pause, a display reset or
  // WAITSYNC (never fed) costs one picture below the floor and nothing more,
  // because the next input releases the latch. The idle-input park refreshes
  // m_tp_last_frame on every call, so the probe cannot share that clock.
  const auto probe_now = std::chrono::steady_clock::now();
  // Polling that stopped altogether (a pause, a display-reset pause - neither
  // is a starved stream) restarts the clock too. The bound sits well above the
  // player's slowest regular poll (ten frame periods, when input has stopped),
  // so a genuinely idle stream still reaches the probe; measured on-box, a
  // probe fired at every resume cost the first frame its EL.
  const auto poll_gap_limit =
      std::max(std::chrono::milliseconds(1000), std::chrono::milliseconds(frame_ms * 15));
  if (probe_now - m_probe_last_poll > poll_gap_limit)
    m_probe_idle_start = probe_now;
  m_probe_last_poll = probe_now;
  if (m_probe_input_seq != m_probe_seen_seq)
  {
    m_probe_seen_seq = m_probe_input_seq;
    m_probe_idle_start = probe_now;
    if (m_starve_bypass)
    {
      m_starve_bypass = false;
      CLog::Log(LOGDEBUG, LOGVIDEO,
                "CAMLCodec::GetPicture: input resumed, fill gate back in force [lvl:{:.1f}%]",
                buffer_level);
    }
  }
  if (level_gate_open)
  {
    m_probe_idle_start = probe_now;
    m_starve_bypass = false;
  }
  const auto probe_idle =
      std::chrono::duration_cast<std::chrono::milliseconds>(probe_now - m_probe_idle_start);
  const bool starve_probe = !level_gate_open && !m_no_data_since_reset &&
                            (m_starve_bypass || probe_idle > starve_probe_delay);

  if ((level_gate_open || starve_probe) && (ret = DequeueBuffer()) == 0)
  {
    if (starve_probe && !m_starve_bypass)
    {
      m_starve_bypass = true;
      // The session has started now, exactly as if the fill had been reached:
      // when new input releases the latch, the stream must fall back to the
      // running floor, not to the 90% START gate (stream mode without the
      // dual-stream skip), which would freeze video for seconds while audio
      // plays on.
      if (!m_buffer_level_ready)
      {
        m_buffer_level_ready = true;
        if (streambuffer)
        {
          CSysfsPath pre_decode_buf_level{
              "/sys/module/amvdec_h265/parameters/pre_decode_buf_level"};
          if (pre_decode_buf_level.Exists())
            pre_decode_buf_level.Set(static_cast<uint32_t>(0x1000));
        }
      }
      CLog::Log(LOGDEBUG, LOGVIDEO,
                "CAMLCodec::GetPicture: starve probe dequeued a picture below the fill gate "
                "[sbuf:{} lvl:{:.1f}% min:{:.1f}% idle:{}ms since_frame:{}ms delay:{}ms]",
                streambuffer, buffer_level, m_minimum_buffer_level, probe_idle.count(),
                elapsed_since_last_frame.count(), static_cast<int>(starve_probe_delay.count()));
    }

    pVideoPicture->iFlags = 0;
    m_diagPictures.fetch_add(1, std::memory_order_relaxed);

    m_minimum_buffer_level = (streambuffer ? m_minimum_buffer_level : 0.0f);

    m_tp_last_frame = std::chrono::steady_clock::now();
    BDSTAGE::PictureEmitted();

    if (m_last_pts == DVD_NOPTS_VALUE)
      pVideoPicture->iDuration = static_cast<double>(am_private->video_rate) * DVD_TIME_BASE / UNIT_FREQ;
    else
    {
      int64_t delta = static_cast<int64_t>(m_cur_pts - m_last_pts);
      pVideoPicture->iDuration = (delta > 0)
        ? static_cast<double>(delta)
        : static_cast<double>(am_private->video_rate) * DVD_TIME_BASE / UNIT_FREQ;
    }

    pVideoPicture->dts = DVD_NOPTS_VALUE;
    pVideoPicture->pts = static_cast<double>(m_cur_pts);

    GRAPHICSTICK::GTLogFC(LOGDEBUG, LOGVIDEO, "CAMLCodec::GetPicture: index: {:d}, pts: {:.3f}, dur:{:.3f}ms elf:{:d}ms",
      m_bufferIndex, pVideoPicture->pts / DVD_TIME_BASE, pVideoPicture->iDuration / 1000, elapsed_since_last_frame.count());

    if (m_park_reported)
      CLog::Log(LOGINFO, "CAMLCodec::GetPicture: idle input ended after {}ms - decoding again",
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - m_park_start)
                    .count());
    m_park_start = {};
    m_park_reported = false;

    pVideoPicture->stereoMode = m_hints.stereo_mode;
    if (pVideoPicture->stereoMode == "block_lr" && m_processInfo.GetVideoSettings().m_StereoInvert)
      pVideoPicture->stereoMode = "block_rl";
    else if (pVideoPicture->stereoMode == "block_rl" && m_processInfo.GetVideoSettings().m_StereoInvert)
      pVideoPicture->stereoMode = "block_lr";

    return CDVDVideoCodec::VC_PICTURE;
  }
  // no m_buffer_level_ready term: the drain-dequeue above already ignores
  // the fill gates, so a short segment that never crossed the AddData fill
  // threshold must still complete its drain via the VC_EOF contract
  // (PLAYER_STARTED for SYNC_STARTING waits on it - review finding F6).
  // But only once this session has been fed: m_drain is the player's control
  // flag and survives a flush, so a still that latched DRAIN and was then
  // flushed would otherwise report end of stream on every poll before the
  // new segment's first packet - and in SYNC_STARTING each VC_EOF is a
  // PLAYER_STARTED with no picture, which lets the start sync anchor on audio
  // alone. Upstream got the same effect from m_buffer_level_ready, which a
  // Reset clears.
  // At the end of a file the reordered pictures follow the last input.
  else if (m_drain && data_len == 0 && !m_no_data_since_reset &&
           (!frameEnd || m_endReached || drainInputSettled))
  {
    m_endReached = frameEnd;
    return CDVDVideoCodec::VC_EOF;
  }
  // The tail of a stream that is ending is still being decoded (padded or
  // not). The drain loop polls back to back and ends on the first idle
  // report, which would close the decoder before the tail comes out; stay
  // busy until the input settles. A stillframe drain (not the end of the
  // stream) keeps its immediate park below.
  else if (m_drainEos && m_drain && ret == EAGAIN &&
           elapsed_since_last_frame <= std::chrono::seconds(m_decoder_timeout) &&
           !drainInputSettled)
  {
    // a stream worker polls again at GetNextPoll (2 ms in a drain)
    if (!m_nonBlocking)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return CDVDVideoCodec::VC_NONE;
  }
  else if (ret == EAGAIN &&
           (m_speed == DVD_PLAYSPEED_PAUSE ||
            (data_len < idleInputLimit && data_len == prev_data_len)))
  {
    // Idle input, not a decoder stall - park the stall clock instead of
    // letting the timeout below flush a healthy session (the flush discards
    // the held frame and wedges Dolby Vision dual-layer decode outright).
    // Two shapes, both hit ~5s into every BD-J still (Avatar: Fire and Ash):
    // - no drain: the demuxer stopped delivering (still / stream gap) and
    //   the buffer holds less than one parser fetch quantum (vh265
    //   need_size is 16K) - nothing to decode from.
    // - drain: the "Stillframe detected" block itself latches
    //   DVD_CODEC_CTRL_DRAIN (CVideoPlayerVideo::Process; on a hardware
    //   decoder its squeeze loop breaks after one pass) and only a next
    //   packet clears it, which a still never delivers - while the
    //   segment tail (~30K observed) sits below the parser's fetch
    //   threshold and can never decode. The still exits via
    //   BD_EVENT_STILL -> codec change, not via this drain completing; a
    //   genuinely finished drain still returns VC_EOF above.
    // Both wedge shapes stay detected: a full buffer of queued unconsumed
    // data (VC-1/MVC starve class) exceeds the size threshold, and a
    // consume-without-output wedge (eaten-GOP class) keeps data_len
    // CHANGING call-to-call, failing the prev_data_len equality - either
    // way this branch declines them, and the VC_NONE branch below now hands the
    // full-buffer class to m_decoder_timeout rather than holding it forever.
    // Parking is normal and usually brief. One that outlasts a second is worth
    // a line: from outside this function it is indistinguishable from a freeze,
    // and the whole point of the branch is that the stall clock stops running.
    const auto parkNow = std::chrono::steady_clock::now();
    if (m_park_start.time_since_epoch().count() == 0)
      m_park_start = parkNow;
    else if (!m_park_reported && (parkNow - m_park_start) > std::chrono::seconds(1))
    {
      m_park_reported = true;
      CLog::Log(LOGWARNING,
                "CAMLCodec::GetPicture: idle input for {}ms - decoder has nothing to decode from "
                "[data_len:{} limit:{} lvl:{:.1f}% ready:{} drain:{} speed:{}]. Not a decoder "
                "stall; the stall clock is parked while this holds.",
                std::chrono::duration_cast<std::chrono::milliseconds>(parkNow - m_park_start)
                    .count(),
                data_len, idleInputLimit, buffer_level, m_buffer_level_ready, m_drain, m_speed);
    }

    m_tp_last_frame = std::chrono::steady_clock::now();
    return CDVDVideoCodec::VC_BUFFER;
  }
  // Ordered AFTER the idle-input park on purpose. VC_NONE is "nothing to report,
  // poll me again", and CVideoPlayerVideo::ProcessDecoderOutput has no branch for
  // it, so it falls through to that function's trailing `return true` - which the
  // Process() loop reads as progress and answers with `onlyPrioMsgs = true;
  // continue`, skipping the still pump that re-outputs the held picture. That pump
  // is the ONLY caller of ProcessOverlays, so a BD-J menu stops compositing: the
  // highlight never moves however many keys the viewer presses, and the loop spins
  // on a 1ms priority-only wait with nothing in the log. An idle still satisfies
  // both this condition and the park above (drain latched by the "Stillframe
  // detected" block, tail below one parser fetch quantum), so the park has to win.
  // ...but VC_NONE must not be unconditional. This branch is exactly the wedge
  // shape - the decoder HAS input (a full buffer, or a drain with a ready one)
  // and is producing nothing - and it returns before the timeout test below, so
  // m_tp_last_frame kept running while nothing ever read it. The VC-1/MVC
  // starve class therefore had no safety net at all: it sat here forever. Hand
  // it to the flush once decodertimeout expires, the same bound every other
  // path in this function uses. Paused is exempt unconditionally: there the
  // decoder is meant to produce nothing, and a flush would discard the held
  // frame (which wedges Dolby Vision dual-layer decode outright).
  // A latched drain with input the decoder is not consuming holds
  // nothing it can report. VC_NONE here reads as progress to the video thread,
  // which then only takes priority messages - so the stream's own VIDEO_DRAIN
  // (priority 0), the one that would end the stream, is never read. Report
  // idle instead, inside the decoder timeout, once the input has stood still
  // long enough that no picture is on its way.
  else if (drainInputSettled && ret == EAGAIN &&
           m_speed != DVD_PLAYSPEED_PAUSE &&
           elapsed_since_last_frame <= std::chrono::seconds(m_decoder_timeout))
    return CDVDVideoCodec::VC_BUFFER;
  else if (((m_drain && m_buffer_level_ready) ||
            (buffer_level > (streambuffer ? 100.0f : 10.0f))) &&
           (m_speed == DVD_PLAYSPEED_PAUSE ||
            elapsed_since_last_frame <= std::chrono::seconds(m_decoder_timeout)))
  {
    // a drain polls back to back: do not spin on the ioctl
    if (m_drain && !m_nonBlocking)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return CDVDVideoCodec::VC_NONE;
  }
  else if (ret == EAGAIN && elapsed_since_last_frame > std::chrono::seconds(m_decoder_timeout) &&
           StarvationDefersTimeout())
  {
    // ISS27-D2: a starvation is not a decoder hang. The decoder has nothing new to decode while
    // P's read is blocked (an HEVC tail below the parser's fetch quantum still reads as data),
    // and the flush's reset and replay re-showed an old frame during the freeze (D2 probe v4).
    // The stall clock is parked; with data flowing again the timeout is armed as before
    m_tp_last_frame = std::chrono::steady_clock::now();
    return CDVDVideoCodec::VC_BUFFER;
  }
  else if (ret != EAGAIN || elapsed_since_last_frame > std::chrono::seconds(m_decoder_timeout))
  {
    CLog::Log(LOGERROR,
              "CAMLCodec::GetPicture: time elapsed since last frame: {:d}ms ({:d}:{}) "
              "[data_len:{} free:{} lvl:{:.1f} min_lvl:{:.1f} ready:{} drain:{} speed:{} sbuf:{}]",
              elapsed_since_last_frame.count(), ret, strerror(ret), data_len, free_len,
              buffer_level, m_minimum_buffer_level, m_buffer_level_ready, m_drain, m_speed,
              streambuffer);
    m_tp_last_frame = std::chrono::steady_clock::now();
    return CDVDVideoCodec::VC_FLUSHED;
  }

  return CDVDVideoCodec::VC_BUFFER;
}

bool CAMLCodec::StarvationDefersTimeout()
{
  // validated hardware with the shadow on (the starvation freeze's gate): elsewhere today's
  if (!aml_presentation_validated() || !PRESENTATION::ShadowActive().load())
    return false;
  const PRESENTATION::SPlayerReads& reads = PRESENTATION::PlayerReads();
  // the freeze's own gates (starve_off, the input's eligibility): elsewhere the timeout stands
  if (!reads.freezeOn.load(std::memory_order_relaxed) ||
      !reads.stallEligible.load(std::memory_order_relaxed))
    return false;
  const int64_t readStart = reads.readStartNs.load(std::memory_order_acquire);
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  // a stalled read (a normal one lasts milliseconds; on a disc or navigable input a disc I/O
  // call that old, as a still or a navigator wait has none), or the starvation's held picture
  bool stalledRead = readStart && now - readStart >= 300000000;
  if (stalledRead && !reads.plainInput.load(std::memory_order_relaxed))
  {
    const int64_t ioStart = reads.ioStartNs.load(std::memory_order_acquire);
    stalledRead = ioStart && now - ioStart >= 300000000;
  }
  if (!stalledRead && !reads.pictureHeldNow.load(std::memory_order_acquire))
    return false;
  if (readStart != m_stallDeferredRead)
  {
    m_stallDeferredRead = readStart;
    CLog::Log(LOGINFO, "AML stall timeout deferred: read in progress {} ms{}",
              readStart ? (now - readStart) / 1000000 : -1,
              reads.pictureHeldNow.load(std::memory_order_relaxed) ? " (the picture held)" : "");
  }
  return true;
}

void CAMLCodec::SetNonBlocking(bool on)
{
  m_nonBlocking = on;
  if (am_private)
    am_private->nonblocking = on;
}

bool CAMLCodec::ServiceInput()
{
  if (m_pendingInput.empty())
    return false;
  if (m_abort)
    return true;

  am_packet_t& pkt = am_private->am_pkt;
  const int before = pkt.data_size;
  if (write_av_packet(am_private, &pkt) != PLAYER_SUCCESS)
  {
    // part of the unit is in the decoder: only a reset clears it (as AddData's
    // failure after a partial write)
    CLog::Log(LOGWARNING,
              "CAMLCodec::{}: codec write failed after accepting {} bytes - resetting and "
              "dropping the access unit",
              __FUNCTION__, m_pendingWritten + std::max(0, pkt.partial_write));
    pkt.partial_write = 0;
    pkt.isvalid = 0;
    pkt.data_size = 0;
    Reset();
    return false;
  }
  m_pendingWritten += static_cast<size_t>(before - pkt.data_size);
  if (!pkt.isvalid)
  {
    m_pendingInput.clear();
    m_pendingWritten = 0;
    return false;
  }
  // AddData's 100-attempt bound (about 500 ms): the decoder is stuck
  if (std::chrono::steady_clock::now() - m_pendingSince > std::chrono::milliseconds(500))
  {
    CLog::Log(LOGWARNING,
              "CAMLCodec::{}: decoder took no input for 500 ms with {} bytes of a unit left - "
              "resetting and dropping it",
              __FUNCTION__, pkt.data_size);
    pkt.isvalid = 0;
    pkt.data_size = 0;
    Reset();
    return false;
  }
  return true;
}

bool CAMLCodec::InputBlocked()
{
  if (ServiceInput())
    return true;
  return std::chrono::steady_clock::now() < m_feedHoldoffUntil;
}

std::chrono::microseconds CAMLCodec::GetNextPoll(bool paused) const
{
  using namespace std::chrono;
  const unsigned rate = am_private ? am_private->video_rate : 0;
  const microseconds frame =
      rate ? microseconds(static_cast<int64_t>(rate) * 1000000 / UNIT_FREQ) : milliseconds(40);
  if (!m_pendingInput.empty() || m_wrFailActive)
    return milliseconds(5);
  const auto now = steady_clock::now();
  if (now < m_feedHoldoffUntil)
    return duration_cast<microseconds>(m_feedHoldoffUntil - now);
  if (m_drain)
    return milliseconds(2);
  return paused ? frame * 10 : frame;
}

int CAMLCodec::GetPictureWakeFd() const
{
  return (m_lastGateOpen && m_amlVideoFile) ? m_amlVideoFile->Fd() : -1;
}

void CAMLCodec::SetSpeed(int speed)
{
  if (m_speed == speed)
    return;

  CLog::Log(LOGDEBUG, "CAMLCodec::SetSpeed, speed({:d})", speed);

  // update internal vars regardless
  // of if we are open or not.
  const int previous = m_speed;
  m_speed = speed;

  if (!m_opened)
    return;

  switch(speed)
  {
    case DVD_PLAYSPEED_PAUSE:
      //m_dll->codec_pause(&am_private->vcodec);
      m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
      break;
    case DVD_PLAYSPEED_NORMAL:
      //m_dll->codec_resume(&am_private->vcodec);
      m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
      m_tp_last_frame = std::chrono::steady_clock::now();
      // a pause is not a starved stream
      m_probe_idle_start = m_tp_last_frame;
      break;
    default:
      //m_dll->codec_resume(&am_private->vcodec);
      if ((am_private->video_format == VFORMAT_H264) || (am_private->video_format == VFORMAT_H264_4K2K))
        m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_FFFB);
      else
        m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_I);
      // out of a pause (or a display hold) into a trick speed: the pause is
      // not a starved stream either (P4-38)
      if (previous == DVD_PLAYSPEED_PAUSE && m_speedFix)
      {
        m_tp_last_frame = std::chrono::steady_clock::now();
        m_probe_idle_start = m_tp_last_frame;
      }
      break;
  }
}

// TEST (open-issues item 5): the reset a FEL open does under a kept picture,
// done when its first frame is up: VD1 off and on again, the DV layers reset
// Returns true when the layer was just switched off: it comes back on at the
// next call, a vsync or more later (an off and on in the same vsync merge).
bool CAMLCodec::StepDeferredFelKeep()
{
  int stage = 1;
  if (m_felKeepStage.compare_exchange_strong(stage, 2))
  {
    aml_drop_kept_frame("FEL first frame (test: deferred from the open)");
    auto* display =
        static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem())->GetAmlDisplay();
    SetDvDebug(display, "enable_fel 0");
    SetDvDebug(display, "enable_mel 0");
    SetDvDebug(display, "force_unmap");
    // as the open does for this stream after its own reset
    SetDvDebug(display, "enable_fel 1");
    SetDvDebug(display, "enable_mel 1");
    return true;
  }
  stage = 2;
  m_felKeepStage.compare_exchange_strong(stage, 0);
  return false;
}

void CAMLCodec::ShowMainVideo(const bool show)
{
  // called from the decoder and the render threads
  static std::mutex mutex;
  static int saved_disable_video = -1;
  static unsigned int seen_generation = 0;

  std::lock_guard<std::mutex> lock(mutex);
  // written elsewhere (a kept picture blanked): the cache no longer holds
  if (seen_generation != aml_disable_video_generation())
  {
    seen_generation = aml_disable_video_generation();
    saved_disable_video = -1;
  }
  int disable_video = show ? 0:1;
  if (saved_disable_video == disable_video)
    return;

  CSysfsPath("/sys/class/video/disable_video", disable_video);
  saved_disable_video = disable_video;
}

void CAMLCodec::SetVideoZoom(const float zoom)
{
  // input zoom range is 0.5 to 2.0 with a default of 1.0.
  // output zoom range is 2 to 300 with default of 100.
  // we limit that to a range of 50 to 200 with default of 100.
  int aml_zoom = 100 * zoom;
  CSysfsPath("/sys/class/video/zoom", aml_zoom);
}

void CAMLCodec::SetVideoContrast(const int contrast)
{
  // input contrast range is 0 to 100 with default of 50.
  // output contrast range is -127 to 127 with default of 0.
  int aml_contrast = (127 * (contrast - 50)) / 50;
  CSysfsPath("/sys/class/amvecm/contrast1", aml_contrast);
}
void CAMLCodec::SetVideoBrightness(const int brightness)
{
  // input brightness range is 0 to 100 with default of 50.
  // output brightness range is -255 to 255 with default of 0.
  int aml_brightness = (255 * (brightness - 50)) / 50;
  CSysfsPath("/sys/class/amvecm/brightness1", aml_brightness);
}
void CAMLCodec::SetVideoSaturation(const int saturation)
{
  // output saturation range is -127 to 127 with default of 127.
  CSysfsPath("/sys/class/video/saturation", saturation);
}

void CAMLCodec::SetVideoRect(const CRect &SrcRect, const CRect &DestRect)
{
  ApplyVideoGeometry(SrcRect, DestRect, true);

  // we only get called once gui has changed to something
  // that would show video playback, so show it.
  if (!(m_opened && StepDeferredFelKeep()))
    ShowMainVideo(true);
  // this decoder's frame is on: a picture kept at the join is replaced.
  // Not a closed decoder's: its frames still in the render queue present
  // after the close
  if (m_opened)
    aml_set_frame_kept(false);
}

void CAMLCodec::ApplyDecoderSide(bool decoderRate)
{
  ApplyDecoderSettings(decoderRate);
  if (decoderRate)
    ApplyDecoderRate();
}

void CAMLCodec::ApplyDecoderSideOnV()
{
  if (m_opened)
    ApplyDecoderSettings(true);
}

void CAMLCodec::ApplyDecoderSettings(bool vadj1)
{
  // video zoom adjustment.
  float zoom = m_processInfo.GetVideoSettings().m_CustomZoomAmount;
  if ((int)(zoom * 1000) != (int)(m_zoom * 1000))
  {
    m_zoom = zoom;
  }
  // enable vadj1
  if (!m_vadj1_enabled && vadj1)
    m_vadj1_enabled = Enable_vadj1();
  // video contrast adjustment.
  int contrast = m_processInfo.GetVideoSettings().m_Contrast;
  if (contrast != m_contrast)
  {
    SetVideoContrast(contrast);
    m_contrast = contrast;
  }
  // video brightness adjustment.
  int brightness = m_processInfo.GetVideoSettings().m_Brightness;
  if (brightness != m_brightness)
  {
    SetVideoBrightness(brightness);
    m_brightness = brightness;
  }
}

void CAMLCodec::ApplyDecoderRate()
{
  // video rate adjustment.
  unsigned int video_rate = GetDecoderVideoRate();
  if (video_rate > 0 && video_rate != am_private->video_rate)
  {
    CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect: decoder fps has changed, video_rate adjusted from {:d} to {:d}", am_private->video_rate, video_rate);
    // 5.V3-1 (log only): which thread samples the rate (V from V3-4); capped per open, as a
    // VFR stream can change it every frame on main's geometry apply
    if (m_diagRateChanges.fetch_add(1, std::memory_order_relaxed) < RATE_LINES)
      CLog::Log(LOGINFO, "GEOMDIAG rate {} -> {} on {} tid {}", am_private->video_rate,
                video_rate, OUTPUT::ThreadRoleName(OUTPUT::ThreadRole()), gettid());
    am_private->video_rate = video_rate;
  }
}

void CAMLCodec::ApplyVideoGeometry(const CRect &SrcRect, const CRect &DestRect, bool decoderRate)
{
  // this routine gets called every video frame
  // and is in the context of the renderer thread so
  // do not do anything stupid here.
  if (!m_decoderSideOnV)
    ApplyDecoderSide(decoderRate);
  bool update = false;

  // video view mode
  int view_mode = m_processInfo.GetVideoSettings().m_ViewMode;
  if (m_view_mode != view_mode)
  {
    m_view_mode = view_mode;
    update = true;
  }

  // GUI stereo mode/view.
  MAINCOUPLING("GC GetStereoMode");
  const RenderStereoMode guiStereoMode = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();
  if (m_guiStereoMode != guiStereoMode)
  {
    m_guiStereoMode = guiStereoMode;
    update = true;
  }

  if (m_hevcMvPairDoubleWrite)
  {
    const bool swap = HevcMvPairSwap();
    if (m_hevcMvPairSwap != swap)
    {
      m_hevcMvPairSwap = swap;
      CSysfsPath(MVHEVC_SWAP_VIEWS, swap ? 1 : 0);
    }
  }

  MAINCOUPLING("GC GetStereoView");
  RenderStereoView guiStereoView = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoView();
  if (m_guiStereoView != guiStereoView)
  {
    // left/right/top/bottom eye,
    // this might change every other frame.
    // we do not care but just track it.
    m_guiStereoView = guiStereoView;
  }

  // dest_rect, turned for the orientation
  CRect dst_rect = VIDEOGEOMETRY::AmlRotatedDest(DestRect, am_private->video_rotation_degree);

  if (m_dst_rect != dst_rect)
  {
    m_dst_rect  = dst_rect;
    update = true;
  }

  RESOLUTION video_res = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();
  const RESOLUTION_INFO& video_res_info = CDisplaySettings::GetInstance().GetResolutionInfo(video_res);
  // a hotplug rebuilds the resolution list: the same index can be another size
  const CRect screen(0, 0, video_res_info.iScreenWidth, video_res_info.iScreenHeight);
  if (m_video_res != video_res || m_display_rect != screen)
  {
    m_video_res = video_res;
    update = true;
  }

  if (!update)
    return;

  m_display_rect = screen;
  VIDEOGEOMETRY::SAmlAxisIn in;
  in.dest = dst_rect;
  in.screen = screen;
  in.guiWidth = video_res_info.iWidth;
  in.guiHeight = video_res_info.iHeight;
  in.overscanLeft = video_res_info.Overscan.left;
  in.overscanTop = video_res_info.Overscan.top;
  in.overscanRight = video_res_info.Overscan.right;
  in.overscanBottom = video_res_info.Overscan.bottom;
  in.stereoMode = m_guiStereoMode;
  in.mvHevcPair = HevcMvPair();
  if (m_guiStereoMode == RenderStereoMode::MONO)
    in.videoStereoMode = m_processInfo.GetVideoStereoMode();
  else if (m_guiStereoMode == RenderStereoMode::HARDWAREBASED)
  {
    const RESOLUTION_INFO info = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();
    in.hwHeight = info.iHeight;
    in.hwBlanking = info.iBlanking;
  }
  const VIDEOGEOMETRY::SAmlAxisOut axis = VIDEOGEOMETRY::ComputeAmlAxis(in);
  if (aml_geometrytick_hooks().shadow)
    ShadowAxisCompare(in, ComputeAmlAxisHead(dst_rect, screen, video_res_info), axis);

  ApplyFrameLocked(axis, FullStereoFramePacking(m_guiStereoMode, video_res_info.dwFlags,
                                                video_res_info.iScreenHeight,
                                                m_processInfo.GetVideoStereoMode()));
}

bool CAMLCodec::HevcMvPairSwap() const
{
  return HevcMvPair() &&
         m_hevcMvPairBaseLeft != m_processInfo.GetVideoSettings().m_StereoInvert;
}

CAMLCodec::FullStereoFp CAMLCodec::FullStereoFramePacking(RenderStereoMode guiStereoMode,
                                                          uint32_t rowFlags,
                                                          int rowScreenHeight,
                                                          const std::string& videoStereoMode) const
{
  if (guiStereoMode != RenderStereoMode::HARDWAREBASED || !(rowFlags & D3DPRESENTFLAG_MODE3DFP) ||
      aml_full_stereo_eye_height(videoStereoMode, m_openWidth, m_openHeight) != rowScreenHeight)
    return FullStereoFp::NONE;
  return videoStereoMode == "left_right" ? FullStereoFp::LR : FullStereoFp::TB;
}

void CAMLCodec::Set3dMode(RenderStereoMode guiStereoMode, FullStereoFp fullStereoFp)
{
  int mvc_view_mode = 3;
  switch (am_private->video_format)
  {
    case VFORMAT_H264MVC:
      {
        mvc_view_mode = m_processInfo.GetVideoStereoMode() == "block_lr" ? 3 : 2;
        switch (guiStereoMode)
        {
          case RenderStereoMode::HARDWAREBASED:
            aml_set_3d_video_mode(MODE_3D_ENABLE | MODE_3D_FA, true, mvc_view_mode);
            break;
          case RenderStereoMode::SPLIT_VERTICAL:
            aml_set_3d_video_mode(MODE_3D_OUT_LR | MODE_3D_FA | MODE_3D_ENABLE, false, mvc_view_mode);
            break;
          case RenderStereoMode::SPLIT_HORIZONTAL:
            aml_set_3d_video_mode(MODE_3D_OUT_TB | MODE_3D_FA | MODE_3D_ENABLE, false, mvc_view_mode);
            break;
          default:
            aml_set_3d_video_mode(MODE_3D_TO_2D_R | MODE_3D_FA | MODE_3D_ENABLE, false, mvc_view_mode);
            break;
        }
        break;
      }
    default:
      {
        unsigned int mode{MODE_3D_DISABLE};
        if (fullStereoFp != FullStereoFp::NONE)
          mode = MODE_3D_ENABLE | MODE_3D_FULL_LRTB | MODE_3D_FP |
                 (fullStereoFp == FullStereoFp::LR ? MODE_3D_IN_LR : MODE_3D_IN_TB);

        aml_set_3d_video_mode(mode, mode != MODE_3D_DISABLE, mvc_view_mode);
        m_fullStereoFramePacking = mode != MODE_3D_DISABLE;
        break;
      }
  }
}

void CAMLCodec::ApplyFrameLockedOnC(const VIDEOGEOMETRY::SAmlAxisOut& axis,
                                    const SFrameLockedIn& in)
{
  if (in.support3d)
    Set3dMode(in.stereoMode, in.fullStereoFp);
  if (in.mvHevcPair)
    CSysfsPath(MVHEVC_SWAP_VIEWS, in.mvHevcSwap ? 1 : 0);
  char video_axis[256] = {};
  sprintf(video_axis, "%d %d %d %d", axis.axis[0], axis.axis[1], axis.axis[2], axis.axis[3]);
  GRAPHICSTICK::GTLogF(LOGDEBUG, "CAMLCodec::ApplyFrameLockedOnC: axis {} screen_mode {}",
                       video_axis, in.nonLinear ? 4 : 1);
  CSysfsPath("/sys/class/video/axis", video_axis);
  CSysfsPath("/sys/class/video/screen_mode", in.nonLinear ? 4 : 1);
}

void CAMLCodec::ShowFrameOnC()
{
  // as SetVideoRect's tail
  if (!(m_opened && StepDeferredFelKeep()))
    ShowMainVideo(true);
  if (m_opened)
    aml_set_frame_kept(false);
}

void CAMLCodec::ApplyFrameLocked(const VIDEOGEOMETRY::SAmlAxisOut& axis,
                                 FullStereoFp fullStereoFp)
{
  MAINCOUPLING("CAMLDisplay aml_display_support_3d");
  if (static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem())->GetAmlDisplay()->aml_display_support_3d())
    Set3dMode(m_guiStereoMode, fullStereoFp);

#if 1
  std::string s_dst_rect = StringUtils::Format("{:d},{:d},{:d},{:d}",
    (int)axis.dest.x1, (int)axis.dest.y1,
    (int)axis.dest.Width(), (int)axis.dest.Height());
  std::string s_m_dst_rect = StringUtils::Format("{:d},{:d},{:d},{:d}",
    (int)m_dst_rect.x1, (int)m_dst_rect.y1,
    (int)m_dst_rect.Width(), (int)m_dst_rect.Height());
  std::string s_display = StringUtils::Format("{:d},{:d},{:d},{:d}",
    (int)m_display_rect.x1, (int)m_display_rect.y1,
    (int)m_display_rect.Width(), (int)m_display_rect.Height());
  std::string s_gui = StringUtils::Format("{:d},{:d},{:d},{:d}",
    (int)axis.gui.x1, (int)axis.gui.y1,
    (int)axis.gui.Width(), (int)axis.gui.Height());
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:display({})", s_display.c_str());
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:gui({})", s_gui.c_str());
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:m_dst_rect({})", s_m_dst_rect.c_str());
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:dst_rect({})", s_dst_rect.c_str());
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:m_guiStereoMode({:d})", m_guiStereoMode);
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:m_guiStereoView({:d})", m_guiStereoView);
#endif

  char video_axis[256] = {};
  sprintf(video_axis, "%d %d %d %d", axis.axis[0], axis.axis[1], axis.axis[2], axis.axis[3]);

  MAINCOUPLING("CDisplaySettings IsNonLinearStretched");
  int screen_mode = CDisplaySettings::GetInstance().IsNonLinearStretched() ? 4 : 1;

  CSysfsPath("/sys/class/video/axis", video_axis);
  CSysfsPath("/sys/class/video/screen_mode", screen_mode);
}

// 5.V3-2 shadow A: HEAD's axis computation, unchanged but for its inputs and outputs
VIDEOGEOMETRY::SAmlAxisOut CAMLCodec::ComputeAmlAxisHead(CRect dst_rect,
                                                         const CRect& screen,
                                                         const RESOLUTION_INFO& video_res_info)
{
  CRect gui, display;

  display = screen;
  gui = CRect(0, 0, video_res_info.iWidth, video_res_info.iHeight);

  if (gui != display)
  {
    float xscale = display.Width() / gui.Width();
    float yscale = display.Height() / gui.Height();
    dst_rect.x1 *= xscale;
    dst_rect.x2 *= xscale;
    dst_rect.y1 *= yscale;
    dst_rect.y2 *= yscale;
  }

  if (m_guiStereoMode == RenderStereoMode::MONO)
  {
    std::string videoStereoMode = m_processInfo.GetVideoStereoMode();
    if (videoStereoMode == "left_right" || videoStereoMode == "right_left")
      dst_rect.x2 *= 2.0f;
    else if (videoStereoMode == "top_bottom" || videoStereoMode == "bottom_top")
      dst_rect.y2 *= 2.0f;
    else if (HevcMvPair())
      dst_rect.y1 -= dst_rect.Height() * VIDEOGEOMETRY::MVHEVC_ABOVE_LOWER_EYE /
                     VIDEOGEOMETRY::MVHEVC_EYE_HEIGHT;
  }
  else if (m_guiStereoMode == RenderStereoMode::OFF && HevcMvPair())
    dst_rect.y1 -= dst_rect.Height() * VIDEOGEOMETRY::MVHEVC_ABOVE_LOWER_EYE /
                   VIDEOGEOMETRY::MVHEVC_EYE_HEIGHT;
  else if (m_guiStereoMode == RenderStereoMode::SPLIT_VERTICAL)
  {
    dst_rect.x1 = video_res_info.Overscan.left * display.Width() / gui.Width();
    dst_rect.x2 = video_res_info.Overscan.right * display.Width() / gui.Width();
  }
  else if (m_guiStereoMode == RenderStereoMode::SPLIT_HORIZONTAL)
  {
    dst_rect.y1 = video_res_info.Overscan.top * display.Height() / gui.Height();
    dst_rect.y2 = video_res_info.Overscan.bottom * display.Height() / gui.Height();
    if (HevcMvPair())
      dst_rect.y1 -= dst_rect.Height() * VIDEOGEOMETRY::MVHEVC_ABOVE_LOWER_EYE /
                     VIDEOGEOMETRY::MVHEVC_EYE_HEIGHT;
  }
  else if (m_guiStereoMode == RenderStereoMode::HARDWAREBASED)
  {
    // 3D frame packed output: get the screen height from the graphic context
    // (will work in fullscreen mode only)
    RESOLUTION_INFO info = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();
    dst_rect.y2 = dst_rect.y1 + info.iHeight * 2 + info.iBlanking;
  }

  VIDEOGEOMETRY::SAmlAxisOut out;
  out.gui = gui;
  out.dest = dst_rect;
  // goofy 0/1 based difference in aml axis coordinates.
  // fix them.
  dst_rect.x2--;
  dst_rect.y2--;
  out.axis[0] = (int)dst_rect.x1;
  out.axis[1] = (int)dst_rect.y1;
  out.axis[2] = (int)dst_rect.x2;
  out.axis[3] = (int)dst_rect.y2;
  return out;
}

void CAMLCodec::ShadowAxisCompare(const VIDEOGEOMETRY::SAmlAxisIn& in,
                                  const VIDEOGEOMETRY::SAmlAxisOut& head,
                                  const VIDEOGEOMETRY::SAmlAxisOut& now)
{
  const auto same = [](const CRect& a, const CRect& b) {
    return std::memcmp(&a.x1, &b.x1, sizeof(float)) == 0 &&
           std::memcmp(&a.y1, &b.y1, sizeof(float)) == 0 &&
           std::memcmp(&a.x2, &b.x2, sizeof(float)) == 0 &&
           std::memcmp(&a.y2, &b.y2, sizeof(float)) == 0;
  };
  const auto hex = [](const CRect& r) {
    return StringUtils::Format("{:a},{:a},{:a},{:a}", r.x1, r.y1, r.x2, r.y2);
  };
  const auto outputs = [&hex](const VIDEOGEOMETRY::SAmlAxisOut& o) {
    return StringUtils::Format("gui={} dst={} axis={} {} {} {}", hex(o.gui), hex(o.dest),
                               o.axis[0], o.axis[1], o.axis[2], o.axis[3]);
  };
  m_shadowAxisEvals++;
  const bool equal = same(head.gui, now.gui) && same(head.dest, now.dest) &&
                     std::equal(std::begin(head.axis), std::end(head.axis), std::begin(now.axis));
  const std::string inputs = StringUtils::Format(
      "dst={} screen={} gui={}x{} stereo={} video={} hw={}+{}", hex(in.dest), hex(in.screen),
      in.guiWidth, in.guiHeight, static_cast<int>(in.stereoMode),
      in.videoStereoMode.empty() ? "-" : in.videoStereoMode, in.hwHeight, in.hwBlanking);
  if (!equal && m_shadowAxisDiffs++ < 10)
    CLog::Log(LOGWARNING, "GEOMDIAG shadowA axis DIFF {} head {} new {}", inputs, outputs(head),
              outputs(now));
  if (m_shadowAxisRecords < 400)
  {
    m_shadowAxisRecords++;
    CLog::Log(LOGINFO, "GEOMDIAG shadowA rec axis {} -> {}", inputs, outputs(head));
  }
}

void CAMLCodec::SetVideoRate(int videoRate)
{
  if (am_private)
    am_private->video_rate = videoRate;
}

unsigned int CAMLCodec::GetDecoderVideoRate()
{
  if (m_speed != DVD_PLAYSPEED_NORMAL || m_pollDevice < 0)
    return 0;

  struct vdec_info vi = {};
  if (m_dll->codec_get_vdec_info(&am_private->vcodec, &vi) == 0 && vi.frame_dur > 0)
    return vi.frame_dur;
  else
    return 0;
}

std::string CAMLCodec::GetHDRStaticMetadata(bool dv_enable)
{
  std::stringstream stream;
  std::string config_data;
  std::string negative_dv = StringUtils::Format("negative_dv:{}", dv_enable ? 0 : 1);

  switch(am_private->video_format)
  {
    // add static HDR metadata for VP9 content
    case VFORMAT_VP9:
      if (m_hints.masteringMetadata)
      {
        // for more information, see CTA+861.3-A standard document
        static const double MAX_CHROMATICITY = 50000;
        static const double MAX_LUMINANCE = 10000;
        stream << "HDRStaticInfo:1";
        stream << ";mR.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[0][0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mR.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[0][1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mG.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[1][0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mG.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[1][1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mB.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[2][0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mB.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[2][1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mW.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->white_point[0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mW.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->white_point[1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mMaxDL:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->max_luminance) * MAX_LUMINANCE + 0.5);
        stream << ";mMinDL:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->min_luminance) * MAX_LUMINANCE + 0.5);
        if (m_hints.contentLightMetadata)
        {
          stream << ";mCLLPresent:1";
          stream << ";mMaxCLL:" << m_hints.contentLightMetadata->MaxCLL;
          stream << ";mMaxFALL:" << m_hints.contentLightMetadata->MaxFALL;
        }
        if (m_hints.colorTransferCharacteristic != AVCOL_TRC_UNSPECIFIED)
          stream << ";mTransfer:" << static_cast<int>(m_hints.colorTransferCharacteristic);
        config_data = stream.str();
      }
      break;
    case VFORMAT_AV1:
      stream << "av1_max_pic_w:" << m_hints.width;
      stream << ";av1_max_pic_h:" << m_hints.height;
      stream << ";";
      [[fallthrough]];
    case VFORMAT_H264:
      [[fallthrough]];
    case VFORMAT_H264_4K2K:
      stream << negative_dv;
      config_data = stream.str();
      break;
    default:
      break;
  }
  if (!config_data.empty())
    CLog::Log(LOGDEBUG, "CAMLCodec::GetHDRStaticMetadata - Created the following config: {}", config_data);
  return config_data;
}
