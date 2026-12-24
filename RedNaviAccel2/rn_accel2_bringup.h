// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host-testable display bring-up scheduler for RedNaviAccel2.
// Prevents boot-time splashscreen deadlocks / lost wakeups when AMDRedNaviFB
// attaches before RedNaviAccel2::start() completes or when additional heads
// arrive after the initial bring-up pass.

#ifndef REDNAVI_RN_ACCEL2_BRINGUP_H
#define REDNAVI_RN_ACCEL2_BRINGUP_H

#include <stdint.h>

namespace rn_accel2 {

struct BringUpState {
    bool started = false;
    bool scheduled = false;
    bool running = false;
    bool baseDone = false;       // registerService / attachGraphicsControl / headless path completed
    uint32_t registeredMask = 0; // bit i set when framebuffer head i is registered
    uint32_t broughtUpMask = 0;  // bit i set once head i has been powered on in the display machine

    void markStarted() { started = true; }

    void noteHeadRegistered(uint32_t index) {
        if (index < 32u) registeredMask |= (1u << index);
    }

    bool needsWork(bool headless) const {
        if (!started) return false;
        if (headless) return !baseDone;
        if (registeredMask == 0u) return false;
        return !baseDone || ((registeredMask & ~broughtUpMask) != 0u);
    }

    // Returns true if the caller should schedule the async bring-up thread_call now.
    bool trySchedule(bool headless) {
        if (scheduled || running || !needsWork(headless)) return false;
        scheduled = true;
        return true;
    }

    // Called at the start of the async bring-up callback. Returns the bitmask of
    // registered heads that still need display-machine power-on.
    uint32_t beginRun() {
        scheduled = false;
        running = true;
        return registeredMask & ~broughtUpMask;
    }

    // Called at the end of the async bring-up callback. Records completed heads
    // and returns true if new work arrived concurrently and another pass must
    // be scheduled immediately.
    bool finishRun(uint32_t completedMask, bool headless) {
        running = false;
        baseDone = true;
        broughtUpMask |= completedMask;
        if (needsWork(headless)) {
            scheduled = true;
            return true;
        }
        return false;
    }
};

} // namespace rn_accel2

#endif
