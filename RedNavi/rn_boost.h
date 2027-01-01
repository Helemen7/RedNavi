// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// When the graphics clock should come up at once. Left alone, the firmware takes about 40 ms to raise it after a pause, and work that comes in bursts (Geekbench, a page that is laid
// out, a filter) is over by then. The SMU's compute profile has no such ramp, but with it a light periodic load draws 20 to 45 W more, so it is on only while the card is busy without
// a pause. No kernel calls here, for the host test.
#ifndef RN_BOOST_H
#define RN_BOOST_H

#include <stdint.h>

namespace rn_boost {

constexpr uint32_t kSampleUs = 1000;
constexpr uint32_t kWindow = 8;                 // samples, all of them busy. A frame of a 144 Hz application (6.9 ms) that leaves the card a pause of 1 ms does not count
constexpr uint64_t kHoldNs = 300000000ull;      // after the last such stretch
// A game that misses its frames at the automatic clock and has time to spare at the high one would lose a frame each time the clock is let go. When the clock is needed again
// this soon after that, it is held twice as long the next time.
constexpr uint64_t kSoonNs = 100000000ull, kHoldMaxNs = 5000000000ull;

enum class Profile : uint32_t { Automatic = 1u << 0, Compute = 1u << 5 };      // PPSMC_MSG_SetWorkloadMask, WORKLOAD_PPLIB_*_BIT in smu13_driver_if_v13_0_0.h and _7.h

struct Boost {
    uint32_t history = 0;
    uint64_t lastHeavyNs = 0;
    uint64_t holdNs = kHoldNs, releasedNs = 0;
    bool on = false;            // what the card was last told

    // One sample. The profile the card should have now.
    Profile sample(bool busy, uint64_t nowNs) {
        history = ((history << 1) | (busy ? 1u : 0u)) & ((1u << kWindow) - 1);
        const bool heavy = history == (1u << kWindow) - 1;
        if (heavy) lastHeavyNs = nowNs;
        return heavy || (on && nowNs - lastHeavyNs < holdNs) ? Profile::Compute : Profile::Automatic;
    }
    // The card has taken a profile.
    void sent(Profile p, uint64_t nowNs) {
        on = p == Profile::Compute;
        if (!on) releasedNs = nowNs;
        else if (!releasedNs || nowNs - releasedNs > kSoonNs) holdNs = kHoldNs;
        else holdNs = holdNs * 2 < kHoldMaxNs ? holdNs * 2 : kHoldMaxNs;
    }
    // Nothing to follow until the next job: the card has its automatic clock and the last two samples were idle.
    bool done() const { return !on && !(history & 3u); }
};

}      // namespace rn_boost
#endif
