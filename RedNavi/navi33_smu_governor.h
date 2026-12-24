// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_NAVI33_SMU_GOVERNOR_H
#define REDNAVI_NAVI33_SMU_GOVERNOR_H

// Host-portable dynamic GFXCLK soft-max governor for Navi 33 SMU 13.0.7.
// Scales GFXCLK soft-max up rapidly on GPU submission load and steps down
// conservatively with projected-load anti-oscillation hysteresis so desktop
// compositing stays responsive while idle/light periods remain cool and quiet.

#include <stddef.h>
#include <stdint.h>

namespace rn_navi33 {
namespace smu_governor {

constexpr uint32_t kTickMs = 20u;
constexpr uint32_t kMaxTiers = 6u;
constexpr uint32_t kDefaultHwMinMhz = 255u;
constexpr uint32_t kDefaultHwMaxMhz = 2900u;
constexpr uint32_t kDefaultFloorMhz = 300u;

// Upward scaling thresholds (% GPU busy duty cycle in tick window).
constexpr uint32_t kJumpMaxBusyPct = 80u;
constexpr uint32_t kStepUpTwoBusyPct = 62u;
constexpr uint32_t kStepUpOneBusyPct = 45u;
constexpr uint32_t kHotUpBusyPct = 60u;

// Interactive desktop wakeup boost: avoids spending active 100 Hz desktop
// compositing/scrolling capped at 300-1000 MHz while keeping idle at floor.
// Scaled for 20 ms ticks (2 submits = 100 Hz; ignores 1 Hz single-frame blink).
constexpr uint32_t kInteractiveDesktopMhz = 1500u;
constexpr uint32_t kInteractiveBurstSubmits = 2u;
constexpr uint32_t kInteractiveBurstBusyPct = 10u;
constexpr uint32_t kHeavyBurstSubmits = 6u;
constexpr uint32_t kHeavyBurstBusyPct = 15u;
constexpr uint32_t kFloorWakeBusyPct = 20u;

// Downward anti-oscillation and hot-zone hysteresis thresholds
// (scaled for 20 ms ticks to preserve 0.5-1.5 s wall-clock hysteresis
// while cutting hot-tier entry latency to 40 ms).
constexpr uint32_t kDownThresholdPct = 36u;
constexpr uint32_t kDownProjectedMaxPct = 52u;
constexpr uint32_t kDownHoldTicks = 75u;
constexpr uint32_t kHotDownThresholdPct = 45u;
constexpr uint32_t kHotDownHoldTicks = 25u;
constexpr uint32_t kIdleFastDownTicks = 50u;
constexpr uint32_t kHotTierMhz = 1900u;
constexpr uint32_t kHotUpHoldTicks = 2u;

// Adaptive load smoothing (time-aware Q16 EWMA) and ping-pong dwell damping.
// Filters single-tick 20 ms spikes and repeating sawtooth oscillation while keeping
// genuine sustained steps and emergency thermal drops responsive.
constexpr int64_t kSmoothQ16Scale = 65536;
constexpr int64_t kSmoothMaxQ16 = 100 * kSmoothQ16Scale;
constexpr int64_t kSmoothDeadbandQ16 = 3 * kSmoothQ16Scale; // +/- 3% crossing deadband
constexpr uint64_t kSmoothMaxDtUs = 200000ull;
constexpr uint64_t kSmoothTauMinUs = 100000ull;  // snappy tracking on sustained steps
constexpr uint64_t kSmoothTauMaxUs = 1600000ull; // heavy damping on alternating jitter
constexpr uint64_t kSmoothOscTauUs = 3000000ull;
constexpr uint64_t kSmoothSameSideFastUs = 1200000ull;
constexpr int64_t kSmoothOscIncQ16 = 16384;      // +0.25 per reversal (0..65536)
constexpr int64_t kSmoothOscDeadQ16 = 16384;     // ignore a single isolated spike return
constexpr uint32_t kMaxOscHoldBoost = 3u;
constexpr uint32_t kPingPongWindowTicks = 150u;  // 3.0 s window for down->up bounce detection
constexpr uint32_t kOscDecayTicks = 500u;        // 10.0 s steady hold reduces dwell boost

// Hotspot thermal protection thresholds (degrees C; 0 disables thermal feedback). These are the
// fallback values for a card whose PPTable was not read; they sit far below what the card allows.
constexpr uint32_t kThermalHotBlockC = 75u;
constexpr uint32_t kThermalStepDownC = 85u;
constexpr uint32_t kThermalEmergencyC = 92u;
constexpr uint32_t kThermalHoldTicks = 25u;

// Margins below the hotspot limit of the PPTable when it is known. The firmware runs the fan
// towards its own target (89 C on the RX 7600) and throttles at the limit (110 C); a host
// governor that refuses the upper clocks at 75 C keeps the fan at its minimum and the card at
// half speed under any sustained load (measured 2026-12-05: 2900 MHz for a few seconds, then
// 1500 MHz at 80 C with the fan at 15 %). The margins leave the last degrees to the firmware.
constexpr uint32_t kThermalLimitMinC = 80u;
constexpr uint32_t kThermalLimitMaxC = 125u;
constexpr uint32_t kThermalEmergencyMarginC = 5u;
constexpr uint32_t kThermalStepDownMarginC = 10u;
constexpr uint32_t kThermalHotBlockMarginC = 15u;
constexpr uint32_t kThermalFanTargetHeadroomC = 3u;

struct ThermalLimits {
    uint32_t hotBlockC = kThermalHotBlockC;
    uint32_t stepDownC = kThermalStepDownC;
    uint32_t emergencyC = kThermalEmergencyC;
    bool fromPptable = false;
};

/** Thermal thresholds from the hotspot limit and the fan target of the PPTable (0: unknown). */
inline ThermalLimits deriveThermalLimits(uint32_t pptableHotspotLimitC, uint32_t fanTargetHotspotC) {
    ThermalLimits t{};
    if (pptableHotspotLimitC < kThermalLimitMinC || pptableHotspotLimitC > kThermalLimitMaxC) return t;
    t.emergencyC = pptableHotspotLimitC - kThermalEmergencyMarginC;
    t.stepDownC = pptableHotspotLimitC - kThermalStepDownMarginC;
    t.hotBlockC = pptableHotspotLimitC - kThermalHotBlockMarginC;
    // The upper clocks must stay reachable while the fan is still working towards its target.
    if (fanTargetHotspotC != 0u && fanTargetHotspotC < t.stepDownC &&
        t.hotBlockC < fanTargetHotspotC + kThermalFanTargetHeadroomC) {
        t.hotBlockC = fanTargetHotspotC + kThermalFanTargetHeadroomC;
        if (t.hotBlockC >= t.stepDownC) t.hotBlockC = t.stepDownC - 1u;
    }
    t.fromPptable = true;
    return t;
}

struct Config {
    bool startEnabled = false;
    bool thermalOnlyCap = false; // keep SoftMax uncapped at ceilMhz unless thermally constrained (gov=2)
    uint32_t hwMinMhz = kDefaultHwMinMhz;
    uint32_t hwMaxMhz = kDefaultHwMaxMhz;
    uint32_t floorMhz = kDefaultFloorMhz;
    uint32_t ceilMhz = 0u; // 0 = hwMaxMhz
    ThermalLimits thermal{};
};

struct Sample {
    uint64_t dtNs = 0u;
    uint64_t busyNs = 0u;
    uint32_t submits = 0u;
    uint32_t eops = 0u;
    uint64_t submitDwords = 0u;
    uint32_t hotspotTempC = 0u; // 0 = unavailable / ignored
    bool wakeBurst = false;     // true when woken immediately on burst submit while capped
};

struct State {
    bool initialized = false;
    bool enabled = false;
    bool thermalOnlyCap = false;
    bool softMinSynced = false;

    uint32_t hwMinMhz = kDefaultHwMinMhz;
    uint32_t hwMaxMhz = kDefaultHwMaxMhz;
    uint32_t floorMhz = kDefaultFloorMhz;
    uint32_t ceilMhz = kDefaultHwMaxMhz;

    uint32_t tiers[kMaxTiers]{};
    uint32_t tierCount = 0u;
    uint32_t currentTier = 0u;

    uint32_t appliedMinMhz = 0u;
    uint32_t appliedMaxMhz = 0u;
    uint32_t lastTargetMhz = 0u;
    uint32_t lastBusyPct = 0u;
    uint32_t lastSubmits = 0u;
    uint32_t lastEops = 0u;
    uint64_t lastDwords = 0u;
    uint32_t lastHotspotTempC = 0u;

    uint32_t downHoldCount = 0u;
    uint32_t idleCount = 0u;
    uint32_t hotUpHoldCount = 0u;
    uint32_t thermalHoldCount = 0u;
    uint32_t transitions = 0u;
    uint32_t smuErrors = 0u;

    // Adaptive smoothing and ping-pong dwell state.
    bool smoothInitialized = false;
    int64_t smoothBusyQ16 = 0;
    int64_t oscQ16 = 0;
    int64_t sameSideUs = 0;
    int8_t lastSign = 0;
    uint32_t smoothBusyPct = 0u;
    uint32_t oscPct = 0u;
    uint32_t oscHoldBoost = 0u;
    uint32_t ticksSinceDown = kPingPongWindowTicks + 1u;
    uint32_t lastDownFromTier = kMaxTiers;
    uint32_t steadyTicks = 0u;

    ThermalLimits thermal{};
};

struct Decision {
    bool shouldApply = false;
    bool syncSoftMin = false;
    uint32_t targetMinMhz = 0u;
    uint32_t targetMaxMhz = 0u;
    uint32_t newTier = 0u;
    uint32_t busyPct = 0u;
};

namespace detail {

inline uint32_t clampU32(uint32_t v, uint32_t lo, uint32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline void buildTierTable(State &s, uint32_t reqFloorMhz, uint32_t reqCeilMhz) {
    const uint32_t floorRaw = (reqFloorMhz != 0u) ? reqFloorMhz : kDefaultFloorMhz;
    const uint32_t ceilRaw = (reqCeilMhz != 0u) ? reqCeilMhz : s.hwMaxMhz;

    s.floorMhz = clampU32(floorRaw, s.hwMinMhz, s.hwMaxMhz);
    s.ceilMhz = clampU32(ceilRaw, s.hwMinMhz, s.hwMaxMhz);
    if (s.ceilMhz < s.floorMhz) s.ceilMhz = s.floorMhz;

    static constexpr uint32_t kDefaultTiers[kMaxTiers] = {
        300u, 600u, 1000u, 1500u, 2100u, 2900u
    };

    uint32_t count = 0u;
    s.tiers[count++] = s.floorMhz;
    if (s.ceilMhz > s.floorMhz) {
        for (uint32_t i = 0u; i < kMaxTiers; ++i) {
            const uint32_t cand = kDefaultTiers[i];
            if (cand <= s.floorMhz || cand >= s.ceilMhz) continue;
            if (count + 1u >= kMaxTiers) break;
            s.tiers[count++] = cand;
        }
        s.tiers[count++] = s.ceilMhz;
    }
    s.tierCount = count;
}

inline uint32_t computeBusyPct(const Sample &sample) {
    const uint64_t dtUs = sample.dtNs / 1000ull;
    uint32_t busyPct = 0u;
    if (dtUs > 0ull) {
        uint64_t busyUs = sample.busyNs / 1000ull;
        if (busyUs > dtUs) busyUs = dtUs;
        busyPct = static_cast<uint32_t>((busyUs * 100ull) / dtUs);
        if (busyPct > 100u) busyPct = 100u;
    }
    // Fallback heuristic only when EOP interrupts are unavailable/quiet while work was submitted.
    if (sample.submits > 0u && sample.eops == 0u && busyPct == 0u) {
        if (sample.submitDwords >= 40000ull) return 90u;
        if (sample.submitDwords >= 12000ull) return 60u;
        if (sample.submitDwords >= 2000ull) return 30u;
    }
    return busyPct;
}

inline uint32_t updateAdaptiveBusy(State &s, uint32_t rawBusyPct, uint64_t dtNs) {
    const uint32_t clampedRaw = (rawBusyPct > 100u) ? 100u : rawBusyPct;
    const int64_t rawQ16 = static_cast<int64_t>(clampedRaw) * kSmoothQ16Scale;
    uint64_t dtUs = (dtNs > 0ull) ? (dtNs / 1000ull) : (static_cast<uint64_t>(kTickMs) * 1000ull);
    if (dtUs == 0ull) dtUs = 1ull;
    if (dtUs > kSmoothMaxDtUs) dtUs = kSmoothMaxDtUs;

    if (!s.smoothInitialized) {
        s.smoothBusyQ16 = rawQ16;
        s.smoothInitialized = true;
        s.oscQ16 = 0;
        s.sameSideUs = 0;
        s.lastSign = 0;
        s.smoothBusyPct = clampedRaw;
        s.oscPct = 0u;
        return clampedRaw;
    }

    const int64_t err = rawQ16 - s.smoothBusyQ16;
    const int8_t sign = (err > kSmoothDeadbandQ16) ? 1 : ((err < -kSmoothDeadbandQ16) ? -1 : 0);
    if (sign != 0 && s.lastSign != 0 && sign != s.lastSign) {
        s.oscQ16 += kSmoothOscIncQ16;
        if (s.oscQ16 > kSmoothQ16Scale) s.oscQ16 = kSmoothQ16Scale;
        s.lastSign = sign;
        s.sameSideUs = 0;
    } else {
        if (sign != 0) s.lastSign = sign;
        s.sameSideUs += static_cast<int64_t>(dtUs);
        if (s.sameSideUs > 10000000) s.sameSideUs = 10000000;
        const uint64_t effOscTauUs = (s.sameSideUs >= static_cast<int64_t>(kSmoothSameSideFastUs))
            ? (kSmoothOscTauUs / 8ull)
            : kSmoothOscTauUs;
        int64_t decay = static_cast<int64_t>((static_cast<uint64_t>(s.oscQ16) * dtUs) / (effOscTauUs + dtUs));
        if (decay == 0 && s.oscQ16 > 0 && s.sameSideUs >= static_cast<int64_t>(kSmoothSameSideFastUs)) decay = 1;
        s.oscQ16 -= decay;
        if (s.oscQ16 < 0) s.oscQ16 = 0;
    }

    uint64_t tauUs = kSmoothTauMinUs;
    if (s.oscQ16 > kSmoothOscDeadQ16) {
        const uint64_t effOsc = static_cast<uint64_t>(s.oscQ16 - kSmoothOscDeadQ16);
        const uint64_t span = static_cast<uint64_t>(kSmoothQ16Scale - kSmoothOscDeadQ16);
        tauUs = kSmoothTauMinUs + ((kSmoothTauMaxUs - kSmoothTauMinUs) * effOsc) / span;
    }
    int64_t stepQ16 = (err * static_cast<int64_t>(dtUs)) / static_cast<int64_t>(tauUs + dtUs);
    if (stepQ16 == 0 && err != 0) stepQ16 = (err > 0) ? 1 : -1;
    s.smoothBusyQ16 += stepQ16;
    if (s.smoothBusyQ16 < 0) s.smoothBusyQ16 = 0;
    if (s.smoothBusyQ16 > kSmoothMaxQ16) s.smoothBusyQ16 = kSmoothMaxQ16;

    int64_t pct = (s.smoothBusyQ16 + (kSmoothQ16Scale / 2)) / kSmoothQ16Scale;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s.smoothBusyPct = static_cast<uint32_t>(pct);
    s.oscPct = static_cast<uint32_t>((s.oscQ16 * 100 + (kSmoothQ16Scale / 2)) / kSmoothQ16Scale);
    return s.smoothBusyPct;
}

} // namespace detail

/** Initialize governor state and sorted GFXCLK frequency tier table. */
inline void init(State &s, const Config &cfg) {
    s = State{};
    const uint32_t hwMin = (cfg.hwMinMhz >= 200u && cfg.hwMinMhz <= 3200u)
        ? cfg.hwMinMhz
        : kDefaultHwMinMhz;
    const uint32_t hwMax = (cfg.hwMaxMhz >= hwMin && cfg.hwMaxMhz <= 3200u)
        ? cfg.hwMaxMhz
        : ((kDefaultHwMaxMhz >= hwMin) ? kDefaultHwMaxMhz : hwMin);
    s.hwMinMhz = hwMin;
    s.hwMaxMhz = hwMax;

    detail::buildTierTable(s, cfg.floorMhz, cfg.ceilMhz);
    s.currentTier = (s.tierCount > 1u) ? 1u : 0u;
    s.thermalOnlyCap = cfg.thermalOnlyCap;
    s.lastTargetMhz = s.thermalOnlyCap ? s.ceilMhz : s.tiers[s.currentTier];
    s.enabled = cfg.startEnabled;
    s.softMinSynced = false;
    // Thresholds must be ordered; anything else falls back to the conservative defaults.
    if (cfg.thermal.hotBlockC != 0u && cfg.thermal.hotBlockC < cfg.thermal.stepDownC &&
        cfg.thermal.stepDownC < cfg.thermal.emergencyC) {
        s.thermal = cfg.thermal;
    }
    s.initialized = true;
}

/** Replace the thermal thresholds of a running governor (PPTable read after init). */
inline bool setThermalLimits(State &s, const ThermalLimits &limits) {
    if (limits.hotBlockC == 0u || limits.hotBlockC >= limits.stepDownC || limits.stepDownC >= limits.emergencyC)
        return false;
    s.thermal = limits;
    s.thermalHoldCount = 0u;
    return true;
}

/** Update governor enable state and optionally adjust floor/ceiling MHz (0 keeps existing). */
inline void configure(State &s, bool enable, uint32_t reqFloorMhz, uint32_t reqCeilMhz) {
    if (!s.initialized) {
        Config cfg{};
        cfg.startEnabled = enable;
        cfg.floorMhz = reqFloorMhz;
        cfg.ceilMhz = reqCeilMhz;
        init(s, cfg);
        return;
    }

    s.enabled = enable;
    if (reqFloorMhz != 0u || reqCeilMhz != 0u) {
        const uint32_t nextFloor = (reqFloorMhz != 0u) ? reqFloorMhz : s.floorMhz;
        const uint32_t nextCeil = (reqCeilMhz != 0u) ? reqCeilMhz : s.ceilMhz;
        detail::buildTierTable(s, nextFloor, nextCeil);
        if (s.currentTier >= s.tierCount) s.currentTier = s.tierCount - 1u;
    }
    if (enable) {
        s.downHoldCount = 0u;
        s.idleCount = 0u;
        s.hotUpHoldCount = 0u;
        s.thermalHoldCount = 0u;
        s.softMinSynced = false;
        s.smoothInitialized = false;
        s.smoothBusyQ16 = 0;
        s.oscQ16 = 0;
        s.sameSideUs = 0;
        s.lastSign = 0;
        s.smoothBusyPct = 0u;
        s.oscPct = 0u;
        s.oscHoldBoost = 0u;
        s.ticksSinceDown = kPingPongWindowTicks + 1u;
        s.lastDownFromTier = kMaxTiers;
        s.steadyTicks = 0u;
        if (s.currentTier >= s.tierCount) s.currentTier = s.tierCount - 1u;
        s.lastTargetMhz = s.thermalOnlyCap ? s.ceilMhz : s.tiers[s.currentTier];
    }
}

/** True when the governor is capping SoftMax below interactive desktop speed and should wake immediately on burst submits. */
inline bool needsSubmitWake(const State &s) {
    return s.initialized && s.enabled && !s.thermalOnlyCap && s.tierCount > 1u &&
        s.currentTier < s.tierCount && s.tiers[s.currentTier] < kInteractiveDesktopMhz;
}

/** Advance one governor control tick and return whether SMU soft limits should change. */
inline Decision step(State &s, const Sample &sample) {
    Decision d{};
    if (!s.initialized || !s.enabled || s.tierCount == 0u) {
        return d;
    }

    const uint32_t rawBusyPct = detail::computeBusyPct(sample);
    const uint32_t busyPct = detail::updateAdaptiveBusy(s, rawBusyPct, sample.dtNs);
    const uint32_t hotspotC = sample.hotspotTempC;
    uint32_t currTier = s.currentTier;
    if (currTier >= s.tierCount) currTier = s.tierCount - 1u;

    uint32_t highestCoolTier = 0u;
    bool hasCoolTier = false;
    uint32_t desktopTier = 0u;
    bool hasDesktopTier = false;
    uint32_t hotStepTier = 0u;
    bool hasHotStepTier = false;
    for (uint32_t t = 0u; t < s.tierCount; ++t) {
        if (s.tiers[t] < kHotTierMhz) {
            highestCoolTier = t;
            hasCoolTier = true;
            if (!hasDesktopTier && s.tiers[t] >= kInteractiveDesktopMhz) {
                desktopTier = t;
                hasDesktopTier = true;
            }
        } else {
            if (!hasHotStepTier) {
                hotStepTier = t;
                hasHotStepTier = true;
            }
            break;
        }
    }

    const bool interactiveBurst =
        (sample.submits >= kInteractiveBurstSubmits &&
         (busyPct >= kInteractiveBurstBusyPct || sample.wakeBurst));
    const bool heavyBurst =
        (sample.submits >= kHeavyBurstSubmits && busyPct >= kHeavyBurstBusyPct);
    const bool floorWake =
        (currTier == 0u && s.tiers[currTier] < kInteractiveDesktopMhz && busyPct >= kFloorWakeBusyPct);

    uint32_t nextTier = currTier;
    const bool thermalEmergency = hotspotC >= s.thermal.emergencyC;
    const bool thermalStepDown = hotspotC >= s.thermal.stepDownC;
    const bool thermalHotBlocked = hotspotC >= s.thermal.hotBlockC;
    bool voluntaryDown = false;
    bool idleStepDown = false;

    if (thermalEmergency) {
        s.hotUpHoldCount = 0u;
        s.downHoldCount = 0u;
        s.idleCount = 0u;
        s.thermalHoldCount = 0u;
        if (currTier > 0u) nextTier = currTier - 1u;
    } else if (thermalStepDown && currTier > 0u && s.tiers[currTier] >= kHotTierMhz) {
        s.hotUpHoldCount = 0u;
        s.downHoldCount = 0u;
        s.idleCount = 0u;
        s.thermalHoldCount++;
        if (s.thermalHoldCount >= kThermalHoldTicks) {
            nextTier = currTier - 1u;
            s.thermalHoldCount = 0u;
        }
    } else {
        s.thermalHoldCount = 0u;

        uint32_t proposedTier = currTier;
        if (!thermalStepDown) {
            if (busyPct >= kJumpMaxBusyPct) {
                proposedTier = s.tierCount - 1u;
            } else if (busyPct >= kStepUpTwoBusyPct) {
                proposedTier = (currTier + 2u < s.tierCount) ? (currTier + 2u) : (s.tierCount - 1u);
            } else if (busyPct >= kStepUpOneBusyPct) {
                proposedTier = (currTier + 1u < s.tierCount) ? (currTier + 1u) : (s.tierCount - 1u);
            }
            if (hasDesktopTier && currTier < desktopTier && (interactiveBurst || floorWake) &&
                proposedTier < desktopTier) {
                proposedTier = desktopTier;
            }
            if (hasHotStepTier && !thermalHotBlocked && heavyBurst &&
                currTier < hotStepTier && proposedTier < hotStepTier) {
                proposedTier = hotStepTier;
            }
        }

        // Entering or climbing within hot tiers (>= kHotTierMhz) requires genuine
        // sustained heavy load (>= kHotUpBusyPct, or sustained multi-client heavy
        // compositing bursts for the first hot tier) and thermal headroom (below the hot block threshold).
        const bool allowHeavyHotStep =
            hasHotStepTier && heavyBurst && proposedTier == hotStepTier && !thermalHotBlocked;
        if (proposedTier > currTier && s.tiers[proposedTier] >= kHotTierMhz &&
            ((busyPct < kHotUpBusyPct && !allowHeavyHotStep) || thermalHotBlocked)) {
            if (hasCoolTier && s.tiers[currTier] < kHotTierMhz && highestCoolTier > currTier) {
                proposedTier = highestCoolTier;
            } else {
                proposedTier = currTier;
            }
        }

        if (proposedTier > currTier) {
            s.downHoldCount = 0u;
            s.idleCount = 0u;
            if (s.tiers[currTier] < kHotTierMhz && s.tiers[proposedTier] >= kHotTierMhz) {
                const uint32_t hotUpRequired = kHotUpHoldTicks + s.oscHoldBoost;
                s.hotUpHoldCount++;
                if (s.hotUpHoldCount < hotUpRequired) {
                    nextTier = (hasCoolTier && highestCoolTier > currTier) ? highestCoolTier : currTier;
                } else {
                    nextTier = proposedTier;
                    s.hotUpHoldCount = 0u;
                }
            } else {
                nextTier = proposedTier;
                s.hotUpHoldCount = 0u;
            }
        } else {
            s.hotUpHoldCount = 0u;
            if (sample.submits == 0u && rawBusyPct == 0u) {
                s.idleCount++;
                s.downHoldCount++;
            } else {
                s.idleCount = 0u;
                if (currTier > 0u && s.tiers[currTier] >= kHotTierMhz) {
                    // Hold the first hot tier steadily while sustained multi-client
                    // 100 Hz compositing bursts persist with thermal headroom;
                    // otherwise exit hot tiers quickly without projected-load blocking.
                    if (hasHotStepTier && currTier == hotStepTier && heavyBurst && !thermalHotBlocked) {
                        s.downHoldCount = 0u;
                    } else if (busyPct <= kHotDownThresholdPct) {
                        s.downHoldCount++;
                    } else {
                        s.downHoldCount = 0u;
                    }
                } else if (hasDesktopTier && currTier == desktopTier && interactiveBurst) {
                    // Hold the interactive desktop tier steadily while >= 60 Hz frame bursts persist
                    // so active scrolling does not oscillate between 1000 MHz and 600 MHz.
                    s.downHoldCount = 0u;
                } else if (currTier > 0u && busyPct <= kDownThresholdPct) {
                    const uint32_t currMhz = s.tiers[currTier];
                    const uint32_t lowerMhz = s.tiers[currTier - 1u];
                    const uint32_t projectedPct = (lowerMhz > 0u)
                        ? static_cast<uint32_t>((static_cast<uint64_t>(busyPct) * currMhz) / lowerMhz)
                        : 100u;
                    if (projectedPct <= kDownProjectedMaxPct) {
                        s.downHoldCount++;
                    } else {
                        s.downHoldCount = 0u;
                    }
                } else {
                    s.downHoldCount = 0u;
                }
            }

            const uint32_t baseHold = (s.tiers[currTier] >= kHotTierMhz)
                ? kHotDownHoldTicks
                : kDownHoldTicks;
            const uint32_t holdRequired = baseHold + (s.oscHoldBoost * baseHold) / 2u;
            if (currTier > 0u &&
                (s.idleCount >= kIdleFastDownTicks || s.downHoldCount >= holdRequired)) {
                idleStepDown = (s.idleCount >= kIdleFastDownTicks);
                voluntaryDown = !idleStepDown;
                nextTier = currTier - 1u;
                s.downHoldCount = 0u;
                s.idleCount = 0u;
            }
        }
    }

    if (nextTier > currTier) {
        if (nextTier >= s.lastDownFromTier && s.ticksSinceDown <= kPingPongWindowTicks &&
            s.oscHoldBoost < kMaxOscHoldBoost) {
            s.oscHoldBoost++;
        }
        s.steadyTicks = 0u;
    } else if (voluntaryDown) {
        s.lastDownFromTier = currTier;
        s.ticksSinceDown = 0u;
        s.steadyTicks = 0u;
    } else if (idleStepDown) {
        if (s.oscHoldBoost > 0u) s.oscHoldBoost--;
        s.ticksSinceDown = kPingPongWindowTicks + 1u;
        s.lastDownFromTier = kMaxTiers;
        s.steadyTicks = 0u;
    } else if (nextTier < currTier) {
        s.steadyTicks = 0u;
    } else {
        if (s.ticksSinceDown <= kPingPongWindowTicks) s.ticksSinceDown++;
        if (s.oscHoldBoost > 0u) {
            s.steadyTicks++;
            if (s.steadyTicks >= kOscDecayTicks) {
                s.oscHoldBoost--;
                s.steadyTicks = 0u;
            }
        } else {
            s.steadyTicks = 0u;
        }
    }

    s.currentTier = nextTier;
    s.lastBusyPct = rawBusyPct;
    s.lastSubmits = sample.submits;
    s.lastEops = sample.eops;
    s.lastDwords = sample.submitDwords;
    s.lastHotspotTempC = hotspotC;
    const uint32_t tierMhz = s.tiers[nextTier];
    uint32_t targetMax = tierMhz;
    if (s.thermalOnlyCap) {
        if (!thermalEmergency && !thermalStepDown && !thermalHotBlocked) {
            targetMax = s.ceilMhz;
        } else if (thermalHotBlocked && !thermalStepDown && !thermalEmergency) {
            targetMax = hasCoolTier ? s.tiers[highestCoolTier] : s.ceilMhz;
        }
    }
    s.lastTargetMhz = targetMax;
    uint32_t targetMin = s.hwMinMhz;
    if (!thermalEmergency && !thermalStepDown && !thermalHotBlocked &&
        nextTier > 0u && tierMhz >= kInteractiveDesktopMhz) {
        // Hold soft-min at the previous tier during active desktop/boost tiers so
        // SMU DPM does not drop GFXCLK to 255-350 MHz between 100 Hz frames;
        // returns immediately to hwMinMhz on idle/light tiers or thermal pressure.
        targetMin = detail::clampU32(s.tiers[nextTier - 1u], s.hwMinMhz, targetMax);
    }

    d.newTier = nextTier;
    d.busyPct = busyPct;
    d.targetMinMhz = targetMin;
    d.targetMaxMhz = targetMax;
    d.syncSoftMin = !s.softMinSynced || (targetMin != s.appliedMinMhz);
    d.shouldApply = d.syncSoftMin || (targetMax != s.appliedMaxMhz);
    return d;
}

/** Record outcome of an SMU DPM apply call so redundant mailbox traffic is avoided. */
inline void recordApplyResult(State &s, bool ok, uint32_t appliedMaxMhz, bool syncedSoftMin,
                              uint32_t appliedMinMhz = 0u) {
    if (ok) {
        if (s.appliedMaxMhz != 0u && s.appliedMaxMhz != appliedMaxMhz) {
            s.transitions++;
        }
        s.appliedMaxMhz = appliedMaxMhz;
        if (syncedSoftMin) {
            s.softMinSynced = true;
            s.appliedMinMhz = (appliedMinMhz != 0u) ? appliedMinMhz : s.hwMinMhz;
        }
    } else {
        s.smuErrors++;
    }
}

} // namespace smu_governor
} // namespace rn_navi33

#endif
