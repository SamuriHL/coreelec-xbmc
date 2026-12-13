/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

/*!
 * @file StereoscopicsManager.cpp
 * @brief This class acts as container for stereoscopic related functions
 */

#include "guilib/IMsgTargetCallback.h"
#include "rendering/RenderSystemTypes.h"
#include "settings/lib/ISettingCallback.h"

#include <atomic>
#include <functional>
#include <stdlib.h>
#include <string>

class CAction;
class CDataCacheCore;
class CGUIWindowManager;
class CSettings;

//! VideoModeToGuiModeMap's GUI mode for a video stereo mode when supports() accepts it, else
//! UNDEFINED; present: the mode is in the map (5.E2-10 9d: shared with the player's 3D target)
RenderStereoMode StereoVideoModeToGuiMode(const std::string& mode,
                                          const std::function<bool(RenderStereoMode)>& supports,
                                          bool* present = nullptr);

enum STEREOSCOPIC_PLAYBACK_MODE
{
  STEREOSCOPIC_PLAYBACK_MODE_ASK,
  STEREOSCOPIC_PLAYBACK_MODE_PREFERRED,
  STEREOSCOPIC_PLAYBACK_MODE_MONO,

  STEREOSCOPIC_PLAYBACK_MODE_IGNORE = 100,
};

class CStereoscopicsManager : public ISettingCallback,
                              public IMsgTargetCallback
{
public:
  CStereoscopicsManager();

  ~CStereoscopicsManager(void) override;

  void Initialize();

  RenderStereoMode GetStereoMode(void) const;
  std::string DetectStereoModeByString(const std::string& needle) const;
  //! reads only the advanced settings: callable without the GUI
  static std::string DetectStereoModeByPath(const std::string& needle);
  std::string GetLabelForStereoMode(const RenderStereoMode mode) const;

  void SetStereoMode(const RenderStereoMode mode);

  static const char* ConvertGuiStereoModeToString(const RenderStereoMode mode);
  RenderStereoMode GetStereoModeByUser() { return m_stereoModeSetByUser; };
  /**
   * @brief Converts a stereoscopics related action/command from Builtins and JsonRPC into the according cAction ID.
   * @param command The command/action
   * @param parameter The parameter of the command
   * @return The integer of the according cAction or -1 if not valid
   */
  static CAction ConvertActionCommandToAction(const std::string &command, const std::string &parameter);
  static std::string NormalizeStereoMode(const std::string &mode);

  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;
  void OnStreamChange();
  bool OnMessage(CGUIMessage &message) override;
  /*!
   * @brief Handle 3D specific cActions
   * @param action The action to process
   * @return True if action could be handled, false otherwise.
   */
  bool OnAction(const CAction &action);
  //! bluray #15 B3: the "ask" 3D dialog is open (any thread, lock free)
  bool IsAskOpen() const { return m_askOpen.load(); }
  //! bluray #15 B3: "ask" dialogs closed without a choice so far
  unsigned int AskDeclines() const { return m_askDeclines.load(); }

private:
  RenderStereoMode GetNextSupportedStereoMode(const RenderStereoMode currentMode,
                                              int step = 1) const;
  RenderStereoMode GetStereoModeByUserChoice() const;
  RenderStereoMode GetStereoModeOfPlayingVideo(void) const;
  RenderStereoMode GetPreferredPlaybackMode(void) const;
  std::string GetVideoStereoMode() const;
  bool IsVideoStereoscopic() const;

  void SetStereoModeByUser(const RenderStereoMode mode);

  void Notify();
  //! off main: publish, then Notify, on main (the publish off main waits for main's tick)
  void PostNotify(const char* why);
  void ApplyStereoMode(const RenderStereoMode mode, bool notify = true);
  void OnPlaybackStopped(void);

  /**
   * @brief will convert a string representation into a GUI stereo mode
   * @param mode The string to convert
   * @return RenderStereoMode::UNDEFINED if not found, otherwise the according int of the RenderStereoMode enum
   */
  static RenderStereoMode ConvertStringToGuiStereoMode(const std::string& mode);
  static RenderStereoMode ConvertVideoToGuiStereoMode(const std::string& mode);

  // Construction parameters
  std::shared_ptr<CSettings> m_settings;

  // Stereoscopic parameters
  RenderStereoMode m_stereoModeSetByUser;
  //! bumped at each playback stop: a Notify posted before the stop is dropped
  std::atomic<unsigned int> m_playbackEpoch{0};
  std::atomic_bool m_askOpen{false};
  std::atomic<unsigned int> m_askDeclines{0};
  RenderStereoMode m_lastStereoModeSetByUser;
};
