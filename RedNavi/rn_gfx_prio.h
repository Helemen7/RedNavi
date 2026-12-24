// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_RN_GFX_PRIO_H
#define REDNAVI_RN_GFX_PRIO_H

// Pure host-testable display-owner GFX admission & in-flight pacing policy.
//
// Navi 33 exposes a single legacy kernel graphics ring (FIFO) shared across
// WindowServer (displayRoleTask) and all user-space Metal/Vulkan clients.
// Without admission control, a background app with 8-deep frame overlap can
// enqueue 20-40 ms of GPU work ahead of WindowServer's ~0.8 ms 100 Hz
// composite frame, blowing the 10.0 ms VBlank budget.
//
// Policy:
//   1. Display owner submits ALWAYS proceed immediately and signal
//      `displayWaiting` while entering the submit critical section.
//   2. Non-display clients yield briefly (up to kDisplayYieldBudgetMs) while
//      `displayWaiting > 0` so WindowServer never loses queueLock contention.
//   3. While the display owner has been active within kDisplayActiveWindowNs,
//      non-display clients are capped at kNonDisplayMaxInFlight unretired GFX
//      submissions (locally and globally across non-display clients) — enough
//      to keep the GPU 100% busy (1 running + 1 pre-queued) while bounding
//      worst-case FIFO head-of-line delay behind background apps.

#include <stdint.h>

namespace rn_gfx_prio {

constexpr uint64_t kDisplayActiveWindowNs       = 50000000ull; // 50 ms
constexpr uint32_t kNonDisplayMaxInFlight       = 4u;
constexpr uint32_t kGlobalNonDisplayMaxInFlight = 6u;
constexpr uint32_t kDisplayYieldBudgetMs        = 2u;
constexpr uint32_t kThrottleBudgetMs            = 40u;

enum class AdmissionAction : uint8_t {
    Proceed = 0,
    YieldForDisplay,
    ThrottleInFlight,
};

// Computes how many GFX submissions (30-bit ring sequence space, bit 31 = 1,
// bit 30 = 0) remain unretired given the last submitted sequence and current
// fence word. Returns 0 when nothing was submitted or fence has caught up.
inline uint32_t inFlightGfxSeqs(uint32_t submitted, uint32_t completed) {
    if (submitted == 0u) return 0u;
    const uint32_t diff = (submitted - completed) & 0x3fffffffu;
    // A diff >= 0x20000000 means completed is ahead of submitted (or jumped on reset).
    return diff < 0x20000000u ? diff : 0u;
}

inline bool isDisplayRecentlyActive(uint64_t nowNs, uint64_t lastDisplaySubmitNs) {
    if (lastDisplaySubmitNs == 0u || nowNs < lastDisplaySubmitNs) return false;
    return (nowNs - lastDisplaySubmitNs) <= kDisplayActiveWindowNs;
}

inline AdmissionAction decideSubmitAdmission(bool enabled,
                                             bool isDisplayOwner,
                                             bool displayRecentlyActive,
                                             uint32_t displayWaiting,
                                             uint32_t clientInFlight,
                                             uint32_t globalNonDisplayInFlight) {
    if (!enabled || isDisplayOwner) return AdmissionAction::Proceed;
    if (displayWaiting > 0u) return AdmissionAction::YieldForDisplay;
    if (displayRecentlyActive &&
        (clientInFlight >= kNonDisplayMaxInFlight ||
         globalNonDisplayInFlight >= kGlobalNonDisplayMaxInFlight)) {
        return AdmissionAction::ThrottleInFlight;
    }
    return AdmissionAction::Proceed;
}

} // namespace rn_gfx_prio

#endif
