set(SOURCES WinSystemAmlogic.cpp
            VideoSyncAML.cpp
            VideoSyncTimeline.cpp
            AMLDisplay.cpp
            Timekeeper.cpp
            AudioFollower.cpp
            WireClassProbe.cpp
            OutputWorker.cpp
            SettingsMirror.cpp
            ThreadRole.cpp
            DisplayState.cpp
            GraphicsRegime.cpp
            GraphicsTick.cpp
            GuiSnapshot.cpp)

set(HEADERS WinSystemAmlogic.h
            VideoSyncAML.h
            VideoSyncTimeline.h
            AMLDisplay.h
            Timekeeper.h
            AudioFollower.h
            WireClassProbe.h
            OutputWorker.h
            SettingsMirror.h
            ThreadRole.h
            DisplayState.h
            GraphicsRegime.h
            GraphicsTick.h
            GuiSnapshot.h
            LockWait.h
            Seqlock.h)

if(TARGET ${APP_NAME_LC}::OpenGLES)
  list(APPEND SOURCES WinSystemAmlogicGLESContext.cpp
                      GraphicsPlaneAML.cpp
                      ScreenshotSurfaceAML.cpp
                      GraphicsRasterAML.cpp)
  if(RP_TEST_HOOKS)
    list(APPEND SOURCES GraphicsSelfTestAML.cpp)
  endif()
  list(APPEND HEADERS WinSystemAmlogicGLESContext.h
                      GraphicsPlaneAML.h
                      ScreenshotSurfaceAML.h
                      GraphicsRasterAML.h)
endif()

core_add_library(windowing_Amlogic)
