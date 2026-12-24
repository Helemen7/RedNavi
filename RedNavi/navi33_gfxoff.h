// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host-testable Navi 33 SMU 13.0.7 idle GFXOFF reference controller,
// exponential-backoff SMU mailbox recovery (replacing permanent quarantine on
// a single transient timeout), and admin PPT limit validation.
#ifndef REDNAVI_NAVI33_GFXOFF_H
#define REDNAVI_NAVI33_GFXOFF_H

#include <stdint.h>

namespace rn_navi33 { namespace power {

enum class GfxOffAction : uint8_t {
    None = 0,
    SendDisallow,
    SendAllow,
};

// Refcounted idle GFXOFF controller (opt-in via rednavi_navi33_gfxoff=1).
// Prevents GPU power-gating while any submission or register-critical display/MMIO
// operation is active, then enters GFXOFF after `hysteresisNs` of unbroken idleness.
struct GfxOffController {
    static constexpr uint64_t kDefaultHysteresisNs = 100ull * 1000000ull; // 100 ms

    bool enabled = false;
    bool gfxoffAllowed = false; // starts Disallowed after boot DisallowGfxOff
    uint32_t activeRefs = 0u;
    uint64_t idleSinceNs = 0ull;
    uint64_t hysteresisNs = kDefaultHysteresisNs;
    uint32_t allowCount = 0u;
    uint32_t disallowCount = 0u;

    void init(bool enable, uint64_t hystNs = kDefaultHysteresisNs) {
        enabled = enable;
        gfxoffAllowed = false;
        activeRefs = 0u;
        idleSinceNs = 0ull;
        hysteresisNs = hystNs ? hystNs : kDefaultHysteresisNs;
        allowCount = 0u;
        disallowCount = 0u;
    }

    GfxOffAction acquire() {
        activeRefs++;
        idleSinceNs = 0ull;
        if (enabled && gfxoffAllowed) {
            gfxoffAllowed = false;
            disallowCount++;
            return GfxOffAction::SendDisallow;
        }
        return GfxOffAction::None;
    }

    void release(uint64_t nowNs, uint32_t count = 1u) {
        activeRefs = count < activeRefs ? activeRefs - count : 0u;
        if (activeRefs == 0u) idleSinceNs = nowNs;
    }

    GfxOffAction tick(uint64_t nowNs) {
        if (!enabled || gfxoffAllowed || activeRefs != 0u || idleSinceNs == 0ull)
            return GfxOffAction::None;
        if (nowNs >= idleSinceNs && (nowNs - idleSinceNs) >= hysteresisNs) {
            gfxoffAllowed = true;
            allowCount++;
            return GfxOffAction::SendAllow;
        }
        return GfxOffAction::None;
    }

    GfxOffAction forceDisallow() {
        idleSinceNs = 0ull;
        if (gfxoffAllowed) {
            gfxoffAllowed = false;
            disallowCount++;
            return GfxOffAction::SendDisallow;
        }
        return GfxOffAction::None;
    }
};

// Exponential-backoff recovery for transient SMU 13.0.7 mailbox timeouts.
// Replaces permanent quarantine-until-reboot on a single timeout: backs off
// 2s -> 4s -> 8s -> 16s -> 32s, resetting on any clean response, and only
// enters hard quarantine after kHardQuarantineFailures consecutive timeouts.
struct SmuBackoff {
    static constexpr uint32_t kHardQuarantineFailures = 5u;
    static constexpr uint64_t kBaseDelayNs = 2000ull * 1000000ull; // 2 s
    static constexpr uint64_t kMaxDelayNs = 60000ull * 1000000ull; // 60 s

    uint32_t consecutiveTimeouts = 0u;
    uint32_t recoveries = 0u;
    uint64_t blockedUntilNs = 0ull;
    bool hardQuarantined = false;

    bool mayRetry(uint64_t nowNs) const {
        if (hardQuarantined) return false;
        return nowNs >= blockedUntilNs;
    }

    void recordSuccess() {
        if (consecutiveTimeouts > 0u) recoveries++;
        consecutiveTimeouts = 0u;
        blockedUntilNs = 0ull;
        hardQuarantined = false;
    }

    void recordTimeout(uint64_t nowNs) {
        consecutiveTimeouts++;
        if (consecutiveTimeouts >= kHardQuarantineFailures) {
            hardQuarantined = true;
            blockedUntilNs = ~0ull;
            return;
        }
        uint64_t delay = kBaseDelayNs << (consecutiveTimeouts - 1u);
        if (delay > kMaxDelayNs) delay = kMaxDelayNs;
        blockedUntilNs = nowNs + delay;
    }
};

// Validate an admin-requested PPT power limit (Watts) against the PPTable AC baseline.
// Allows [50%, 115%] of defaultAcW, clamped to [50W, maxCapW] (defaults match RX 7600 220W cap;
// callers for higher-TBP cards such as RX 7800 XT pass a per-ASIC cap and baseline).
inline bool validatePptLimitW(uint32_t requestedW, uint32_t defaultAcW, uint32_t *clampedOut = nullptr,
                              uint32_t maxCapW = 220u, uint32_t defaultFallbackW = 165u) {
    if (!requestedW) return false;
    const uint32_t base = (defaultAcW >= 80u && defaultAcW <= maxCapW + 30u) ? defaultAcW : defaultFallbackW;
    uint32_t minW = base / 2u;
    if (minW < 50u) minW = 50u;
    uint32_t maxW = (base * 115u) / 100u;
    if (maxW > maxCapW) maxW = maxCapW;
    if (requestedW < minW || requestedW > maxW) return false;
    if (clampedOut) *clampedOut = requestedW;
    return true;
}

}} // namespace rn_navi33::power
#endif
