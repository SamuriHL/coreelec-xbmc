set(SOURCES Event.cpp
            Thread.cpp
            Timer.cpp)

set(HEADERS Condition.h
            CriticalSection.h
            Event.h
            Lockables.h
            SharedSection.h
            SingleLock.h
            SystemClock.h
            Thread.h
            Timer.h
            IThreadImpl.h
            IRunnable.h)

if(TARGET ${APP_NAME_LC}::AML)
  list(APPEND SOURCES GuiThreadCores.cpp)
  list(APPEND HEADERS GuiThreadCores.h)
endif()

core_add_library(threads)
