/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <optional>

#include <sched.h>

/*!
 * \brief Keeps the GUI thread on the fast cores of a big.LITTLE SoC
 *
 * The GUI thread idles between key presses, so the scheduler parks it on a slow core and the next
 * frames miss their refresh. Does nothing where fewer than two cores are faster than the rest.
 */
namespace GUITHREADCORES
{
//! \brief Pin the calling thread. Threads it started before keep all cores.
void Pin();

//! \brief Main loop: pin again after the fast cores were offline (the kernel widens the mask then)
void Maintain();

//! \brief The mask a CThread started by the calling thread has to take back, if it is the pinned one
std::optional<cpu_set_t> ChildMask();
} // namespace GUITHREADCORES
