// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Generic display bring-up ordering and fixed inherited-mode query rules.
// Pure C++ with no kernel dependencies so host tests exercise the exact logic.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "navi33_fb.h"

namespace rn_display {

constexpr uint32_t kExpectedUapiVersion = 11;

enum class BringupMode : uint8_t {
    Legacy = 0,          // driver-owned display (RX 7800 XT) or headless default
    OrderedInherit = 1,  // fixed inherited GOP pipe with ordered accelerator -> framebuffer bring-up
};

inline const char *bringupModeName(BringupMode mode) {
    return mode == BringupMode::OrderedInherit ? "ordered-inherit" : "legacy";
}

// Ordered bring-up is explicitly opted into and requires an inherited fixed-mode
// display plus a verified UAPI-compatible graphics queue. Unlike the early bench
// gate, it does not overload rednavi_accel2_delay=90 as an enable switch.
inline bool orderedInheritStart(bool optIn, uint32_t stage, bool inheritMode,
                                bool fixedMode, bool fbReady, bool gfxQueueReady,
                                uint32_t uapiVersion) {
    return optIn && stage >= 3 && inheritMode && fixedMode && fbReady &&
           gfxQueueReady && uapiVersion == kExpectedUapiVersion;
}

// Only a verified single-mode inherited display aliases mode query 0 to mode 1.
// Advertised mode IDs remain one-based; mode setting stays on the caller's path.
inline uint32_t fixedModeQueryAlias(uint32_t requested, bool fixedMode,
                                    uint32_t count, uint32_t currentIndex) {
    if (requested == 0 && fixedMode && count == 1 && currentIndex == 0) return 1;
    return requested;
}

inline bool validFixedMode(const rn_navi33::fb::Mode &mode, uint32_t width,
                           uint32_t height, uint32_t refresh, uint32_t rowBytes) {
    return width != 0 && height != 0 && refresh != 0 &&
           mode.w == width && mode.h == height && mode.refresh == refresh &&
           rowBytes % 4 == 0 && rowBytes / 4 >= width;
}

// Validate a serialized rn_mode wire timing against the single inherited mode.
inline bool wireTiming(const void *raw, size_t len, const rn_navi33::fb::Mode &mode,
                       rn_mode &out) {
    if (!raw || len != sizeof(rn_mode) || !mode.w || !mode.h || !mode.refresh) return false;
    rn_mode m;
    memcpy(&m, raw, sizeof(m));
    rn_navi33::fb::DetailedTiming dt;
    if (!rn_navi33::fb::detailedTimingFromMode(m, mode.w, mode.h, &dt) || !m.hsync || !m.vsync)
        return false;
    const uint64_t pixels = static_cast<uint64_t>(m.htotal) * m.vtotal;
    if (!pixels || (dt.pixelClockHz + pixels / 2) / pixels != mode.refresh) return false;
    out = m;
    return true;
}

enum class MatchAction : uint8_t { Start = 0, Schedule = 1, Wait = 2 };

inline MatchAction matchAction(bool ordered, bool pending, bool released) {
    if (!ordered || released) return MatchAction::Start;
    return pending ? MatchAction::Wait : MatchAction::Schedule;
}

// Per-provider deferred-match gate so multiple GPUs do not share one static flag.
// Safe on overflow or zero provider ID: falls back to immediate MatchAction::Start.
struct MatchGate {
    static constexpr size_t kMaxProviders = 8;
    struct Slot {
        uint64_t providerId;
        uint32_t state;  // 0 idle, 1 scheduling/waiting, 2 released
    };
    Slot slots[kMaxProviders] {};

    Slot *findOrAlloc(uint64_t providerId) {
        if (!providerId) return nullptr;
        for (Slot &s : slots) {
            if (__atomic_load_n(&s.providerId, __ATOMIC_ACQUIRE) == providerId) return &s;
        }
        for (Slot &s : slots) {
            uint64_t empty = 0;
            if (__atomic_compare_exchange_n(&s.providerId, &empty, providerId, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
                empty == providerId) {
                return &s;
            }
        }
        return nullptr;
    }

    MatchAction claim(uint64_t providerId, bool ordered) {
        if (!ordered) return MatchAction::Start;
        Slot *s = findOrAlloc(providerId);
        if (!s) return MatchAction::Start;
        for (;;) {
            uint32_t st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
            const MatchAction act = matchAction(true, st == 1, st == 2);
            if (act != MatchAction::Schedule) return act;
            if (__atomic_compare_exchange_n(&s->state, &st, 1u, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return MatchAction::Schedule;
            }
        }
    }

    void release(uint64_t providerId) {
        if (Slot *s = findOrAlloc(providerId)) {
            __atomic_store_n(&s->state, 2u, __ATOMIC_RELEASE);
        }
    }
};

} // namespace rn_display
