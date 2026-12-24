// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace rn_fb_attr {

// kIOWindowServerActiveAttribute ('wsrv') state encoding:
// Low 4 bits: 0 Unaccelerated, 1 Accelerated, 2 From_Accelerated,
// 3 To_Accelerated, 4 Sleep, 5 DriverOpen.
// Flag bits: 0x10 Transactional, 0x100 DeferStart, 0x200 DeferEnd,
// 0x400 NonConsoleDevice.
constexpr uint32_t kWsaaStateMask = 0xfu;
constexpr uint32_t kWsaaMaxState = 5u;
constexpr uint32_t kWsaaValidFlags = 0x710u;
constexpr uint32_t kWsaaUnaccelerated = 0u;
constexpr uint32_t kWsaaSleep = 4u;

struct State {
    bool displayAwake {true};
    bool wsActive {false};
    bool wsActiveSet {false};
    uintptr_t lastWsaaValue {0};

    // Returns true if the attribute value is well-formed and applied.
    bool setWindowServerActive(uintptr_t value) {
        const uint32_t state = static_cast<uint32_t>(value & kWsaaStateMask);
        const uint32_t flags = static_cast<uint32_t>(value & ~static_cast<uintptr_t>(kWsaaStateMask));
        if (value > 0xffffffffull || state > kWsaaMaxState || (flags & ~kWsaaValidFlags) != 0u)
            return false;
        lastWsaaValue = value;
        wsActiveSet = true;
        wsActive = displayAwake && state != kWsaaUnaccelerated && state != kWsaaSleep;
        return true;
    }

    void setPower(bool awake) {
        displayAwake = awake;
        if (!awake) wsActive = false;
    }

    uintptr_t windowServerActiveValue() const {
        return (displayAwake && wsActive) ? 1u : 0u;
    }
};

} // namespace rn_fb_attr
