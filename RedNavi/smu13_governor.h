// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// A load-driven GFXCLK governor for the SMU's soft limits (SetSoftMinByFreq / SetSoftMaxByFreq), as pure code so tests/host/smu13_governor_test.cpp runs it on the Mac.
//
// Why: with its own DPM alone the SMU lets the graphics clock fall to the bottom of the table between the frames of a desktop that draws at 100 Hz or more, and the next frame
// starts slow. The governor keeps a floor under the clock while frames keep coming (soft minimum one tier below the active one), climbs quickly when the work is heavy, steps
// down slowly with hysteresis, never caps the clock at a rate below the display's, and backs off when the hotspot gets close to the limit of the PPTable.
//
// The idea and the policy (the tier steps, the thresholds, the burst wake-up) are darrenintr's, from his Navi 33 fork (navi33_smu_governor.h, commits b51fb95, f90ffd9, 0ca300d,
// 8bf078c, 2d633aa); this is a rewrite for the RX 7800 XT: the clock range comes from the DPM table of the card, the tiers are cut for it, and the load is measured from what
// the kext sees (submits and the fences of the connections), not from interrupts, because this driver has no EOP interrupt. The thresholds have not been tuned on a 7800 XT.
#ifndef REDNAVI_SMU_GOVERNOR_H
#define REDNAVI_SMU_GOVERNOR_H

#include <stddef.h>
#include <stdint.h>

namespace rn_smu_governor {

constexpr uint32_t kTickMs = 20;
constexpr uint32_t kMaxTiers = 8;
// Used only when the kernel could not read the DPM table. The DPM table of the 7800 XT has GFX levels of 500 and 2675 MHz (docs/COMPAT.md, rednavi_smu_setup=1).
constexpr uint32_t kFallbackHwMinMhz = 500;
constexpr uint32_t kFallbackHwMaxMhz = 2675;

// Climbing (percent of the tick the GPU was busy).
constexpr uint32_t kJumpToTopBusyPct = 80;
constexpr uint32_t kStepUpTwoBusyPct = 62;
constexpr uint32_t kStepUpOneBusyPct = 45;
constexpr uint32_t kHotUpBusyPct = 60;

// Interactive desktop: a few submits in a tick are enough to leave the floor, so the first frames of a scroll or a drag do not run at 500 MHz.
constexpr uint32_t kInteractiveDesktopMhz = 1500;
constexpr uint32_t kInteractiveBurstSubmits = 2;     // two submits in a 20 ms tick are 100 Hz; a single frame now and then does not count
constexpr uint32_t kInteractiveBurstBusyPct = 10;
constexpr uint32_t kHeavyBurstSubmits = 6;
constexpr uint32_t kHeavyBurstBusyPct = 15;
constexpr uint32_t kFloorWakeBusyPct = 20;

// Stepping down. The tick is 20 ms: 75 ticks are 1.5 s, 25 ticks 0.5 s.
constexpr uint32_t kDownThresholdPct = 36;
constexpr uint32_t kDownProjectedMaxPct = 52;        // the load at the next tier down, if the work stayed the same, must stay below this
constexpr uint32_t kDownHoldTicks = 75;
constexpr uint32_t kHotDownThresholdPct = 45;
constexpr uint32_t kHotDownHoldTicks = 25;
constexpr uint32_t kIdleFastDownTicks = 50;
constexpr uint32_t kHotTierMhz = 1900;               // tiers from here need real load and thermal headroom
constexpr uint32_t kHotUpHoldTicks = 2;

// Temperatures (degrees C of the hotspot; 0 means no reading and switches the thermal rules off). Used when the PPTable limit is not known.
constexpr uint32_t kThermalHotBlockC = 75;
constexpr uint32_t kThermalStepDownC = 85;
constexpr uint32_t kThermalEmergencyC = 92;
constexpr uint32_t kThermalHoldTicks = 25;
// Derived from the hotspot limit of the PPTable when it is known: the firmware throttles at the limit by itself, the governor only keeps the last degrees to it.
constexpr uint32_t kThermalLimitMinC = 80;
constexpr uint32_t kThermalLimitMaxC = 125;
constexpr uint32_t kThermalEmergencyMarginC = 5;
constexpr uint32_t kThermalStepDownMarginC = 10;
constexpr uint32_t kThermalHotBlockMarginC = 15;
constexpr uint32_t kThermalFanTargetHeadroomC = 3;

struct ThermalLimits {
    uint32_t hotBlockC = kThermalHotBlockC;      // from here the hot tiers are not entered
    uint32_t stepDownC = kThermalStepDownC;      // from here a hot tier is left after kThermalHoldTicks
    uint32_t emergencyC = kThermalEmergencyC;    // from here the tier drops at every tick
    bool fromPptable = false;
};

// The thresholds from the hotspot limit of the PPTable and the fan's target temperature (0: unknown). A limit outside 80 to 125 C gives the fixed defaults.
inline ThermalLimits deriveThermalLimits(uint32_t pptableHotspotLimitC, uint32_t fanTargetHotspotC) {
    ThermalLimits t;
    if (pptableHotspotLimitC < kThermalLimitMinC || pptableHotspotLimitC > kThermalLimitMaxC) return t;
    t.emergencyC = pptableHotspotLimitC - kThermalEmergencyMarginC;
    t.stepDownC = pptableHotspotLimitC - kThermalStepDownMarginC;
    t.hotBlockC = pptableHotspotLimitC - kThermalHotBlockMarginC;
    // The upper clocks must stay reachable while the fan is still working towards its target.
    if (fanTargetHotspotC != 0 && fanTargetHotspotC < t.stepDownC && t.hotBlockC < fanTargetHotspotC + kThermalFanTargetHeadroomC) {
        t.hotBlockC = fanTargetHotspotC + kThermalFanTargetHeadroomC;
        if (t.hotBlockC >= t.stepDownC) t.hotBlockC = t.stepDownC - 1;
    }
    t.fromPptable = true;
    return t;
}

inline bool thermalLimitsOrdered(const ThermalLimits &t) { return t.hotBlockC != 0 && t.hotBlockC < t.stepDownC && t.stepDownC < t.emergencyC; }

struct Config {
    bool startEnabled = false;
    bool thermalOnlyCap = false;     // the soft maximum stays at the ceiling unless the card is hot (mode 2): only the soft minimum follows the load
    uint32_t hwMinMhz = kFallbackHwMinMhz;
    uint32_t hwMaxMhz = kFallbackHwMaxMhz;
    uint32_t floorMhz = 0;           // 0: hwMinMhz
    uint32_t ceilMhz = 0;            // 0: hwMaxMhz
    ThermalLimits thermal;
};

// What the last 20 ms looked like.
struct Sample {
    uint64_t dtNs = 0;
    uint64_t busyNs = 0;
    uint32_t submits = 0;
    uint32_t completions = 0;        // work seen finishing in the tick (0 when the fences were not looked at)
    uint64_t submitDwords = 0;
    uint32_t hotspotTempC = 0;       // 0: no reading
    bool wakeBurst = false;          // the tick was started by the burst wake-up, not by the timer
};

struct State {
    bool initialized = false;
    bool enabled = false;
    bool thermalOnlyCap = false;
    bool softMinSynced = false;

    uint32_t hwMinMhz = kFallbackHwMinMhz;
    uint32_t hwMaxMhz = kFallbackHwMaxMhz;
    uint32_t floorMhz = 0;
    uint32_t ceilMhz = 0;

    uint32_t tiers[kMaxTiers] = {};
    uint32_t tierCount = 0;
    uint32_t currentTier = 0;

    uint32_t appliedMinMhz = 0;
    uint32_t appliedMaxMhz = 0;
    uint32_t lastTargetMhz = 0;
    uint32_t lastBusyPct = 0;
    uint32_t lastSubmits = 0;
    uint32_t lastHotspotTempC = 0;

    uint32_t downHoldCount = 0;
    uint32_t idleCount = 0;
    uint32_t hotUpHoldCount = 0;
    uint32_t thermalHoldCount = 0;
    uint32_t transitions = 0;
    uint32_t smuErrors = 0;

    ThermalLimits thermal;
};

// What to send to the SMU after a tick.
struct Decision {
    bool shouldApply = false;
    bool syncSoftMin = false;
    uint32_t targetMinMhz = 0;
    uint32_t targetMaxMhz = 0;
    uint32_t newTier = 0;
    uint32_t busyPct = 0;
};

namespace detail {

inline uint32_t clampU32(uint32_t v, uint32_t lo, uint32_t hi) { return v < lo ? lo : (v > hi ? hi : v); }

// The frequencies the governor steps over: the floor, the candidates strictly between floor and ceiling, the ceiling. The candidates are where the desktop thresholds
// (kInteractiveDesktopMhz, kHotTierMhz) sit, so the policy always finds a tier at or above each of them when the range reaches that far.
constexpr uint32_t kCandidates[] = {800, 1200, 1500, 1900, 2300};

inline void buildTiers(State &s, uint32_t reqFloor, uint32_t reqCeil) {
    s.floorMhz = clampU32(reqFloor ? reqFloor : s.hwMinMhz, s.hwMinMhz, s.hwMaxMhz);
    s.ceilMhz = clampU32(reqCeil ? reqCeil : s.hwMaxMhz, s.hwMinMhz, s.hwMaxMhz);
    if (s.ceilMhz < s.floorMhz) s.ceilMhz = s.floorMhz;
    uint32_t n = 0;
    s.tiers[n++] = s.floorMhz;
    if (s.ceilMhz > s.floorMhz) {
        for (uint32_t c : kCandidates) {
            if (c <= s.floorMhz || c >= s.ceilMhz) continue;
            if (n + 1 >= kMaxTiers) break;
            s.tiers[n++] = c;
        }
        s.tiers[n++] = s.ceilMhz;
    }
    s.tierCount = n;
}

// Percent of the tick the GPU was busy. When submits were seen but nothing was measured busy (the fences were not looked at, or the work was too short to be caught),
// a rough figure from the size of the command buffers stands in.
inline uint32_t busyPercent(const Sample &x) {
    const uint64_t dtUs = x.dtNs / 1000;
    uint32_t pct = 0;
    if (dtUs > 0) {
        uint64_t busyUs = x.busyNs / 1000;
        if (busyUs > dtUs) busyUs = dtUs;
        pct = static_cast<uint32_t>(busyUs * 100 / dtUs);
    }
    if (x.submits > 0 && x.completions == 0 && pct == 0) {
        if (x.submitDwords >= 40000) return 90;
        if (x.submitDwords >= 12000) return 60;
        if (x.submitDwords >= 2000) return 30;
    }
    return pct;
}

} // namespace detail

inline void init(State &s, const Config &cfg) {
    s = State();
    const uint32_t hwMin = (cfg.hwMinMhz >= 200 && cfg.hwMinMhz <= 3200) ? cfg.hwMinMhz : kFallbackHwMinMhz;
    const uint32_t hwMax = (cfg.hwMaxMhz >= hwMin && cfg.hwMaxMhz <= 3200) ? cfg.hwMaxMhz : (kFallbackHwMaxMhz >= hwMin ? kFallbackHwMaxMhz : hwMin);
    s.hwMinMhz = hwMin;
    s.hwMaxMhz = hwMax;
    detail::buildTiers(s, cfg.floorMhz, cfg.ceilMhz);
    s.currentTier = s.tierCount > 1 ? 1 : 0;
    s.thermalOnlyCap = cfg.thermalOnlyCap;
    s.lastTargetMhz = s.thermalOnlyCap ? s.ceilMhz : s.tiers[s.currentTier];
    s.enabled = cfg.startEnabled;
    if (thermalLimitsOrdered(cfg.thermal)) s.thermal = cfg.thermal;
    s.initialized = true;
}

// The PPTable was read after init.
inline bool setThermalLimits(State &s, const ThermalLimits &t) {
    if (!thermalLimitsOrdered(t)) return false;
    s.thermal = t;
    s.thermalHoldCount = 0;
    return true;
}

// Whether the soft limits track the load right now, and optionally a new floor and ceiling (0 keeps the old).
inline void configure(State &s, bool enable, uint32_t reqFloor, uint32_t reqCeil) {
    if (!s.initialized) {
        Config c;
        c.startEnabled = enable;
        c.floorMhz = reqFloor;
        c.ceilMhz = reqCeil;
        init(s, c);
        return;
    }
    s.enabled = enable;
    if (reqFloor || reqCeil) {
        detail::buildTiers(s, reqFloor ? reqFloor : s.floorMhz, reqCeil ? reqCeil : s.ceilMhz);
        if (s.currentTier >= s.tierCount) s.currentTier = s.tierCount - 1;
    }
    if (enable) {
        s.downHoldCount = s.idleCount = s.hotUpHoldCount = s.thermalHoldCount = 0;
        s.softMinSynced = false;
        s.lastTargetMhz = s.thermalOnlyCap ? s.ceilMhz : s.tiers[s.currentTier];
    }
}

// True while the soft maximum sits below interactive-desktop speed: a burst of submits should then wake the governor at once instead of at the next tick.
inline bool needsSubmitWake(const State &s) {
    return s.initialized && s.enabled && !s.thermalOnlyCap && s.tierCount > 1 && s.currentTier < s.tierCount && s.tiers[s.currentTier] < kInteractiveDesktopMhz;
}

// One control tick: the new tier and what to send to the SMU.
inline Decision step(State &s, const Sample &x) {
    Decision d;
    if (!s.initialized || !s.enabled || s.tierCount == 0) return d;

    const uint32_t busy = detail::busyPercent(x);
    const uint32_t hot = x.hotspotTempC;
    const uint32_t cur = s.currentTier < s.tierCount ? s.currentTier : s.tierCount - 1;
    const uint32_t top = s.tierCount - 1;

    // The tiers below kHotTierMhz are "cool"; the first tier at or above it is the hot step; the first cool tier at or above the desktop speed is the desktop tier.
    uint32_t highestCool = 0, desktopTier = 0, hotStep = 0;
    bool hasCool = false, hasDesktop = false, hasHotStep = false;
    for (uint32_t t = 0; t < s.tierCount; t++) {
        if (s.tiers[t] < kHotTierMhz) {
            highestCool = t;
            hasCool = true;
            if (!hasDesktop && s.tiers[t] >= kInteractiveDesktopMhz) { desktopTier = t; hasDesktop = true; }
        } else {
            hotStep = t;
            hasHotStep = true;
            break;
        }
    }

    const bool burst = x.submits >= kInteractiveBurstSubmits && (busy >= kInteractiveBurstBusyPct || x.wakeBurst);
    const bool heavy = x.submits >= kHeavyBurstSubmits && busy >= kHeavyBurstBusyPct;
    const bool floorWake = cur == 0 && s.tiers[cur] < kInteractiveDesktopMhz && busy >= kFloorWakeBusyPct;
    const bool tEmergency = hot != 0 && hot >= s.thermal.emergencyC;
    const bool tStepDown = hot != 0 && hot >= s.thermal.stepDownC;
    const bool tHotBlocked = hot != 0 && hot >= s.thermal.hotBlockC;

    uint32_t next = cur;
    if (tEmergency) {
        s.hotUpHoldCount = s.downHoldCount = s.idleCount = s.thermalHoldCount = 0;
        if (cur > 0) next = cur - 1;
    } else if (tStepDown && cur > 0 && s.tiers[cur] >= kHotTierMhz) {
        s.hotUpHoldCount = s.downHoldCount = s.idleCount = 0;
        if (++s.thermalHoldCount >= kThermalHoldTicks) { next = cur - 1; s.thermalHoldCount = 0; }
    } else {
        s.thermalHoldCount = 0;

        // What the load asks for.
        uint32_t want = cur;
        if (!tStepDown) {
            if (busy >= kJumpToTopBusyPct) want = top;
            else if (busy >= kStepUpTwoBusyPct) want = cur + 2 < s.tierCount ? cur + 2 : top;
            else if (busy >= kStepUpOneBusyPct) want = cur + 1 < s.tierCount ? cur + 1 : top;
            if (hasDesktop && cur < desktopTier && (burst || floorWake) && want < desktopTier) want = desktopTier;
            if (hasHotStep && !tHotBlocked && heavy && cur < hotStep && want < hotStep) want = hotStep;
        }
        // The hot tiers need real load (or a heavy burst for the first one) and thermal headroom; otherwise the best cool tier is as far as it goes.
        const bool heavyHotStep = hasHotStep && heavy && want == hotStep && !tHotBlocked;
        if (want > cur && s.tiers[want] >= kHotTierMhz && ((busy < kHotUpBusyPct && !heavyHotStep) || tHotBlocked)) {
            want = (hasCool && s.tiers[cur] < kHotTierMhz && highestCool > cur) ? highestCool : cur;
        }

        if (want > cur) {
            s.downHoldCount = s.idleCount = 0;
            if (s.tiers[cur] < kHotTierMhz && s.tiers[want] >= kHotTierMhz) {
                // Entering the hot tiers takes kHotUpHoldTicks asks in a row; meanwhile the clock goes to the best cool tier.
                if (++s.hotUpHoldCount < kHotUpHoldTicks) next = (hasCool && highestCool > cur) ? highestCool : cur;
                else { next = want; s.hotUpHoldCount = 0; }
            } else {
                next = want;
                s.hotUpHoldCount = 0;
            }
        } else {
            s.hotUpHoldCount = 0;
            if (x.submits == 0 && busy == 0) {
                s.idleCount++;
                s.downHoldCount++;
            } else {
                s.idleCount = 0;
                if (cur > 0 && s.tiers[cur] >= kHotTierMhz) {
                    // The first hot tier is held while heavy bursts go on and the card has headroom; any other hot tier is left as soon as the load allows.
                    if (hasHotStep && cur == hotStep && heavy && !tHotBlocked) s.downHoldCount = 0;
                    else if (busy <= kHotDownThresholdPct) s.downHoldCount++;
                    else s.downHoldCount = 0;
                } else if (hasDesktop && cur == desktopTier && burst) {
                    s.downHoldCount = 0;       // frames keep coming at 60 Hz or more: stay, or a scroll flips between two tiers
                } else if (cur > 0 && busy <= kDownThresholdPct) {
                    const uint32_t curMhz = s.tiers[cur], lowerMhz = s.tiers[cur - 1];
                    const uint32_t projected = lowerMhz ? static_cast<uint32_t>(static_cast<uint64_t>(busy) * curMhz / lowerMhz) : 100;
                    if (projected <= kDownProjectedMaxPct) s.downHoldCount++;
                    else s.downHoldCount = 0;
                } else {
                    s.downHoldCount = 0;
                }
            }
            const uint32_t holdNeeded = s.tiers[cur] >= kHotTierMhz ? kHotDownHoldTicks : kDownHoldTicks;
            if (cur > 0 && (s.idleCount >= kIdleFastDownTicks || s.downHoldCount >= holdNeeded)) {
                next = cur - 1;
                s.downHoldCount = s.idleCount = 0;
            }
        }
    }

    s.currentTier = next;
    s.lastBusyPct = busy;
    s.lastSubmits = x.submits;
    s.lastHotspotTempC = hot;

    const uint32_t tierMhz = s.tiers[next];
    uint32_t targetMax = tierMhz;
    if (s.thermalOnlyCap) {
        if (!tHotBlocked) targetMax = s.ceilMhz;                                       // cool: only the soft minimum follows the load
        else if (!tStepDown) targetMax = hasCool ? s.tiers[highestCool] : s.ceilMhz;   // warm: no hot tiers
    }
    s.lastTargetMhz = targetMax;

    // While the desktop tiers are active the soft minimum stays one tier below, so DPM does not drop the clock between two frames; it returns to the hardware minimum
    // when the load goes or the card is warm.
    uint32_t targetMin = s.hwMinMhz;
    if (!tHotBlocked && next > 0 && tierMhz >= kInteractiveDesktopMhz) targetMin = detail::clampU32(s.tiers[next - 1], s.hwMinMhz, targetMax);

    d.newTier = next;
    d.busyPct = busy;
    d.targetMinMhz = targetMin;
    d.targetMaxMhz = targetMax;
    d.syncSoftMin = !s.softMinSynced || targetMin != s.appliedMinMhz;
    d.shouldApply = d.syncSoftMin || targetMax != s.appliedMaxMhz;
    return d;
}

// What happened to the SMU call: the soft limits that are now set. A failure counts as an error and leaves the applied values alone.
inline void recordApplyResult(State &s, bool ok, uint32_t appliedMaxMhz, bool syncedSoftMin, uint32_t appliedMinMhz) {
    if (!ok) { s.smuErrors++; return; }
    if (s.appliedMaxMhz != 0 && s.appliedMaxMhz != appliedMaxMhz) s.transitions++;
    s.appliedMaxMhz = appliedMaxMhz;
    if (syncedSoftMin) {
        s.softMinSynced = true;
        s.appliedMinMhz = appliedMinMhz ? appliedMinMhz : s.hwMinMhz;
    }
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------------
// The load as the kext sees it.

// Counts what the submit path and a look at the fences report, and turns it into the Sample of one tick. The kernel serialises calls with a lock.
// "Outstanding" is the work submitted and not yet seen finished: the sum over the connections of (last submitted sequence number - fence).
struct LoadMeter {
    uint32_t submits = 0;
    uint64_t dwords = 0;
    uint32_t prevOutstanding = 0;
    uint64_t lastTickNs = 0;

    void onSubmit(uint32_t ibDwords) { submits++; dwords += ibDwords; }

    // Close the period at nowNs. The GPU counts as busy for the whole period when work was outstanding at both of its ends, for half of it when at one end (the work came or went
    // inside the tick), and not at all otherwise; work that came and went inside one tick is only seen as submits. Completions are what the fences gained: what was
    // outstanding before plus what was submitted minus what is outstanding now.
    Sample drain(uint64_t nowNs, uint32_t outstanding) {
        Sample x;
        x.dtNs = (lastTickNs && nowNs > lastTickNs) ? nowNs - lastTickNs : static_cast<uint64_t>(kTickMs) * 1000000;
        lastTickNs = nowNs;
        x.submits = submits;
        x.submitDwords = dwords;
        const bool before = prevOutstanding > 0, after = outstanding > 0;
        x.busyNs = (before && after) ? x.dtNs : ((before || after) ? x.dtNs / 2 : 0);
        const uint64_t done = static_cast<uint64_t>(prevOutstanding) + submits;
        x.completions = done > outstanding ? static_cast<uint32_t>(done - outstanding) : 0;
        prevOutstanding = outstanding;
        submits = 0;
        dwords = 0;
        return x;
    }
};

// ---------------------------------------------------------------------------------------------------------------------------------------------------------------
// Sending a soft range to the SMU.

// send(msg, arg) returns 0 when the SMU accepted the message, -1 when it did not answer at all (the caller stops using the mailbox), another negative number when it refused.
struct SoftLimitTransport {
    void *ctx = nullptr;
    int (*send)(void *ctx, uint32_t msg, uint32_t arg) = nullptr;
    int timeoutRc = -1;
};

constexpr uint32_t kMsgSetSoftMinByFreq = 0x19;   // smu_v13_0_0_ppsmc.h
constexpr uint32_t kMsgSetSoftMaxByFreq = 0x1A;
constexpr uint32_t kPpclkGfx = 0;

struct SoftRangeResult {
    int minRc = 0, maxRc = 0;
    bool timedOut = false;
    bool invalid = false;
    uint32_t appliedMinMhz = 0, appliedMaxMhz = 0;
};

// Set the soft minimum and maximum of the graphics clock to [minMhz, maxMhz], clamped to [hwMin, hwMax]. `curMin` and `curMax` are what is set now (0 when unknown): the order
// of the two messages keeps min <= max at every moment, which the firmware may reject: raising the minimum above the current maximum goes max first, and lowering the maximum
// under the current minimum goes min first; otherwise the order is Linux's (smu_v13_0_set_soft_freq_limited_range: maximum, then minimum). A message that is not answered stops the call.
inline SoftRangeResult setGfxSoftRange(const SoftLimitTransport &tx, uint32_t minMhz, uint32_t maxMhz, uint32_t hwMin, uint32_t hwMax, uint32_t curMin, uint32_t curMax) {
    SoftRangeResult r;
    if (!tx.send || hwMin == 0 || hwMax < hwMin) { r.invalid = true; return r; }
    minMhz = detail::clampU32(minMhz, hwMin, hwMax);
    maxMhz = detail::clampU32(maxMhz, hwMin, hwMax);
    if (minMhz > maxMhz) { r.invalid = true; return r; }
    const bool minFirst = curMin != 0 && maxMhz < curMin;
    int *first = minFirst ? &r.minRc : &r.maxRc;
    int *second = minFirst ? &r.maxRc : &r.minRc;
    const uint32_t firstMsg = minFirst ? kMsgSetSoftMinByFreq : kMsgSetSoftMaxByFreq, secondMsg = minFirst ? kMsgSetSoftMaxByFreq : kMsgSetSoftMinByFreq;
    const uint32_t firstMhz = minFirst ? minMhz : maxMhz, secondMhz = minFirst ? maxMhz : minMhz;
    (void)curMax;
    *first = tx.send(tx.ctx, firstMsg, (kPpclkGfx << 16) | firstMhz);
    if (*first == tx.timeoutRc) { r.timedOut = true; return r; }
    *second = tx.send(tx.ctx, secondMsg, (kPpclkGfx << 16) | secondMhz);
    if (*second == tx.timeoutRc) { r.timedOut = true; return r; }
    if (r.minRc == 0) r.appliedMinMhz = minMhz;
    if (r.maxRc == 0) r.appliedMaxMhz = maxMhz;
    return r;
}

} // namespace rn_smu_governor

#endif
