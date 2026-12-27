// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors

// Waiting for a register: docs/CODING_RULES.md, "Every wait ends at a point in time" and "0xffffffff is a missing device".
// The clock and the pause come in as a type, so the paths a healthy card never takes run in tests/host/wait_test.cpp.
#ifndef RN_WAIT_H
#define RN_WAIT_H

#include <rn/core.h>
#ifdef KERNEL
#include <kern/clock.h>
#endif

namespace rn {

// What a read returns when nothing answers on the bus.
constexpr bool gone(uint32_t v) { return v == 0xffffffffu; }

#ifdef KERNEL
struct SleepClock {
    static uint64_t nowNs() { uint64_t t = 0, ns = 0; clock_get_uptime(&t); absolutetime_to_nanoseconds(t, &ns); return ns; }
    static void pause() { IOSleep(1); }
};
#endif

// The value that satisfied `done`, kIOReturnTimeout, or kIOReturnNoDevice as soon as a read says the device is gone.
// The clock is read before the register: a thread that was away past the end still looks once more before it gives up.
template <typename Clock, typename Read, typename Done> Result<uint32_t> waitUntil(uint32_t ms, Read read, Done done) {
    const uint64_t end = Clock::nowNs() + static_cast<uint64_t>(ms) * 1000000u;
    for (;;) {
        const bool last = Clock::nowNs() >= end;
        const uint32_t v = read();
        if (gone(v)) return Err{kIOReturnNoDevice};
        if (done(v)) return v;
        if (last) return Err{kIOReturnTimeout};
        Clock::pause();
    }
}

template <typename Clock, typename Read> Result<uint32_t> waitBits(uint32_t ms, Read read, uint32_t mask, uint32_t want) {
    return waitUntil<Clock>(ms, read, [=](uint32_t v) { return (v & mask) == want; });
}

}

#endif
