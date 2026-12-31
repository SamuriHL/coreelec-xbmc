/*
 *  Copyright (C) 2025 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */
#include <drm_fourcc.h>
#include <chrono>
#include <cmath>
#include <fcntl.h>
#include <fstream>
#include <sys/ioctl.h>
#include <amcodec/codec.h>

#include "AMLDisplay.h"
#include "DisplayState.h"
#include "OutputWorker.h"
#include "ThreadRole.h"
#include "filesystem/File.h"
#include "filesystem/SpecialProtocol.h"
#include "platform/linux/SysfsPath.h"
#include "linux/fb.h"
#include "rendering/RenderSystem.h"
#include "ServiceBroker.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/AMLUtils.h"
#include "utils/PresentationTimeline.h"
#include "utils/log.h"
#include "utils/RegExp.h"
#include "windowing/GraphicContext.h"

namespace
{
constexpr float FractionalRate(float rate)
{
  // Divide in double: in float the result lands one ULP low. Widened explicitly
  // for -Werror=double-promotion.
  return static_cast<float>(static_cast<double>(rate) / 1.001);
}

std::string ModeRate(const drmModeModeInfo& mode, bool fractional)
{
  const double rate = static_cast<double>(mode.vrefresh);
  return StringUtils::Format("{:.3f}", fractional ? rate / 1.001 : rate);
}

// the kernel command line's last key=value for key (empty without one)
std::string BootCmdlineValue(const std::string& key)
{
  CSysfsPath cmdline{"/proc/cmdline"};
  if (!cmdline.Exists())
    return "";
  const std::vector<std::string> items =
      StringUtils::Split(cmdline.Get<std::string>().value_or(""), " ");
  for (auto item = items.rbegin(); item != items.rend(); ++item)
  {
    const std::vector<std::string> pair = StringUtils::Split(*item, "=");
    if (pair.size() == 2 && StringUtils::EqualsNoCase(pair.front(), key))
      return pair.back();
  }
  return "";
}

// dvwireback_off: the DV wire is tracked from the core's state at each mode set, as before
bool DvWireBackOff()
{
  static const bool off = XFILE::CFile::Exists("special://profile/dvwireback_off");
  return off;
}

std::string LinkConfig()
{
  return CSysfsPath("/sys/class/amhdmitx/amhdmitx0/config").Get<std::string>().value_or("");
}

// TV-led DV's RGB/YUV444 8-bit
bool TvLedTunnelFormat(const std::string& cfg)
{
  return cfg.find("Colour depth: 8-bit") != std::string::npos &&
         (cfg.find("Colourspace: YUV444") != std::string::npos ||
          cfg.find("Colourspace: RGB") != std::string::npos);
}

// either DV tunnel format; player-led's YUV422 12-bit is often the native one too
bool DvTunnelFormat(const std::string& cfg)
{
  return TvLedTunnelFormat(cfg) || (cfg.find("Colour depth: 12-bit") != std::string::npos &&
                                    cfg.find("Colourspace: YUV422") != std::string::npos);
}
} // unnamed namespace

namespace
{
int64_t SteadyNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::atomic<bool> s_rmFbArmed{false};
std::atomic<int> s_rmFbCount{0};
std::atomic<int64_t> s_rmFbFirstNs{0};
std::atomic<int64_t> s_rmFbFirstUs{0};
std::atomic<uint32_t> s_rmFbFirstId{0};
} // unnamed namespace

namespace SB3PROBE
{
bool On()
{
  static const bool on = []
  {
    const bool result = aml_test_hook("m5probe_on");
    if (result)
      CLog::Log(LOGINFO, "SB3 probe on (m5probe_on)");
    return result;
  }();
  return on;
}

void ArmRmFb()
{
  s_rmFbCount = 0;
  s_rmFbArmed = true;
}

RmFbResult TakeRmFb()
{
  s_rmFbArmed = false;
  return {s_rmFbCount, s_rmFbFirstNs, s_rmFbFirstUs, s_rmFbFirstId};
}
} // namespace SB3PROBE

void FbDestroyCallback(gbm_bo* bo, void* data)
{
  drm_fb* fb = static_cast<drm_fb*>(data);

  if (fb->fb_id > 0)
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - removing framebuffer: {}", __FUNCTION__, fb->fb_id);
    int drm_fd = gbm_device_get_fd(gbm_bo_get_device(bo));
    const bool armed = s_rmFbArmed;
    const int64_t start = armed ? SteadyNs() : 0;
    drmModeRmFB(drm_fd, fb->fb_id);
    // 5.B2 M5: an RmFB of the fb on a plane disables it in a blocking commit
    if (armed && s_rmFbCount++ == 0)
    {
      s_rmFbFirstNs = start;
      s_rmFbFirstUs = (SteadyNs() - start) / 1000;
      s_rmFbFirstId = fb->fb_id;
    }
  }

  delete fb;
}

CAMLGBMUtils::CAMLGBMUtils(int fd)
{
  m_device.reset(gbm_create_device(fd));
  if (!m_device)
  {
    CLog::Log(LOGERROR, "CAMLGBMUtils::{} - failed to create GBM device", __FUNCTION__);
    throw std::runtime_error("failed to create GBM device");
  }
}

bool CAMLGBMUtils::CreateSurface(
    int width, int height, uint32_t format, bool testFailure, std::optional<uint64_t> surfaceEpoch)
{
  m_buffer.reset();
  m_drm_fb = nullptr;
  m_knownBuffers = 0;
  if (surfaceEpoch)
  {
    m_surfaceEpoch = *surfaceEpoch;
    m_epochOn = true;
  }

  uint64_t modifier = DRM_FORMAT_MOD_LINEAR;

  // First try modifier-aware surface
  m_surface.reset(gbm_surface_create_with_modifiers(GetDevice(),
                                                    width,
                                                    height,
                                                    format,
                                                    &modifier,
                                                    1));

  // Fallback to legacy create if modifiers are not supported
  if (!m_surface)
  {
    m_surface.reset(gbm_surface_create(GetDevice(),
                                       width,
                                       height,
                                       format,
                                       GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING));
  }

  if (testFailure && OUTPUT::TestCommitFail())
    m_surface.reset();

  if (!m_surface)
  {
    CLog::Log(LOGERROR, "CAMLGBMUtils::{} - failed to create surface: {}", __FUNCTION__,
              strerror(errno));
    return false;
  }

  CLog::Log(LOGDEBUG, "CAMLGBMUtils::{} - created surface with size {}x{}", __FUNCTION__, width,
            height);

  m_format = format;

  return true;
}

struct drm_fb* CAMLGBMUtils::GetFBFromBo(int fd, struct gbm_bo* bo)
{
  {
    struct drm_fb* fb = static_cast<drm_fb*>(gbm_bo_get_user_data(bo));
    if (fb)
    {
      if (fb->format == m_format)
        return fb;
      // 5.B2-4: a failed AddFB2 below must not leave it pointing at the deleted fb
      if (m_epochOn)
        gbm_bo_set_user_data(bo, nullptr, nullptr);
      FbDestroyCallback(bo, fb);
    }
    else
      m_knownBuffers++;
  }

  struct drm_fb* fb = new drm_fb;
  fb->format = m_format;
  fb->surfaceEpoch = m_surfaceEpoch;

  uint32_t width, height, handles[4] = {0}, strides[4] = {0}, offsets[4] = {0};

  uint64_t modifiers[4] = {0};

  width = gbm_bo_get_width(bo);
  height = gbm_bo_get_height(bo);

  for (int i = 0; i < gbm_bo_get_plane_count(bo); i++)
  {
    handles[i] = gbm_bo_get_handle_for_plane(bo, i).u32;
    strides[i] = gbm_bo_get_stride_for_plane(bo, i);
    offsets[i] = gbm_bo_get_offset(bo, i);
    modifiers[i] = gbm_bo_get_modifier(bo);
  }

  uint32_t flags = 0;

  if (modifiers[0] && modifiers[0] != DRM_FORMAT_MOD_INVALID)
    flags |= DRM_MODE_FB_MODIFIERS;

  int ret = drmModeAddFB2WithModifiers(fd, width, height, fb->format, handles, strides, offsets,
                                       modifiers, &fb->fb_id, flags);

  if (ret < 0)
  {
    ret = drmModeAddFB2(fd, width, height, fb->format, handles, strides, offsets, &fb->fb_id,
                        flags);

    if (ret < 0)
    {
      delete (fb);
      CLog::Log(LOGDEBUG, "CAMLGBMUtils::{} - failed to add framebuffer: {} ({})", __FUNCTION__,
                strerror(errno), errno);
      return nullptr;
    }
  }

  gbm_bo_set_user_data(bo, fb, FbDestroyCallback);

  return fb;
}

struct gbm_bo* CAMLGBMUtils::LockFront(int fd, uint32_t& fb_id)
{
  struct gbm_bo* bo = gbm_surface_lock_front_buffer(GetSurface());
  if (!bo)
    return nullptr;
  struct drm_fb* fb = GetFBFromBo(fd, bo);
  if (!fb)
  {
    gbm_surface_release_buffer(GetSurface(), bo);
    return nullptr;
  }
  fb_id = fb->fb_id;
  return bo;
}

bool CAMLGBMUtils::Release(struct gbm_bo* bo, std::optional<uint64_t> epoch)
{
  if (epoch)
  {
    const drm_fb* fb = GetSurface() && *epoch == m_surfaceEpoch
                           ? static_cast<const drm_fb*>(gbm_bo_get_user_data(bo))
                           : nullptr;
    if (!fb || fb->surfaceEpoch != *epoch)
    {
      CLog::Log(LOGERROR,
                "UIEPOCH ASSERT not released: buffer of epoch {} (surface {}, epoch {}, fb {})",
                *epoch, GetSurface() ? "alive" : "none", m_surfaceEpoch,
                fb ? static_cast<int64_t>(fb->surfaceEpoch) : -1);
      return false;
    }
  }
  gbm_surface_release_buffer(GetSurface(), bo);
  return true;
}

bool CAMLGBMUtils::LockFrontBuffer(int fd)
{
  m_drm_fb = nullptr;
  if (gbm_surface_has_free_buffers(GetSurface()))
  {
    m_buffer.reset(new CGBMSurfaceBuffer(GetSurface()));
    if (m_buffer->Get())
      m_drm_fb = GetFBFromBo(fd, m_buffer->Get());
  }

  return m_drm_fb != nullptr;
}

CAMLDRMUtils::CAMLDRMUtils()
{
  // get drmDevice
  m_fd = aml_get_drmDevice();
  if (m_fd < 0)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - could not get drmDevice", __FUNCTION__);
    throw std::runtime_error("could not get drmDevice");
  }

  /* caps need to be set before allocating connectors, encoders, crtcs, and planes */
  int ret = drmSetClientCap(m_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
  if (ret)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to set universal planes capability: {}",
              __FUNCTION__, strerror(errno));
    throw std::runtime_error("failed to set universal planes capability");
  }

  ret = drmSetClientCap(m_fd, DRM_CLIENT_CAP_ATOMIC, 1);
  if (ret)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to enable DRM client cap of drmDevice: {}",
              __FUNCTION__, strerror(errno));
    throw std::runtime_error("failed to enable DRM client cap");
  }

  aml_init_drmDevice();
}

CAMLDRMUtils::~CAMLDRMUtils()
{
  if (m_orig_crtc)
  {
    drmModeSetCrtc(m_fd, m_orig_crtc->crtc_id, m_orig_crtc->buffer_id,
                   m_orig_crtc->x, m_orig_crtc->y, m_resources->connectors,
                   1, &m_orig_crtc->mode);
  }

  drmDropMaster(m_fd);

  CleanAndClose();

  if (m_fd > 0)
    close(m_fd);
}

void CAMLDRMUtils::CleanAndClose()
{
  if (m_resources)
  {
    drmModeFreeResources(m_resources);
    m_resources = nullptr;
  }

  if (m_connector)
  {
    drmModeFreeConnector(m_connector);
    m_connector = nullptr;
  }

  if (m_encoder)
  {
    drmModeFreeEncoder(m_encoder);
    m_encoder = nullptr;
  }

  if (m_crtc)
  {
    drmModeFreeCrtc(m_crtc);
    m_crtc = nullptr;
  }

  if (m_orig_crtc)
  {
    free(m_orig_crtc);
    m_orig_crtc = nullptr;
  }

  if (m_plane)
  {
    drmModeFreePlane(m_plane);
    m_plane = nullptr;
  }

  if (m_overlayPlane)
  {
    drmModeFreePlane(m_overlayPlane);
    m_overlayPlane = nullptr;
  }

  m_connection = DRM_MODE_DISCONNECTED;
  m_crtcIdLive.store(0, std::memory_order_release);
}

void CAMLDRMUtils::aml_init_drmDevice(std::optional<bool> hpd)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  // 5.B3-7b (L4): a dark CRTC keeps the last lit snapshot for the exit restore
  std::unique_ptr<drmModeCrtc, decltype(&free)> origCrtc(
      hpd ? std::exchange(m_orig_crtc, nullptr) : nullptr, &free);
  CleanAndClose();

  // get resources of drmDevice
  m_resources = drmModeGetResources(m_fd);
  if (!m_resources)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get resources of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get resources of drmDevice");
  }

  // get connector of drmDevice
  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - devices have {:d} connector(s)", __FUNCTION__,
    m_resources->count_connectors);

  for (int i = 0; i < m_resources->count_connectors; i++)
  {
    m_connector = drmModeGetConnector(m_fd, m_resources->connectors[i]);

    if (m_connector == NULL)
      continue;

    // connector state as always connected but encoder_id == 0 if not connected; 5.B3-7b: W's
    // HPD read when it has one
    if (hpd)
      m_connection = *hpd ? DRM_MODE_CONNECTED : DRM_MODE_DISCONNECTED;
    else
      m_connection = (m_connector->encoder_id ? DRM_MODE_CONNECTED : DRM_MODE_DISCONNECTED);

    if (m_connector->connector_type == DRM_MODE_CONNECTOR_HDMIA)
      break;

    drmModeFreeConnector(m_connector);
    m_connector = NULL;
  }
  if (!m_connector)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get connector of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get connector of drmDevice");
  }

  // check if connector of drmDevice is connected
  if (!aml_get_drmDevice_connected())
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);

  drmModePlaneResPtr planeResources = drmModeGetPlaneResources(m_fd);
  if (!planeResources)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get plane resources of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get plane resources of drmDevice");
  }

  for (uint32_t i = 0; i < planeResources->count_planes; i++)
  {
    m_plane = drmModeGetPlane(m_fd, planeResources->planes[i]);

    if (m_plane == NULL)
      continue;

    if (get_drmProp(m_plane->plane_id, "type", DRM_MODE_OBJECT_PLANE) == DRM_PLANE_TYPE_PRIMARY)
      break;

    drmModeFreePlane(m_plane);
    m_plane = NULL;
  }
  // real_player graphics plane: the first overlay plane that can reach the
  // primary's CRTC (osd1 on S6 and G12B)
  for (uint32_t i = 0; m_plane && i < planeResources->count_planes; i++)
  {
    drmModePlanePtr plane = drmModeGetPlane(m_fd, planeResources->planes[i]);
    if (!plane)
      continue;
    if (get_drmProp(plane->plane_id, "type", DRM_MODE_OBJECT_PLANE) == DRM_PLANE_TYPE_OVERLAY &&
        (plane->possible_crtcs & m_plane->possible_crtcs) &&
        SupportsFormat(plane, DRM_FORMAT_ABGR8888))
    {
      m_overlayPlane = plane;
      break;
    }
    drmModeFreePlane(plane);
  }
  drmModeFreePlaneResources(planeResources);
  if (!m_plane)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get primary plane of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get primary plane of drmDevice");
  }

  if (aml_get_drmDevice_connected())
    aml_init_drmDevice_display(hpd.has_value());
  // L4: kept across a plug-out too (the reconnect may land on a dark CRTC, which takes no new
  // snapshot); only a lit CRTC replaces it
  if (hpd && !m_orig_crtc)
    m_orig_crtc = origCrtc.release();
  m_crtcIdLive.store(m_crtc ? m_crtc->crtc_id : 0, std::memory_order_release);
}

void CAMLDRMUtils::aml_init_drmDevice_display(bool hpdRouting)
{
  // get encoder of drmDevice
  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector[{:d}] is connected with {:d} encoder(s)", __FUNCTION__,
    m_connector->connector_id, m_connector->count_encoders);

  for (int i = 0; i < m_connector->count_encoders; i++)
  {
    m_encoder = drmModeGetEncoder(m_fd, m_connector->encoders[i]);

    if (m_encoder == NULL)
      continue;

    if (m_encoder->encoder_id == m_connector->encoder_id)
    {
      CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - using encoder {}", __FUNCTION__, m_encoder->encoder_id);
      break;
    }
    else
    {
      drmModeFreeEncoder(m_encoder);
      m_encoder = NULL;
    }
  }
  // 5.B3-7b (design §6): HPD reads connected on a connector the kernel left unrouted; the encoder
  // and CRTC a mode set routes it to
  const bool unrouted = hpdRouting && !m_encoder && !m_connector->encoder_id;
  if (unrouted && m_connector->count_encoders > 0)
    m_encoder = drmModeGetEncoder(m_fd, m_connector->encoders[0]);
  if (!m_encoder)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get encoder of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get encoder of drmDevice");
  }

  // get crtc of drmDevice
  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - check {:d} crtc(s)", __FUNCTION__, m_resources->count_crtcs);

  for (int i = 0; i < m_resources->count_crtcs; i++)
  {
    m_crtc = drmModeGetCrtc(m_fd, m_resources->crtcs[i]);

    if (m_crtc == NULL)
      continue;

    if (m_encoder->possible_crtcs & (1 << i) &&
        (m_crtc->crtc_id == m_encoder->crtc_id || (unrouted && !m_encoder->crtc_id)))
    {
      CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - using crtc {}", __FUNCTION__, m_crtc->crtc_id);
      break;
    }
    else
    {
      drmModeFreeCrtc(m_crtc);
      m_crtc = NULL;
    }
  }
  if (!m_crtc)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get crtc of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get crtc of drmDevice");
  }

  if (unrouted)
    CLog::Log(LOGINFO, "CAMLDRMUtils::{} - connector unrouted: encoder {}, crtc {} (HPD connected)",
              __FUNCTION__, m_encoder->encoder_id, m_crtc->crtc_id);

  // 5.B3-7b (L4): re-snapshotted only from a lit CRTC
  if (hpdRouting && !m_crtc->mode_valid)
  {
    drmSetMaster(m_fd);
    return;
  }

  m_orig_crtc = static_cast<drmModeCrtcPtr>(malloc(sizeof(drmModeCrtc)));
  if (!m_orig_crtc)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to create backup of current crtc of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get create backup of current crtc of drmDevice");
  }
  memcpy(m_orig_crtc, m_crtc, sizeof(drmModeCrtc));

  drmSetMaster(m_fd);
}

void CAMLDRMUtils::aml_set_framebuffer_resolution(unsigned int width,
                                                  unsigned int height,
                                                  std::string framebuffer_name)
{
  int fd0;
  std::string framebuffer = "/dev/" + framebuffer_name;

  if ((fd0 = open(framebuffer.c_str(), O_RDWR)) >= 0)
  {
    struct fb_var_screeninfo vinfo;

    if (ioctl(fd0, FBIOGET_VSCREENINFO, &vinfo) == 0)
    {
      if (width != vinfo.xres || height != vinfo.yres)
      {
        vinfo.xres = width;
        vinfo.yres = height;
        vinfo.xres_virtual = width;
        vinfo.yres_virtual = height * 2;
        vinfo.bits_per_pixel = 32;
        vinfo.activate = FB_ACTIVATE_ALL;
        ioctl(fd0, FBIOPUT_VSCREENINFO, &vinfo);
      }
    }
    close(fd0);
  }
}

bool CAMLDRMUtils::aml_drmDevice_vsync()
{
  if (m_fd != -1 && aml_get_drmDevice_connected())
  {
    drmVBlank vbl = {};
    vbl.request.type = DRM_VBLANK_RELATIVE;
    vbl.request.sequence = 1;
    return drmWaitVBlank(m_fd, &vbl) == 0;
  }
  return false;
}

bool CAMLDRMUtils::aml_drmDevice_vsync(bool connected)
{
  if (m_fd != -1 && connected)
  {
    drmVBlank vbl = {};
    vbl.request.type = DRM_VBLANK_RELATIVE;
    vbl.request.sequence = 1;
    return drmWaitVBlank(m_fd, &vbl) == 0;
  }
  return false;
}

// get drmDevice
int CAMLDRMUtils::aml_get_drmDevice()
{
  int fd = -1;
  int numDevices = drmGetDevices2(0, nullptr, 0);
  if (numDevices <= 0)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - no drm devices found: ({})", __FUNCTION__,
              strerror(errno));
    return fd;
  }

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - drm devices found: {:d}", __FUNCTION__, numDevices);

  std::vector<drmDevicePtr> devices(numDevices);

  int ret = drmGetDevices2(0, devices.data(), devices.size());
  if (ret < 0)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - drmGetDevices2 return an error: ({})", __FUNCTION__,
              strerror(errno));
    return fd;
  }

  for (const auto device : devices)
  {
    if (!(device->available_nodes & 1 << DRM_NODE_PRIMARY))
      continue;

    if (fd >= 0)
      close(fd);

    fd = open(device->nodes[DRM_NODE_PRIMARY], O_RDWR | O_CLOEXEC);
    if (fd < 0)
      continue;

    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - using DRM device {}", __FUNCTION__, device->nodes[DRM_NODE_PRIMARY]);

    break;
  }

  drmFreeDevices(devices.data(), devices.size());

  return fd;
}

// get current mode of drmDevice
std::string CAMLDRMUtils::aml_get_drmDevice_mode()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  std::string mode = "";
  std::string default_mode = "dummy_l";

  if (!aml_get_drmDevice_connected())
  {
    mode.assign(default_mode);
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected, use default mode '{}'", __FUNCTION__, mode);
    return mode;
  }

  mode = static_cast<std::string>(m_crtc->mode.name);

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - current mode: {}", __FUNCTION__, mode);

  return mode;
}

// get all modes of current connected device
std::string CAMLDRMUtils::aml_get_drmDevice_modes(void)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  std::string modes ="";

  if (!m_connector)
    return modes;

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector have {:d} modes", __FUNCTION__, m_connector->count_modes);
  for (int i = 0; i < m_connector->count_modes; i++)
  {
    std::string mode = static_cast<std::string>(m_connector->modes[i].name);
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - mode[{:d}]: {}", __FUNCTION__, i, mode);
    modes += mode + "\n";
  }

  return modes;
}

// set mode of drmDevice
bool CAMLDRMUtils::aml_set_drmDevice_mode(const RESOLUTION_INFO &res, std::string mode,
  const RenderStereoMode stereo_mode, std::string framebuffer_name, bool force_mode_switch,
  bool hotplug_mode_switch, bool frac_reclock, bool restore_commit)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  bool ret = false;
  m_modeHeld = false;
  m_setNotConnected = false;
  m_setRejected = false;
  const bool _hotplug_mode_switch = hotplug_mode_switch && m_connector && m_connector->count_modes > 1;
  const bool _force_mode_switch = force_mode_switch || _hotplug_mode_switch;

  const int oldWidth = m_width;
  const int oldHeight = m_height;
  const int oldScreenWidth = m_ScreenWidth;
  const int oldScreenHeight = m_ScreenHeight;
  m_width = res.iWidth;
  m_height = res.iHeight;
  m_ScreenWidth = res.iScreenWidth;
  m_ScreenHeight = stereo_mode == RenderStereoMode::HARDWAREBASED ? res.iHeight : res.iScreenHeight;

  if (_force_mode_switch)
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{}: try to set mode: {} (forced mode switch)", __FUNCTION__, mode.c_str());
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{}: try to set mode: {}", __FUNCTION__, mode.c_str());

  if (!aml_get_drmDevice_connected() && !_hotplug_mode_switch)
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);
    m_setNotConnected = true;
    ret = true;
    return ret;
  }

  if (!m_crtc && _force_mode_switch)
  {
    if (m_resources && m_resources->count_crtcs > 0)
      m_crtc = drmModeGetCrtc(m_fd, m_resources->crtcs[0]);
    m_crtcIdLive.store(m_crtc ? m_crtc->crtc_id : 0, std::memory_order_release);

    if (!m_crtc)
    {
      CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get CRTC for forced mode switch", __FUNCTION__);
      if (_force_mode_switch)
        set_drmProp(m_connector->connector_id, "UPDATE", DRM_MODE_OBJECT_CONNECTOR, 1, NULL);
      aml_set_framebuffer_resolution(res.iWidth, res.iHeight, framebuffer_name);
      return false;
    }
  }

  // Leaving a DV tunnel: the kernel carries colorformat/bitdepth forward in the
  // connector state (meson_hdmitx_atomic_duplicate_state) and, on this commit,
  // would only re-test the stale attr and keep it - meson_hdmitx_decide_color_attr
  // never runs while the carried-over attr is merely SUPPORTED by the new mode.
  // RESERVED6 is the one value that forces the re-decide, and it settles both the
  // colour space and the bit depth. Needed for BOTH tunnel formats: TV-led leaves
  // 8-bit behind, player-led leaves 12-bit YUV422, and an SDR/HDR10 return happily
  // accepts either.
  const bool handBack = leaving_dv_wire();
  if (handBack)
  {
    // linux/hdmi.h enum hdmi_colorspace - not exported to userspace headers here
    constexpr unsigned int HDMI_CS_RESERVED6 = 6;
    CLog::Log(LOGINFO, "CAMLDRMUtils::{} - leaving the DV link, letting the kernel "
              "decide the native format again", __FUNCTION__);
    set_drmProp(m_connector->connector_id, "color_space", DRM_MODE_OBJECT_CONNECTOR,
                HDMI_CS_RESERVED6, NULL);
  }

  int fractional_rate = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
  // a re-clock at the live mode string while the DV wire format is due: the colour commit's
  // re-train takes the new rate, one re-train as without the re-clock
  const bool fracOnWire =
      frac_reclock && StringUtils::EqualsNoCase(aml_get_drmDevice_mode(), mode) &&
      aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR) != fractional_rate &&
      aml_dv_wire_format_mismatch();
  LogUiPlaneBeforeCommit();
  ret = aml_set_drmDevice_active(mode, fractional_rate, stereo_mode, true,
                                 frac_reclock && !fracOnWire, !fracOnWire);

  if (ret && _hotplug_mode_switch)
  {
    drmModeConnectorPtr connector = drmModeGetConnector(m_fd, m_connector->connector_id);
    if (connector)
    {
      m_connection = connector->encoder_id ? DRM_MODE_CONNECTED : DRM_MODE_DISCONNECTED;
      drmModeFreeConnector(connector);
    }
  }

  if (ret)
  {
    // apply_dv_wire_format() re-trains the link itself when the DV tunnel format is
    // missing, so skip the plain UPDATE then rather than re-train twice.
    // The FRAC commit was the re-train. So was a Restore's own mode commit: its mode set
    // re-decides the attr, as the UPDATE's would.
    const bool restoreModeCommit = restore_commit && !m_modeHeld;
    if (restoreModeCommit)
      CLog::Log(LOGINFO, "LINK commit kind=mode mode={} frac={}", mode, fractional_rate);
    if (_force_mode_switch && !m_fracCommitted && !fracOnWire && !aml_dv_wire_format_mismatch() &&
        !restoreModeCommit)
    {
      set_drmProp(m_connector->connector_id, "UPDATE", DRM_MODE_OBJECT_CONNECTOR, 1, NULL);
      if (restore_commit)
        CLog::Log(LOGINFO, "LINK commit kind=update mode={}", mode);
    }

    const bool wireCommit = apply_dv_wire_format(fracOnWire, fractional_rate);
    if (wireCommit && restore_commit)
      CLog::Log(LOGINFO, "LINK commit kind=wire mode={}", mode);
    if (!wireCommit && fracOnWire)
      ret = aml_set_drmDevice_active(mode, fractional_rate, stereo_mode, true, true);
    // Either tunnel format counts: the leaving path has to hand the wire back
    // whether we pinned it to 8-bit (TV-led) or to 12-bit YUV422 (player-led).
    // Kept until it is handed back: a DV start engages the core after its mode
    // set, and a DV film can find the link already in the tunnel format.
    const unsigned int dvOutput = aml_dv_get_output_mode();
    if (DvWireBackOff())
      m_wireDvTunnel = aml_dv_core_outputs_dv();
    else if (aml_dv_core_outputs_dv() || dvOutput == DOLBY_VISION_OUTPUT_MODE_IPT ||
             dvOutput == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
      m_wireDvTunnel = true;
    else if (m_wireDvTunnel && (handBack || !DvTunnelFormat(LinkConfig())))
      m_wireDvTunnel = false;

    aml_set_framebuffer_resolution(res.iWidth, res.iHeight, framebuffer_name);

    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - finished set drmDevice mode", __FUNCTION__);
  }
  else
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to set drmDevice mode", __FUNCTION__);
    // the live mode runs on, and the GUI flips with its sizes
    if (m_setRejected)
    {
      m_width = oldWidth;
      m_height = oldHeight;
      m_ScreenWidth = oldScreenWidth;
      m_ScreenHeight = oldScreenHeight;
    }
  }

  return ret;
}

void CAMLDRMUtils::LogUiPlaneBeforeCommit()
{
  // 5.B2 M5 (SB3 probe, log only): read-only, under m_drmSection
  if (!SB3PROBE::On())
    return;
  if (!m_plane)
  {
    CLog::Log(LOGINFO, "SB3 plane at commit1: no UI plane");
    return;
  }
  const uint32_t id = m_plane->plane_id;
  const int64_t now = SteadyNs();
  if (drmModePlanePtr plane = drmModeGetPlane(m_fd, id))
  {
    CLog::Log(LOGINFO, "SB3 plane at commit1 plane={} fb={} crtc={} mono={}", id, plane->fb_id,
              plane->crtc_id, now);
    drmModeFreePlane(plane);
  }
  else
    CLog::Log(LOGINFO, "SB3 plane at commit1 plane={} unread: {} mono={}", id, strerror(errno),
              now);

  std::ifstream state("/sys/kernel/debug/dri/0/state");
  if (!state)
    return;
  const std::string head = StringUtils::Format("plane[{}]:", id);
  std::string line;
  int lines = 0;
  bool in = false;
  while (std::getline(state, line) && lines < 24)
  {
    const bool indented = !line.empty() && (line[0] == '\t' || line[0] == ' ');
    if (!in)
      in = StringUtils::StartsWith(line, head);
    else if (!indented)
      break;
    if (in)
    {
      CLog::Log(LOGINFO, "SB3 state: {}", line);
      lines++;
    }
  }
}

int CAMLDRMUtils::get_drmProp(
    unsigned int id, std::string name, unsigned int obj_type, void* data, int* data_len)
{
  int ret = -1;
  unsigned int i;
  drmModeObjectPropertiesPtr props = NULL;

  if (!id)
    return ret;

  props = drmModeObjectGetProperties(m_fd, id, obj_type);
  if (!props)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get properties", __FUNCTION__);
    return ret;
  }

  for (i = 0; i < props->count_props; i++)
  {
    drmModePropertyPtr prop = drmModeGetProperty(m_fd, props->props[i]);

    if (!prop)
      continue;

    if (StringUtils::EqualsNoCase(prop->name, name))
    {
      if (data && data_len && (prop->flags & DRM_MODE_PROP_BLOB))
      {
        drmModePropertyBlobPtr blob = drmModeGetPropertyBlob(m_fd, props->prop_values[i]);

        if (!blob)
        {
          CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get blob data for property '{}'",
                    __FUNCTION__, prop->name);
          drmModeFreeProperty(prop);
          break;
        }

        int copy_len = static_cast<int>(blob->length);
        if (copy_len > *data_len)
        {
          CLog::Log(LOGWARNING,
                    "CAMLDRMUtils::{} - blob property '{}' truncated, "
                    "blob size: {}, buffer size: {}",
                    __FUNCTION__, prop->name, blob->length, *data_len);
          copy_len = *data_len;
        }

        memcpy(data, blob->data, copy_len);
        *data_len = static_cast<int>(blob->length);
        ret = static_cast<int>(blob->id);

        CLog::Log(LOGDEBUG,
                  "CAMLDRMUtils::{} - get blob property '{}', "
                  "blob id: {}, length: {}",
                  __FUNCTION__, prop->name, blob->id, blob->length);

        drmModeFreePropertyBlob(blob);
      }
      else
      {
        ret = (int)props->prop_values[i];
        CLog::Log(LOGDEBUG, LOGWINDOWING, "CAMLDRMUtils::{} - get property '{}', value: {:d}",
                  __FUNCTION__, prop->name, ret);
      }

      drmModeFreeProperty(prop);
      break;
    }

    drmModeFreeProperty(prop);
  }

  drmModeFreeObjectProperties(props);
  return ret;
}

// Put the HDMI wire into the format the Dolby Vision tunnel needs.
//
// The DRM mode string carries resolution and refresh rate only. Colour space and
// bit depth are decided by the kernel's meson_hdmitx_decide_color_attr(), which
// is reached from atomic_mode_set - and that only runs when DRM sees a genuine
// mode change. A DV stream starting at the refresh rate the GUI already uses
// commits an identical mode blob, so atomic_mode_set never runs: atomic_check
// computes the right attr, validates it, and throws it away. The link keeps the
// GUI's 422,12bit while hdmitx sets the AVI InfoFrame to RGB DV-Std, so the sink
// gets a Dolby VSIF over a 12-bit 422 link and shows black - decode and DV core
// both perfectly healthy. Deterministic from a cold boot, where the GUI comes up
// 422,12bit (measured on an AM9 Pro 2026-08-30).
//
// The connector properties the kernel provides fix it: writing color_depth sets
// its color_force flag, which forces one mode set (a link re-train) that applies
// the attr we ask for verbatim. Only while the wire mismatches, so the BD-J
// no-re-clock rule still holds everywhere else.
// TV-led DV tunnels as YUV444 8-bit, LLDV as YUV422 12-bit.
bool CAMLDRMUtils::apply_dv_wire_format(bool commit_frac, int fractional_rate)
{
  if (!aml_dv_wire_format_mismatch())
    return false;

  // linux/hdmi.h enum hdmi_colorspace - not exported to userspace headers here
  constexpr unsigned int HDMI_CS_YUV422 = 1;
  constexpr unsigned int HDMI_CS_YUV444 = 2;

  const bool player_led = aml_dv_wire_format_is_lldv();
  const unsigned int cs = player_led ? HDMI_CS_YUV422 : HDMI_CS_YUV444;
  const unsigned int bd = player_led ? 12 : 8;

  CLog::Log(LOGINFO, "CAMLDRMUtils::{} - DV output needs a {} link, applying it via "
            "the connector colour properties", __FUNCTION__,
            player_led ? "YUV422 12-bit" : "YUV444 8-bit");

  // One commit, one link re-train: a color_depth write sets the kernel's
  // color_force, which already forces a mode set carrying the new attributes, so
  // a separate UPDATE (connectors_changed) would re-train a second time and the
  // sink locks twice at every DV start.
  drmModeAtomicReqPtr req = drmModeAtomicAlloc();
  if (!req)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to allocate atomic request", __FUNCTION__);
    return false;
  }
  set_drmProp(m_connector->connector_id, "color_space", DRM_MODE_OBJECT_CONNECTOR, cs, req);
  set_drmProp(m_connector->connector_id, "color_depth", DRM_MODE_OBJECT_CONNECTOR, bd, req);
  const bool timed = m_crtc && m_crtc->mode_valid;
  if (commit_frac)
  {
    set_drmProp(m_connector->connector_id, "FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR,
                fractional_rate, req);
    if (timed)
    {
      CLog::Log(LOGINFO, "CAMLDRMUtils::{} - frac re-clock: {} -> {} (one commit, path DV-wire)",
                __FUNCTION__,
                ModeRate(m_crtc->mode,
                         aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR) == 1),
                ModeRate(m_crtc->mode, fractional_rate == 1));
      PostModeNotice(m_crtc->mode, fractional_rate == 1);
    }
    m_modeHeld = false;
  }
  if (drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) != 0)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to commit the DV wire format", __FUNCTION__);
    if (commit_frac)
    {
      m_modeHeld = true;
      if (timed)
        PostModeNotice(m_crtc->mode,
                       aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR) == 1);
    }
  }
  drmModeAtomicFree(req);
  return true;
}

// A disc session holding DV keeps the sink's Dolby VSIF latched across its segment
// swaps, so the wire must stay in the tunnel format for as long as it holds.
bool CAMLDRMUtils::leaving_dv_wire() const
{
  return m_wireDvTunnel && !aml_dv_disc_engaged() && aml_dv_core_leaves_native_wire();
}

// True when the HDMI wire no longer fits the output (a live VS10 switch changes the
// output without a mode change), so the next window update must force a mode set.
// Into DV only when the kernel really outputs it: a forced DV request it refuses
// (HDR10+ to an HDR10+ sink, a non-DV sink) must not pin the link to 8-bit.
bool CAMLDRMUtils::aml_output_wire_stale()
{
  if (aml_dv_disc_engaged())
    return false;
  return (aml_dv_core_outputs_dv() && aml_dv_wire_format_mismatch()) ||
         (leaving_dv_wire() && (DvWireBackOff() || TvLedTunnelFormat(LinkConfig())));
}

void CAMLDRMUtils::set_drmProp(unsigned int id, std::string name,
  unsigned int obj_type, uint64_t value, drmModeAtomicReqPtr req)
{
  unsigned int i;
  int res;
  drmModeObjectPropertiesPtr props = NULL;

  if (!id)
    return;

  // the planes and the flip's fence are presentation, not link state
  if (obj_type != DRM_MODE_OBJECT_PLANE && name != "OUT_FENCE_PTR")
    OUTPUT::NoteWrite("drm:" + name);
  props = drmModeObjectGetProperties(m_fd, id, obj_type);
  if (!props)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get properties", __FUNCTION__);
    return;
  }

  for(i = 0; i < props->count_props; i++)
  {
    drmModePropertyPtr prop = drmModeGetProperty(m_fd, props->props[i]);

    if (!prop)
      continue;

    if (StringUtils::EqualsNoCase(prop->name, name))
    {
      if (req == NULL)
      {
        if ((res = drmModeObjectSetProperty(m_fd, id, obj_type, props->props[i], value)) != 0)
          CLog::Log(LOGERROR, "CAMLDRMUtils::{} - unable to set property '{}', value: {:d}, res: {:d}", __FUNCTION__, prop->name, value, res);
      }
      else
      {
        if ((res = drmModeAtomicAddProperty(req, id, props->props[i], value)) < 0)
          CLog::Log(LOGERROR, "CAMLDRMUtils::{} - unable to add property '{}', value: {:d}, res: {:d}", __FUNCTION__, prop->name, value, res);
      }

      CLog::Log(LOGDEBUG, LOGWINDOWING, "CAMLDRMUtils::{} - set property '{}', value: {:d}", __FUNCTION__, prop->name, value);
      drmModeFreeProperty(prop);
      break;
    }

    drmModeFreeProperty(prop);
  }

  drmModeFreeObjectProperties(props);
}

// get a property
int CAMLDRMUtils::aml_get_drmProperty(std::string name,
                                      unsigned int obj_type,
                                      void* data,
                                      int* data_len)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  int ret = -1;
  unsigned int id = 0;

  if (!aml_get_drmDevice_connected())
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);

    switch (obj_type) {
      case DRM_MODE_OBJECT_CONNECTOR:
        if (m_connector)
          id = m_connector->connector_id;
        ret = get_drmProp(id, name, obj_type, data, data_len);
        [[fallthrough]];
      default:
        return ret;
    }
  }

  switch (obj_type) {
    case DRM_MODE_OBJECT_CRTC:
      if (m_crtc)
        id = m_crtc->crtc_id;
      break;
    case DRM_MODE_OBJECT_CONNECTOR:
      if (m_connector)
        id = m_connector->connector_id;
      break;
    case DRM_MODE_OBJECT_ENCODER:
      if (m_encoder)
        id = m_encoder->encoder_id;
      break;
    default:
      return ret;
  }

  ret = get_drmProp(id, name, obj_type, data, data_len);

  return ret;
}

// set a property
void CAMLDRMUtils::aml_set_drmProperty(std::string name, unsigned int obj_type, unsigned int value)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  unsigned int id = 0;

  if (!aml_get_drmDevice_connected())
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);

    switch (obj_type) {
      case DRM_MODE_OBJECT_CONNECTOR:
        if (m_connector)
          id = m_connector->connector_id;
        set_drmProp(id, name, obj_type, value, NULL);
        [[fallthrough]];
      default:
        return;
    }
  }

  switch (obj_type) {
    case DRM_MODE_OBJECT_CRTC:
      if (m_crtc)
        id = m_crtc->crtc_id;
      break;
    case DRM_MODE_OBJECT_CONNECTOR:
      if (m_connector)
        id = m_connector->connector_id;
      break;
    case DRM_MODE_OBJECT_ENCODER:
      if (m_encoder)
        id = m_encoder->encoder_id;
      break;
    default:
      return;
  }

  set_drmProp(id, name, obj_type, value, NULL);
}

void CAMLDRMUtils::aml_set_drmProperty(std::string name, unsigned int obj_type, std::string value)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  uint32_t mode_blobid = 0;

  if (!aml_get_drmDevice_connected())
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);
    return;
  }

  if (drmModeCreatePropertyBlob(m_fd, value.c_str(), value.size(), &mode_blobid))
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to create mode property blob", __FUNCTION__);
    return;
  }

  aml_set_drmProperty(name, obj_type, mode_blobid);
}

// get modes count and status if current device is connected
int CAMLDRMUtils::aml_get_drmDevice_modes_count(drmModeConnection *connection)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  int mode_count = 0;

  if (connection)
    *connection = m_connection;

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector have {:d} modes", __FUNCTION__, m_connector->count_modes);
  mode_count = m_connector->count_modes;

  return mode_count;
}

void CAMLDRMUtils::aml_get_drmDevice_link(uint32_t& encoder_id,
                                          uint32_t& crtc_id,
                                          std::string& mode,
                                          bool& mode_valid)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  encoder_id = m_connector ? m_connector->encoder_id : 0;
  crtc_id = m_crtc ? m_crtc->crtc_id : 0;
  mode_valid = m_crtc && m_crtc->mode_valid;
  mode = m_crtc ? m_crtc->mode.name : "";
}

void CAMLDRMUtils::aml_get_drmDevice_ui_plane(uint32_t& plane_id,
                                              int& src_w,
                                              int& src_h,
                                              int& screen_w,
                                              int& screen_h,
                                              bool& overlay_active)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  plane_id = m_plane ? m_plane->plane_id : 0;
  src_w = m_width;
  src_h = m_height;
  screen_w = m_ScreenWidth;
  screen_h = m_ScreenHeight;
  overlay_active = m_overlayActive;
}

bool CAMLDRMUtils::aml_get_drmDevice_crtc_dark(const SDarkRoute* route, bool* unbound)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  m_darkRefusedUnbound = false;
  if (!aml_get_drmDevice_connected() || (m_crtc && m_crtc->mode_valid) || !m_connector)
    return false;
  // r5 #16: confirmed by a fresh read. A plug-out landing inside the re-init (between its
  // connector and CRTC ioctls) leaves the connector unbound now: today's failure then, so the
  // set fails and the next event opens the span, as HEAD does
  drmModeConnectorPtr connector = drmModeGetConnectorCurrent(m_fd, m_connector->connector_id);
  const bool bound = connector && connector->encoder_id;
  if (connector)
    drmModeFreeConnector(connector);
  if (!bound && route)
  {
    // The HPD predicate's dark CRTC is always unbound (no committed state binds a connector to
    // a disabled CRTC), so a plug-out inside the re-init shows as a moved callback seq instead:
    // the callback publishes the pair after its resume and before its uevent, under one mutex
    bool settled = false;
    std::string now;
    if (route->cb)
    {
      HpdRead read;
      settled = aml_hpd_read(read) && read.source == HpdSource::CB && read.state == 1 &&
                read.seq == route->seq;
      now = read.valid ? StringUtils::Format("seq {} -> {} ({})", route->seq, read.seq,
                                             aml_hpd_source_name(read.source))
                       : StringUtils::Format("seq {} -> torn", route->seq);
    }
    else
    {
      // without 5.KH, hpd_state rises before the resume; only a later event settles it
      settled = aml_hdmitx_hpd_state() == 1 && route->noReceiptSince &&
                route->noReceiptSince();
      now = "hpd_state";
    }
    if (settled)
    {
      const std::optional<bool> restore = aml_hpd_restore();
      CLog::Log(LOGINFO,
                "CAMLDRMUtils::{} - dark CRTC: unbound, settled at {} (hpd_restore {}): routing "
                "commit on crtc {}",
                __FUNCTION__, route->cb ? StringUtils::Format("seq {}", route->seq) : now,
                restore ? (*restore ? "Y" : "N") : "absent", m_crtc ? m_crtc->crtc_id : 0);
      if (unbound)
        *unbound = true;
      return true;
    }
    CLog::Log(LOGWARNING,
              "CAMLDRMUtils::{} - dark CRTC not confirmed: the connector is unbound, {}",
              __FUNCTION__, now);
    m_darkRefusedUnbound = true;
    return false;
  }
  if (!bound)
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - dark CRTC not confirmed: the connector is unbound",
              __FUNCTION__);
    m_darkRefusedUnbound = true;
  }
  return bound;
}

void CAMLDRMUtils::aml_log_drmDevice_routed(const SDarkRoute& route, bool committed)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  uint32_t encoder = 0;
  if (m_connector)
  {
    drmModeConnectorPtr connector =
        drmModeGetConnectorCurrent(m_fd, m_connector->connector_id);
    if (connector)
    {
      encoder = connector->encoder_id;
      drmModeFreeConnector(connector);
    }
  }
  CLog::Log(LOGINFO, "LINK routed encoder_id={} crtc={} ok={}", encoder,
            m_crtc ? m_crtc->crtc_id : 0, committed ? 1 : 0);
  HpdRead read;
  if (route.cb && aml_hpd_read(read) && read.source == HpdSource::CB && read.seq != route.seq)
    CLog::Log(LOGWARNING, "LINK routing commit raced callback seq {} -> {}", route.seq, read.seq);
}

bool CAMLDRMUtils::aml_get_drmDevice_hotplug_commits()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  return m_connector && m_connector->count_modes > 1;
}

// get preferred mode of drmDevice
std::string CAMLDRMUtils::aml_get_drmDevice_preferred_mode()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  std::string mode, modes = "";

  if (!aml_get_drmDevice_connected())
    return mode;

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector have {:d} modes", __FUNCTION__, m_connector->count_modes);
  for (int i = 0; i < m_connector->count_modes; i++)
  {
    if (m_connector->modes[i].type & DRM_MODE_TYPE_PREFERRED)
    {
      mode.assign(m_connector->modes[i].name);
      break;
    }
  }

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - preferred mode: {}", __FUNCTION__, mode);

  return mode;
}

void CAMLDRMUtils::PostModeNotice(const drmModeModeInfo& mode, bool fractional)
{
  uint64_t num, den;
  PRESENTATION::ModePeriod(mode.htotal, mode.vtotal, mode.clock, mode.vrefresh, fractional, num,
                           den);
  static int64_t serial = 0;
  const int64_t notice[PRESENTATION::MN_COUNT] = {++serial, static_cast<int64_t>(num),
                                                  static_cast<int64_t>(den)};
  PRESENTATION::ModeBoard().Write(notice);
}

bool CAMLDRMUtils::aml_set_drmDevice_active(std::string mode, int fractional_rate,
  const RenderStereoMode stereo_mode, bool active, bool frac_reclock, bool held_notice)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  bool ret = false;
  drmModeModeInfoPtr drmDevicemode = NULL;
  drmModeModeInfo syntheticMode = {};

  // Re-modeset only when the mode STRING actually changes. A full DRM modeset
  // (drmModeAtomicCommit with DRM_MODE_ATOMIC_ALLOW_MODESET) re-trains the HDMI/DV
  // link; forcing it on an already-live mode - e.g. an SDR<->DV switch at an
  // unchanged resolution, which the amdv/VSIF layer performs without a DRM re-clock -
  // makes strict sinks drop to black (the Superman BD-J menu-entry regression).
  // The correct FRAC_RATE_POLICY is still applied here whenever the mode string does
  // change (it is bundled into the modeset commit below), so switching into a
  // resolution always lands on the right 23.976/24.000 clock. We deliberately do NOT
  // re-clock on a frac-only difference at an unchanged mode string: repeated
  // set_display_resolution calls during a disc's pre-menu video arrive at the same
  // "...24hz" string with slightly different reported rates (video 23.976 vs GUI
  // 24.000) and a frac-only re-clock there fires spurious modesets = visible judder
  // on the opening sequence. Mode-string-only matches the pre-rebase fork (smooth).
  // Deliberately NOT gated on upstream's force_mode_switch either: forcing a modeset
  // at an already-live mode string is the BD-J black regression this whole gate fixes.
  // A content start (frac_reclock) does commit its own 1000/1001 rate: the set re-trains
  // once either way, through the forced UPDATE otherwise.
  const int live_fractional_rate =
      frac_reclock ? aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR) : 0;
  const bool frac_only = frac_reclock && m_crtc && m_crtc->mode_valid &&
                         StringUtils::EqualsNoCase(aml_get_drmDevice_mode(), mode) &&
                         live_fractional_rate != fractional_rate;
  const bool mode_switch_required =
      !StringUtils::EqualsNoCase(aml_get_drmDevice_mode(), mode) || frac_only;
  m_fracCommitted = false;

  if (mode_switch_required)
  {
    for (int i = 0; i < m_connector->count_modes; i++)
    {
      std::string connector_mode = static_cast<std::string>(m_connector->modes[i].name);
      if (StringUtils::EqualsNoCase(connector_mode, mode))
      {
        CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - use mode[{:d}]: {}", __FUNCTION__, i, connector_mode);
        drmDevicemode = &m_connector->modes[i];
        break;
      }
    }
  }

  if (drmDevicemode && stereo_mode == RenderStereoMode::HARDWAREBASED)
  {
    syntheticMode = *drmDevicemode;
    syntheticMode.clock       *= 2;
    syntheticMode.vdisplay    += syntheticMode.vtotal;
    syntheticMode.vsync_start += syntheticMode.vtotal;
    syntheticMode.vsync_end   += syntheticMode.vtotal;
    syntheticMode.vtotal      *= 2;
    drmDevicemode = &syntheticMode;
  }

  m_modeHeld = !mode_switch_required;
  if (!mode_switch_required)
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - mode {} is already set", __FUNCTION__, mode);
    // a commit the display never ran (to a disconnected connector) posted its
    // timing anyway; post the timing it runs
    if (held_notice && m_crtc && m_crtc->mode_valid)
      PostModeNotice(m_crtc->mode,
                     aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR) == 1);
    return true;
  }

  if (drmDevicemode != NULL)
  {
    uint32_t mode_blobid = 0;
    drmModeAtomicReqPtr req = drmModeAtomicAlloc();

    if (req)
    {
      set_drmProp(m_connector->connector_id, "CRTC_ID", DRM_MODE_OBJECT_CONNECTOR, m_crtc->crtc_id, req);
      set_drmProp(m_connector->connector_id, "FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR, fractional_rate, req);

      if (drmModeCreatePropertyBlob(m_fd, drmDevicemode, sizeof(*drmDevicemode), &mode_blobid))
      {
        CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to create mode property blob", __FUNCTION__);
        drmModeAtomicFree(req);
        return false;
      }

      set_drmProp(m_crtc->crtc_id, "MODE_ID", DRM_MODE_OBJECT_CRTC, mode_blobid, req);
      set_drmProp(m_crtc->crtc_id, "ACTIVE", DRM_MODE_OBJECT_CRTC, active ? 1 : 0, req);

      if (frac_only)
        CLog::Log(LOGINFO, "CAMLDRMUtils::{} - frac re-clock: {} -> {} (one commit, path MODE_ID)",
                  __FUNCTION__, ModeRate(m_crtc->mode, live_fractional_rate == 1),
                  ModeRate(*drmDevicemode, fractional_rate == 1));
      // the timekeeper takes the new timing from here, never from the kernel mid-commit
      PostModeNotice(*drmDevicemode, fractional_rate == 1);
      ret = !OUTPUT::TestRejectMode(drmDevicemode->name) &&
            drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0;
      if (!ret)
        CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to set drmDevice mode: {}", __FUNCTION__, drmDevicemode->name);
      else
      {
        m_crtc->mode = *drmDevicemode;
        // 5.B3-5: the commit set MODE_ID, so the kernel's CRTC is enabled with this mode
        // (drm_mode_getcrtc's mode_valid); the copy says so too, not the re-init's snapshot
        m_crtc->mode_valid = 1;
      }
      m_fracCommitted = frac_only && ret;
      if (!ret)
      {
        // the live mode runs on; a frac-only re-clock's reply stays a plain failure
        if (frac_only)
          m_modeHeld = true;
        else
          m_setRejected = true;
        if (m_crtc->mode_valid)
          PostModeNotice(m_crtc->mode,
                         aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR) == 1);
      }

      drmModeAtomicFree(req);
      drmModeDestroyPropertyBlob(m_fd, mode_blobid);
    }
    else
      CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to allocate atomic request", __FUNCTION__);
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to find mode {}", __FUNCTION__, mode);

  return ret;
}

bool CAMLDRMUtils::SupportsFormat(drmModePlane *plane, uint32_t format)
{
  for (uint32_t i = 0; i < plane->count_formats; i++)
    if (plane->formats[i] == format)
      return true;

  return false;
}

drmModeAtomicReqPtr CAMLDRMUtils::BuildFlipRequest(uint32_t fb_id)
{
  if (!aml_get_drmDevice_connected())
    return nullptr;

  if (!m_plane || !m_crtc)
    return nullptr;

  drmModeAtomicReqPtr req = drmModeAtomicAlloc();
  if (!req)
    return nullptr;

  set_drmProp(m_plane->plane_id, "FB_ID", DRM_MODE_OBJECT_PLANE , fb_id, req);
  set_drmProp(m_plane->plane_id, "CRTC_ID", DRM_MODE_OBJECT_PLANE , m_crtc->crtc_id, req);
  set_drmProp(m_plane->plane_id, "SRC_X", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "SRC_Y", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "SRC_W", DRM_MODE_OBJECT_PLANE , m_width << 16, req);
  set_drmProp(m_plane->plane_id, "SRC_H", DRM_MODE_OBJECT_PLANE , m_height << 16, req);
  set_drmProp(m_plane->plane_id, "CRTC_X", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "CRTC_Y", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "CRTC_W", DRM_MODE_OBJECT_PLANE , m_ScreenWidth, req);
  set_drmProp(m_plane->plane_id, "CRTC_H", DRM_MODE_OBJECT_PLANE , m_ScreenHeight, req);
  // both planes range 65-128, and osd1 comes up above osd0: swap them
  if (m_overlayActive)
    set_drmProp(m_plane->plane_id, "zpos", DRM_MODE_OBJECT_PLANE, 66, req);
  DISPLAYSTATE::ShadowUiIds(m_plane->plane_id, m_crtc->crtc_id, m_width, m_height, m_ScreenWidth,
                            m_ScreenHeight);
  return req;
}

drmModeAtomicReqPtr CAMLDRMUtils::BuildFlipRequest(const DISPLAYSTATE::DisplayState& state,
                                                   uint32_t fb_id)
{
  // BuildFlipRequest's request, from the published state: the ids and sizes W published
  // after its re-init or commit, never m_plane/m_crtc, which a re-init frees
  if (!state.connected || !state.primaryPlaneId || !state.crtcId)
    return nullptr;

  drmModeAtomicReqPtr req = drmModeAtomicAlloc();
  if (!req)
    return nullptr;

  const uint32_t plane = state.primaryPlaneId;
  set_drmProp(plane, "FB_ID", DRM_MODE_OBJECT_PLANE, fb_id, req);
  set_drmProp(plane, "CRTC_ID", DRM_MODE_OBJECT_PLANE, state.crtcId, req);
  set_drmProp(plane, "SRC_X", DRM_MODE_OBJECT_PLANE, 0, req);
  set_drmProp(plane, "SRC_Y", DRM_MODE_OBJECT_PLANE, 0, req);
  set_drmProp(plane, "SRC_W", DRM_MODE_OBJECT_PLANE, state.uiSrcW << 16, req);
  set_drmProp(plane, "SRC_H", DRM_MODE_OBJECT_PLANE, state.uiSrcH << 16, req);
  set_drmProp(plane, "CRTC_X", DRM_MODE_OBJECT_PLANE, 0, req);
  set_drmProp(plane, "CRTC_Y", DRM_MODE_OBJECT_PLANE, 0, req);
  set_drmProp(plane, "CRTC_W", DRM_MODE_OBJECT_PLANE, state.uiScreenW, req);
  set_drmProp(plane, "CRTC_H", DRM_MODE_OBJECT_PLANE, state.uiScreenH, req);
  // G's own flag (an atomic), not the published copy: G toggles it between publishes
  if (m_overlayActive)
    set_drmProp(plane, "zpos", DRM_MODE_OBJECT_PLANE, 66, req);
  return req;
}

drmModeAtomicReqPtr CAMLDRMUtils::BuildFlipRequestLocked(uint32_t fb_id, int& src_w, int& src_h)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  src_w = m_width;
  src_h = m_height;
  return BuildFlipRequest(fb_id);
}

drmModeAtomicReqPtr CAMLDRMUtils::BuildUiPlaneOffRequestLocked()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  if (!m_plane || !m_crtc)
    return nullptr;
  drmModeAtomicReqPtr req = drmModeAtomicAlloc();
  if (!req)
    return nullptr;
  // X1's measured primary-only disable: the driver takes a disable only with FB, CRTC and
  // both rects zeroed
  for (const char* name : {"FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H", "CRTC_X",
                           "CRTC_Y", "CRTC_W", "CRTC_H"})
    set_drmProp(m_plane->plane_id, name, DRM_MODE_OBJECT_PLANE, 0, req);
  return req;
}

bool CAMLDRMUtils::HasOverlayPlane()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  return m_overlayPlane != nullptr;
}

drmModeAtomicReqPtr CAMLDRMUtils::BuildOverlayRequest(uint32_t fb_id,
                                                      int src_w,
                                                      int src_h,
                                                      bool refused,
                                                      bool activate)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  if (!aml_get_drmDevice_connected() || !m_plane || !m_overlayPlane || !m_crtc || !fb_id)
    return nullptr;

  drmModeAtomicReqPtr req = drmModeAtomicAlloc();
  if (!req)
    return nullptr;

  // GUI flips order the planes from here on
  if (activate)
    m_overlayActive = true;
  const uint32_t id = m_overlayPlane->plane_id;
  set_drmProp(id, "FB_ID", DRM_MODE_OBJECT_PLANE, refused ? 0 : fb_id, req);
  set_drmProp(id, "CRTC_ID", DRM_MODE_OBJECT_PLANE, m_crtc->crtc_id, req);
  set_drmProp(id, "SRC_X", DRM_MODE_OBJECT_PLANE, 0, req);
  set_drmProp(id, "SRC_Y", DRM_MODE_OBJECT_PLANE, 0, req);
  set_drmProp(id, "SRC_W", DRM_MODE_OBJECT_PLANE, src_w << 16, req);
  set_drmProp(id, "SRC_H", DRM_MODE_OBJECT_PLANE, src_h << 16, req);
  set_drmProp(id, "CRTC_X", DRM_MODE_OBJECT_PLANE, 0, req);
  set_drmProp(id, "CRTC_Y", DRM_MODE_OBJECT_PLANE, 0, req);
  set_drmProp(id, "CRTC_W", DRM_MODE_OBJECT_PLANE, m_ScreenWidth, req);
  set_drmProp(id, "CRTC_H", DRM_MODE_OBJECT_PLANE, m_ScreenHeight, req);
  // under the GUI plane, whichever of the two commits first
  set_drmProp(id, "zpos", DRM_MODE_OBJECT_PLANE, 65, req);
  set_drmProp(m_plane->plane_id, "zpos", DRM_MODE_OBJECT_PLANE, 66, req);
  // hidden by a transparent buffer, never by alpha: on S6 an overlay at
  // alpha 0 blacks out the GUI plane over it
  set_drmProp(id, "alpha", DRM_MODE_OBJECT_PLANE, 0xffff, req);
  // blend the way the GUI plane does: its content is produced the same way
  const int blend = get_drmProp(m_plane->plane_id, "pixel blend mode", DRM_MODE_OBJECT_PLANE);
  if (blend >= 0)
    set_drmProp(id, "pixel blend mode", DRM_MODE_OBJECT_PLANE, blend, req);
  return req;
}

drmModeAtomicReqPtr CAMLDRMUtils::BuildOverlayOffRequest(uint32_t primary_fb_id)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  if (!m_overlayPlane || !m_plane || !m_crtc || !primary_fb_id)
    return nullptr;

  // back to the planes' own order
  m_overlayActive = false;
  drmModeAtomicReqPtr req = BuildFlipRequest(primary_fb_id);
  if (!req)
    return nullptr;
  // the driver takes a disable only with FB, CRTC and both rects zeroed
  const uint32_t id = m_overlayPlane->plane_id;
  for (const char* name : {"FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H", "CRTC_X",
                           "CRTC_Y", "CRTC_W", "CRTC_H"})
    set_drmProp(id, name, DRM_MODE_OBJECT_PLANE, 0, req);
  set_drmProp(m_plane->plane_id, "zpos", DRM_MODE_OBJECT_PLANE, 65, req);
  set_drmProp(id, "zpos", DRM_MODE_OBJECT_PLANE, 66, req);
  return req;
}

void CAMLDRMUtils::FlipPage(uint32_t fb_id)
{
  drmModeAtomicReqPtr req = BuildFlipRequest(fb_id);
  if (!req)
    return;

  if (m_inFenceFd != -1)
  {
    set_drmProp(m_crtc->crtc_id, "OUT_FENCE_PTR", DRM_MODE_OBJECT_CRTC , reinterpret_cast<uint64_t>(&m_outFenceFd), req);
    set_drmProp(m_plane->plane_id, "IN_FENCE_FD", DRM_MODE_OBJECT_PLANE , m_inFenceFd, req);
  }

  if (drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_NONBLOCK, NULL))
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to make drmDevice atomic commit", __FUNCTION__);

  if (m_inFenceFd != -1)
  {
    close(m_inFenceFd);
    m_inFenceFd = -1;
  }

  drmModeAtomicFree(req);
}

void CAMLDRMUtils::FlipPage(const DISPLAYSTATE::DisplayState& state, uint32_t fb_id)
{
  drmModeAtomicReqPtr req = BuildFlipRequest(state, fb_id);
  if (!req)
    return;

  if (m_inFenceFd != -1)
  {
    set_drmProp(state.crtcId, "OUT_FENCE_PTR", DRM_MODE_OBJECT_CRTC,
                reinterpret_cast<uint64_t>(&m_outFenceFd), req);
    set_drmProp(state.primaryPlaneId, "IN_FENCE_FD", DRM_MODE_OBJECT_PLANE, m_inFenceFd, req);
  }

  if (drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_NONBLOCK, NULL))
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to make drmDevice atomic commit", __FUNCTION__);

  if (m_inFenceFd != -1)
  {
    close(m_inFenceFd);
    m_inFenceFd = -1;
  }

  drmModeAtomicFree(req);
}

CAMLDisplay::CAMLDisplay()
:  m_amlDRMUtils(new CAMLDRMUtils)
,  m_stereo_mode(RenderStereoMode::UNDEFINED)
{
}

void CAMLDisplay::aml_refresh_display_caps()
{
  // P5-48: read first, so a change landing during the refresh leaves a signature that differs
  m_liveSigAtRefresh = DISPLAYSTATE::ReadLiveSig();
  // built locally so a stream opening during the update cannot see empty caps
  // refresh HDR capabilities
  CHDRCapabilities caps;
  int hdr_cap = m_amlDRMUtils->aml_get_drmProperty("hdr_cap", DRM_MODE_OBJECT_CONNECTOR);
  int dv_cap = m_amlDRMUtils->aml_get_drmProperty("dv_cap", DRM_MODE_OBJECT_CONNECTOR);

  hdr_cap = hdr_cap < 0 ? 0 : hdr_cap;
  dv_cap = dv_cap < 0 ? 0 : dv_cap;

  if (hdr_cap & (HDR10_CAP | SMPTE_ST_2084_CAP))
    caps.SetHDR10();

  if (hdr_cap & HDR10_PLUS_CAP)
    caps.SetHDR10Plus();

  if (hdr_cap & HLG_CAP)
    caps.SetHLG();

  // refresh DV capability
  if (dv_cap)
    caps.SetDolbyVision();

  if (dv_cap & DV_2160p60Hz)
    caps.SetDolbyVision4k60();

  if (dv_cap & DV_RGB_444_8BIT)
    caps.SetDolbyVisionTVLED();

  if (dv_cap & LL_YCbCr_422_12BIT)
    caps.SetDolbyVisionPlayerLED();

  // refresh display widescreen
  bool is_widescreen = true;
  CSysfsPath edid{"/sys/class/amhdmitx/amhdmitx0/edid"};

  if (edid.Exists())
  {
    std::string valstr = edid.Get<std::string>().value_or("");
    size_t pos = valstr.find("Physical size(mm):");
    if (pos != std::string::npos)
    {
      int width_mm = 0, height_mm = 0;
      sscanf(valstr.c_str() + pos, "Physical size(mm): %d x %d", &width_mm, &height_mm);
      if (width_mm > 0 && height_mm > 0)
      {
          float ratio = static_cast<float>(width_mm) / height_mm;
          // 16:9 range (with some tolerance)
          is_widescreen = (ratio > 1.65f) ? 1 : 0;
          CLog::Log(LOGDEBUG, "AMLUtils: display {} wide screen ({}x{}mm)",
            is_widescreen ? "is" : "is not", width_mm, height_mm);
      }
    }
  }

  // refresh 3D capability
  bool support_3d = false;
  CSysfsPath amhdmitx0_support_3d{"/sys/class/amhdmitx/amhdmitx0/support_3d"};
  if (amhdmitx0_support_3d.Exists())
    support_3d = amhdmitx0_support_3d.Get<int>().value_or(0);

  // one section: a fallback reader never sees new HDR caps with the old 3D / widescreen values
  {
    std::unique_lock lock(m_capsMutex);
    m_hdr_caps = caps;
    m_is_widescreen = is_widescreen;
    m_support_3d = support_3d;
  }
}

bool CAMLDisplay::set_native_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
  const RenderStereoMode gui_stereo_mode, bool force_mode_switch, bool hotplug_mode_switch,
  bool frac_reclock, bool restore_commit)
{
  bool result = false;
  // a TV without 3D gets no 3D signal; the GUI is still drawn as the user chose
  const RenderStereoMode stereo_mode =
      aml_display_support_3d() ? gui_stereo_mode : RenderStereoMode::OFF;
  const RenderStereoMode stereoBefore = m_stereo_mode;

  if (aml_get_cpufamily_id() < AML_T7 || aml_get_cpufamily_id() == AML_S4)
  {
    handle_display_stereo_mode(stereo_mode);
    result = set_display_resolution(res, framebuffer_name, force_mode_switch, hotplug_mode_switch,
                                    frac_reclock, restore_commit);
    if (stereo_mode != RenderStereoMode::OFF)
      CSysfsPath("/sys/class/amhdmitx/amhdmitx0/phy", 1);
  }
  else
  {
    if (stereo_mode == RenderStereoMode::HARDWAREBASED ||
        stereo_mode == RenderStereoMode::OFF)
      handle_display_stereo_mode(stereo_mode);
    result = set_display_resolution(res, framebuffer_name, force_mode_switch, hotplug_mode_switch,
                                    frac_reclock, restore_commit);
    if (stereo_mode != RenderStereoMode::HARDWAREBASED &&
        stereo_mode != RenderStereoMode::OFF)
      handle_display_stereo_mode(stereo_mode);
  }

  // a rejected set leaves the live mode with its stereo config
  if (!result && aml_set_rejected() && stereoBefore != RenderStereoMode::UNDEFINED)
    handle_display_stereo_mode(stereoBefore);

  return result;
}

void CAMLDisplay::handle_display_stereo_mode(const RenderStereoMode stereo_mode)
{
  if (m_stereo_mode == RenderStereoMode::UNDEFINED)
  {
    CSysfsPath _kernel_stereo_mode{"/sys/class/amhdmitx/amhdmitx0/stereo_mode"};
    if (_kernel_stereo_mode.Exists())
      m_stereo_mode = static_cast<RenderStereoMode>(
          _kernel_stereo_mode.Get<int>().value_or(static_cast<int>(RenderStereoMode::UNDEFINED)));
  }

  if (m_stereo_mode != stereo_mode)
  {
    std::string command = "3doff";
    switch (stereo_mode)
    {
      case RenderStereoMode::SPLIT_VERTICAL:
        command = "3dlr";
        break;
      case RenderStereoMode::SPLIT_HORIZONTAL:
        command = "3dtb";
        break;
      case RenderStereoMode::HARDWAREBASED:
        command = "3dfp";
        break;
      default:
        // nothing - command is already initialised to "3doff"
        break;
    }

    CLog::Log(LOGDEBUG, "CAMLDisplay::{} setting new mode: {}", __FUNCTION__, command);
    CSysfsPath("/sys/class/amhdmitx/amhdmitx0/config", command);
    m_stereo_mode = stereo_mode;
  }
}

bool CAMLDisplay::set_display_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
  bool force_mode_switch, bool hotplug_mode_switch, bool frac_reclock, bool restore_commit)
{
  std::string mode = res.strId.c_str();
  std::vector<std::string> _mode = StringUtils::Split(mode, ' ');
  std::string mode_options;

  if (_mode.size() > 1)
  {
    mode = _mode[0];
    unsigned int i = 1;
    while(i < (_mode.size() - 1))
    {
      if (i > 1)
        mode_options.append(" ");
      mode_options.append(_mode[i]);
      i++;
    }
    CLog::Log(LOGDEBUG, "CAMLDisplay::{}: try to set mode: {} ({})", __FUNCTION__, mode.c_str(), mode_options.c_str());
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDisplay::{}: try to set mode: {}", __FUNCTION__, mode.c_str());

  return m_amlDRMUtils->aml_set_drmDevice_mode(res, mode, m_stereo_mode, framebuffer_name,
                                               force_mode_switch, hotplug_mode_switch,
                                               frac_reclock, restore_commit);
}

std::string CAMLDisplay::aml_get_boot_vout_mode()
{
  std::string mode = "";

  CSysfsPath cmdline{"/proc/cmdline"};
  if (cmdline.Exists())
  {
    std::vector<std::string> cmdlinestr = StringUtils::Split(cmdline.Get<std::string>().value_or(""), " ");

    for (std::vector<std::string>::const_reverse_iterator item = cmdlinestr.rbegin(); item != cmdlinestr.rend(); ++item)
    {
      std::vector<std::string> itemstr = StringUtils::Split(*item, "=");
      if (itemstr.size() == 2)
      {
        std::string key = itemstr.front();
        std::string value = itemstr.back();
        if (StringUtils::EqualsNoCase(key, "vout"))
        {
          std::vector<std::string> vout = StringUtils::Split(value, ",");
          if (vout.size() > 0)
          {
            mode.assign(vout.front());
            break;
          }
        }
      }
    }
  }

  return mode;
}

int CAMLDisplay::aml_get_boot_frac_rate_policy()
{
  const std::string value = BootCmdlineValue("frac_rate_policy");
  return value == "1" ? 1 : value == "0" ? 0 : -1;
}

std::string CAMLDisplay::aml_get_preferred_mode()
{
  std::string mode = aml_get_boot_vout_mode();

  if (mode.empty())
    mode = m_amlDRMUtils->aml_get_drmDevice_preferred_mode();

  CLog::Log(LOGDEBUG, "CAMLDisplay::{} - preferred mode: {}", __FUNCTION__, mode);

  return mode;
}

bool CAMLDisplay::aml_mode_to_resolution(const char* mode,
                                         RESOLUTION_INFO* res,
                                         std::optional<bool> nativeGuiIn)
{
  int width = 0, height = 0, rrate = 60;
  char smode[2] = { 0 };

  if (!res)
    return false;

  res->iWidth = 0;
  res->iHeight= 0;

  if(!mode)
    return false;

  // 5.B3-7b (H4): W's hotplug job passes GuiInputs' value
  if (!nativeGuiIn && OUTPUT::HotplugJobsOnW())
    MAINCOUPLING("CSettings DISABLEGUISCALING");
  const bool nativeGui = nativeGuiIn ? *nativeGuiIn : CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING);
  std::string fromMode = mode;
  StringUtils::Trim(fromMode);
  // strips, for example, 720p* to 720p
  // the * indicate the 'native' mode of the display
  if (StringUtils::EndsWith(fromMode, "*"))
    fromMode.erase(fromMode.size() - 1);

  if (sscanf(fromMode.c_str(), "%dx%dp%dhz", &width, &height, &rrate) == 3)
  {
    *smode = 'p';
  }
  else if (sscanf(fromMode.c_str(), "%d%1[ip]%dhz", &height, smode, &rrate) >= 2)
  {
    switch (height)
    {
      case 480:
      case 576:
        width = 720;
        break;
      case 720:
        width = 1280;
        break;
      case 1080:
        width = 1920;
        break;
      case 2160:
        width = 3840;
        break;
    }
  }
  else if (sscanf(fromMode.c_str(), "%dcvbs", &height) == 1)
  {
    width = 720;
    *smode = 'i';
    rrate = (height == 576) ? 50 : 60;
  }
  else if (sscanf(fromMode.c_str(), "4k2k%d", &rrate) == 1)
  {
    width = 3840;
    height = 2160;
    *smode = 'p';
  }
  else if (StringUtils::EqualsNoCase(fromMode, "dummy_l"))
  {
    width = 1920;
    height = 1080;
    rrate = 60;
    *smode = 'p';
  }
  else
  {
    return false;
  }

  switch (rrate)
  {
    case 23:
    case 29:
    case 59:
      res->fRefreshRate = FractionalRate(rrate + 1);
      break;
    default:
      res->fRefreshRate = (float)rrate;
      break;
  }

  const bool native = aml_gui_native_for(nativeGui, width, height, res->fRefreshRate);
  res->iWidth  = std::min(native ? width  : (width  <= 1920 ? width  : width  / 2), 3840);
  res->iHeight = std::min(native ? height : (height <= 1080 ? height : height / 2), 2160);
  res->iScreenWidth = width;
  res->iScreenHeight = height;
  res->dwFlags = (*smode == 'p') ? D3DPRESENTFLAG_PROGRESSIVE : D3DPRESENTFLAG_INTERLACED;

  res->bFullScreen   = true;
  res->iSubtitles    = (int)(0.965 * res->iHeight);
  res->fPixelRatio   = 1.0f;

  // Fix pixel ratio when 4:3 resolution is used on wide screen
  const float res_ratio = static_cast<float>(res->iScreenWidth) / res->iScreenHeight;
  if (res_ratio < 1.65f && IsWidescreen())
    res->fPixelRatio = (16.0f / 9.0f) / res_ratio;

  res->strId         = fromMode;
  res->strMode       = StringUtils::Format("{:d}x{:d} @ {:.2f}{} - Full Screen", res->iScreenWidth, res->iScreenHeight, res->fRefreshRate,
    res->dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "");

  if (fromMode.find("FramePacking") != std::string::npos)
  {
    res->iBlanking   = res->iScreenHeight == 1080 ? 45 : 30;
    res->dwFlags |= D3DPRESENTFLAG_MODE3DFP;
  }

  if (fromMode.find("TopBottom") != std::string::npos)
    res->dwFlags |= D3DPRESENTFLAG_MODE3DTB;

  if (fromMode.find("SidebySide") != std::string::npos)
    res->dwFlags |= D3DPRESENTFLAG_MODE3DSBS;

  return res->iWidth > 0 && res->iHeight> 0;
}

bool CAMLDisplay::aml_get_native_resolution(RESOLUTION_INFO* res, std::optional<bool> nativeGui)
{
  std::string mode = m_amlDRMUtils->aml_get_drmDevice_mode();
  bool result = aml_mode_to_resolution(mode.c_str(), res, nativeGui);

  if (m_amlDRMUtils->aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR) == 1)
    res->fRefreshRate = FractionalRate(res->fRefreshRate);

  return result;
}

float CAMLDisplay::aml_committed_refresh(const RESOLUTION_INFO& res, bool& held) const
{
  held = m_amlDRMUtils->aml_get_drmDevice_mode_held();
  if (!held)
    return res.fRefreshRate;
  // the mode's integer rate, divided under FRAC_RATE_POLICY for the families with a 1000/1001
  // variant (as aml_probe_resolutions adds them)
  const float rate = std::round(res.fRefreshRate);
  const bool family = rate == 24.0f || rate == 30.0f || rate == 60.0f;
  return family && m_amlDRMUtils->aml_get_drmProperty("FRAC_RATE_POLICY",
                                                      DRM_MODE_OBJECT_CONNECTOR) == 1
             ? FractionalRate(rate)
             : rate;
}

bool CAMLDisplay::aml_probe_resolutions(std::vector<RESOLUTION_INFO>& resolutions,
                                        std::optional<bool> nativeGui)
{
  std::string valstr, addstr;

  valstr = m_amlDRMUtils->aml_get_drmDevice_modes();

  CSysfsPath vesa{"/flash/vesa.enable"};
  if (vesa.Exists())
  {
    CSysfsPath vesa_cap{"/sys/class/amhdmitx/amhdmitx0/vesa_cap"};
    if (vesa_cap.Exists())
    {
      addstr = vesa_cap.Get<std::string>().value_or("");
      valstr += "\n" + addstr;
    }
  }

  if (aml_display_support_3d())
  {
    CSysfsPath user_dcapfile_3d{CSpecialProtocol::TranslatePath("special://home/userdata/disp_cap_3d")};
    if (!user_dcapfile_3d.Exists())
    {
      CSysfsPath dcapfile3d{"/sys/class/amhdmitx/amhdmitx0/disp_cap_3d"};
      if (dcapfile3d.Exists())
      {
        addstr = dcapfile3d.Get<std::string>().value_or("");
        valstr += "\n" + addstr;
      }
    }
    else
      valstr += "\n" + user_dcapfile_3d.Get<std::string>().value_or("");
  }


  std::vector<std::string> probe_str = StringUtils::Split(valstr, "\n");

  resolutions.clear();
  RESOLUTION_INFO res;
  for (std::vector<std::string>::const_iterator i = probe_str.begin(); i != probe_str.end(); ++i)
  {
    if (((StringUtils::StartsWith(i->c_str(), "4k2k")) && (aml_support_h264_4k2k() > AML_NO_H264_4K2K)) || !(StringUtils::StartsWith(i->c_str(), "4k2k")))
    {
      if (aml_mode_to_resolution(i->c_str(), &res, nativeGui))
      {
        // skip 'dummy_l' resolution when HDMI is connected
        if (StringUtils::EqualsNoCase(i->c_str(), "dummy_l") && resolutions.size() > 0)
          continue;
        else
          resolutions.push_back(res);

        // Add fractional frame rates: 23.976, 29.97 and 59.94 Hz
        switch ((int)res.fRefreshRate)
        {
          case 24:
          case 30:
          case 60:
            res.fRefreshRate = FractionalRate(res.fRefreshRate);
            res.strMode       = StringUtils::Format("{:d}x{:d} @ {:.2f}{} - Full Screen", res.iScreenWidth, res.iScreenHeight, res.fRefreshRate,
              res.dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "");
            resolutions.push_back(res);
            break;
        }
      }
    }
  }
  return resolutions.size() > 0;
}
