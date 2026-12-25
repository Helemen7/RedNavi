// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Host unit tests for Navi 33 dynamic GFXCLK soft-max governor.
#include <assert.h>

#include "navi33_smu_governor.h"

namespace {

using namespace rn_navi33::smu_governor;

Sample makeSample(uint32_t busyPct, uint32_t submits = 1u, uint32_t eops = 1u,
                  uint64_t dwords = 1000u, uint32_t hotspotTempC = 0u) {
    Sample s{};
    s.dtNs = static_cast<uint64_t>(kTickMs) * 1000000ull; // 20 ms
    s.busyNs = (s.dtNs * busyPct) / 100ull;
    s.submits = submits;
    s.eops = eops;
    s.submitDwords = dwords;
    s.hotspotTempC = hotspotTempC;
    return s;
}

void seedSmooth(State &s, uint32_t busyPct) {
    s.smoothInitialized = true;
    s.smoothBusyQ16 = static_cast<int64_t>(busyPct) * kSmoothQ16Scale;
    s.smoothBusyPct = busyPct;
    s.oscQ16 = 0;
    s.oscPct = 0u;
    s.sameSideUs = 0;
    s.lastSign = 0;
}

void testTierTableAndClamping() {
    // 1. Default 300..2900 -> 6 tiers {300, 600, 1000, 1500, 2100, 2900}.
    State s1{};
    Config c1{};
    c1.startEnabled = true;
    init(s1, c1);
    assert(s1.initialized && s1.enabled);
    assert(s1.tierCount == 6u);
    assert(s1.tiers[0] == 300u && s1.tiers[1] == 600u && s1.tiers[2] == 1000u);
    assert(s1.tiers[3] == 1500u && s1.tiers[4] == 2100u && s1.tiers[5] == 2900u);
    assert(s1.currentTier == 1u && s1.lastTargetMhz == 600u);

    // 2. Full 255..2900 range clamps cleanly to kMaxTiers with ends 255 and 2900.
    State s2{};
    Config c2{};
    c2.floorMhz = 255u;
    c2.ceilMhz = 2900u;
    init(s2, c2);
    assert(s2.tierCount <= kMaxTiers && s2.tierCount >= 2u);
    assert(s2.tiers[0] == 255u && s2.tiers[s2.tierCount - 1u] == 2900u);

    // 3. Narrow 900..1500 range -> {900, 1000, 1500}.
    State s3{};
    Config c3{};
    c3.floorMhz = 900u;
    c3.ceilMhz = 1500u;
    init(s3, c3);
    assert(s3.tierCount == 3u);
    assert(s3.tiers[0] == 900u && s3.tiers[1] == 1000u && s3.tiers[2] == 1500u);

    // 4. Collapsed 1200..1200 -> single tier {1200}.
    State s4{};
    Config c4{};
    c4.floorMhz = 1200u;
    c4.ceilMhz = 1200u;
    init(s4, c4);
    assert(s4.tierCount == 1u && s4.tiers[0] == 1200u && s4.currentTier == 0u);
}

void testFastScaleUpAndHotZoneDebounce() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);

    // Initial tick at light load keeps tier 1 (600 MHz) and requests initial soft-min sync.
    Decision d0 = step(s, makeSample(20u));
    assert(d0.shouldApply && d0.syncSoftMin && d0.targetMinMhz == 255u && d0.targetMaxMhz == 600u);
    recordApplyResult(s, true, d0.targetMaxMhz, d0.syncSoftMin);
    assert(s.transitions == 0u);

    // Steady desktop light chatter (40%) stays below kStepUpOneBusyPct (45%).
    Decision dSteady = step(s, makeSample(40u));
    assert(!dSteady.shouldApply && s.currentTier == 1u);

    // A single 20 ms tick at 46% after 23% smooth does NOT jump immediately; sustained 46% steps up.
    Decision dOne46 = step(s, makeSample(46u));
    assert(!dOne46.shouldApply && s.currentTier == 1u && s.smoothBusyPct < kStepUpOneBusyPct);
    Decision dUp1{};
    for (int i = 0; i < 40 && !dUp1.shouldApply; ++i) {
        dUp1 = step(s, makeSample(46u));
    }
    assert(dUp1.shouldApply && !dUp1.syncSoftMin && dUp1.targetMinMhz == 255u &&
           dUp1.targetMaxMhz == 1000u && dUp1.newTier == 2u);
    recordApplyResult(s, true, dUp1.targetMaxMhz, dUp1.syncSoftMin, dUp1.targetMinMhz);
    assert(s.transitions == 1u);

    // From floor 300 MHz, sustained 62% steps up to interactive desktop tier (1500 MHz, soft-min 1000).
    s.currentTier = 0u;
    s.appliedMaxMhz = 300u;
    s.appliedMinMhz = 255u;
    seedSmooth(s, 62u);
    Decision dUp2 = step(s, makeSample(62u));
    assert(dUp2.shouldApply && dUp2.newTier == 3u && dUp2.targetMaxMhz == 1500u && dUp2.targetMinMhz == 1000u);
    recordApplyResult(s, true, dUp2.targetMaxMhz, dUp2.syncSoftMin, dUp2.targetMinMhz);

    // 55% at 1500 MHz (< kHotUpBusyPct 60%) stays cool at 1500 MHz instead of climbing into hot tiers.
    s.currentTier = 3u;
    s.appliedMaxMhz = 1500u;
    s.appliedMinMhz = 1000u;
    seedSmooth(s, 55u);
    for (int i = 0; i < 8; ++i) {
        Decision dCoolCap = step(s, makeSample(55u));
        assert(!dCoolCap.shouldApply && s.currentTier == 3u && s.hotUpHoldCount == 0u);
    }

    // >= 80% from 1000 MHz (once smoothed >= 80%): tick 1 boosts to 1500 MHz (< kHotTierMhz 1900),
    // and enters 2900 MHz after kHotUpHoldTicks sustained >= 60% ticks.
    s.currentTier = 2u;
    s.appliedMaxMhz = 1000u;
    s.appliedMinMhz = 255u;
    seedSmooth(s, 84u);
    Decision dJump1 = step(s, makeSample(84u));
    assert(dJump1.shouldApply && dJump1.newTier == 3u && dJump1.targetMaxMhz == 1500u && dJump1.targetMinMhz == 1000u);
    recordApplyResult(s, true, dJump1.targetMaxMhz, dJump1.syncSoftMin, dJump1.targetMinMhz);
    for (uint32_t i = 1u; i + 1u < kHotUpHoldTicks; ++i) {
        Decision dHold = step(s, makeSample(84u));
        assert(!dHold.shouldApply && s.currentTier == 3u);
    }
    Decision dJumpHot = step(s, makeSample(84u));
    assert(dJumpHot.shouldApply && dJumpHot.newTier == 5u && dJumpHot.targetMaxMhz == 2900u);
    recordApplyResult(s, true, dJumpHot.targetMaxMhz, dJumpHot.syncSoftMin, dJumpHot.targetMinMhz);

    // A brief 20 ms spike (84%) on a 35% baseline must NOT enter >= 1900 MHz or even arm hotUpHoldCount.
    s.currentTier = 3u;
    s.appliedMaxMhz = 1500u;
    s.appliedMinMhz = 1000u;
    seedSmooth(s, 35u);
    Decision dSpike = step(s, makeSample(84u));
    assert(!dSpike.shouldApply && s.currentTier == 3u && s.hotUpHoldCount == 0u && s.smoothBusyPct < kHotUpBusyPct);
    Decision dCalm = step(s, makeSample(40u));
    assert(!dCalm.shouldApply && s.currentTier == 3u && s.hotUpHoldCount == 0u);
}

void testDesktopAnimationAntiRatchetAndSmoothDownshift() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 600u, true);

    // Regression: start trapped at tier 5 (2900 MHz) under sustained 42% desktop compositing.
    // Hot tiers must exit quickly without projected-load trapping.
    s.currentTier = 5u;
    s.appliedMaxMhz = 2900u;
    s.appliedMinMhz = 2100u;
    for (uint32_t i = 0u; i + 1u < kHotDownHoldTicks; ++i) {
        Decision dw = step(s, makeSample(42u));
        assert(!dw.shouldApply && s.currentTier == 5u);
    }
    Decision d4 = step(s, makeSample(42u));
    assert(d4.shouldApply && d4.newTier == 4u && d4.targetMaxMhz == 2100u && d4.targetMinMhz == 1500u);
    recordApplyResult(s, true, d4.targetMaxMhz, d4.syncSoftMin, d4.targetMinMhz);

    for (uint32_t i = 0u; i + 1u < kHotDownHoldTicks; ++i) {
        Decision dw = step(s, makeSample(42u));
        assert(!dw.shouldApply && s.currentTier == 4u);
    }
    Decision d3 = step(s, makeSample(42u));
    assert(d3.shouldApply && d3.newTier == 3u && d3.targetMaxMhz == 1500u && d3.targetMinMhz == 1000u);
    recordApplyResult(s, true, d3.targetMaxMhz, d3.syncSoftMin, d3.targetMinMhz);

    // At 1500 MHz with 42% busy, governor holds cleanly without ratcheting back up.
    for (int i = 0; i < 10; ++i) {
        Decision dHold = step(s, makeSample(42u));
        assert(!dHold.shouldApply && s.currentTier == 3u);
    }

    // At 30% busy: 1500 -> 1000 (projected 45% <= 52%) and 1000 -> 600 (projected 50% <= 52%).
    seedSmooth(s, 30u);
    for (uint32_t i = 0u; i + 1u < kDownHoldTicks; ++i) {
        Decision dw = step(s, makeSample(30u));
        assert(!dw.shouldApply && s.currentTier == 3u);
    }
    Decision d2 = step(s, makeSample(30u));
    assert(d2.shouldApply && d2.newTier == 2u && d2.targetMaxMhz == 1000u && d2.targetMinMhz == 255u);
    recordApplyResult(s, true, d2.targetMaxMhz, d2.syncSoftMin, d2.targetMinMhz);

    for (uint32_t i = 0u; i + 1u < kDownHoldTicks; ++i) {
        Decision dw = step(s, makeSample(30u));
        assert(!dw.shouldApply && s.currentTier == 2u);
    }
    Decision d1 = step(s, makeSample(30u));
    assert(d1.shouldApply && d1.newTier == 1u && d1.targetMaxMhz == 600u && d1.targetMinMhz == 255u);
    recordApplyResult(s, true, d1.targetMaxMhz, d1.syncSoftMin, d1.targetMinMhz);

    // At 600 MHz with 30% busy, projected load at 300 MHz is 60% > 52%, holds smoothly at 600 MHz.
    for (int i = 0; i < 20; ++i) {
        Decision dHold600 = step(s, makeSample(30u));
        assert(!dHold600.shouldApply && s.currentTier == 1u && dHold600.targetMaxMhz == 600u);
    }

    // Zero submits & zero busy steps down in kIdleFastDownTicks to floor 300 MHz.
    for (uint32_t i = 0u; i + 1u < kIdleFastDownTicks; ++i) {
        Decision dIdle = step(s, makeSample(0u, 0u, 0u, 0u));
        assert(!dIdle.shouldApply && s.currentTier == 1u);
    }
    Decision dFloor = step(s, makeSample(0u, 0u, 0u, 0u));
    assert(dFloor.shouldApply && dFloor.newTier == 0u && dFloor.targetMaxMhz == 300u && dFloor.targetMinMhz == 255u);
    recordApplyResult(s, true, dFloor.targetMaxMhz, dFloor.syncSoftMin, dFloor.targetMinMhz);

    // Already at floor -> never goes below tier 0 and never emits redundant applies.
    for (int i = 0; i < 10; ++i) {
        Decision dAtFloor = step(s, makeSample(0u, 0u, 0u, 0u));
        assert(!dAtFloor.shouldApply && s.currentTier == 0u);
    }
}

void testAntiOscillationHold() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 600u, true, 255u);

    // At 1500 MHz (tier 3), 36% busy projects to (36 * 1500) / 1000 = 54% > 52% at 1000 MHz:
    // governor must hold 1500 MHz across 20 ticks without downshifting or oscillating.
    s.currentTier = 3u;
    s.appliedMaxMhz = 1500u;
    s.appliedMinMhz = 1000u;
    for (int i = 0; i < 20; ++i) {
        Decision dHold = step(s, makeSample(36u));
        assert(!dHold.shouldApply && s.currentTier == 3u && dHold.targetMaxMhz == 1500u);
    }
}

void testThermalProtection() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 600u, true, 255u);

    // Warm hotspot (>= 75 C) blocks entering hot tiers (>= 1900 MHz) even at 95% busy,
    // drops soft-min back to hwMinMhz (255), while still allowing cool tiers up to 1500 MHz.
    s.currentTier = 2u;
    s.appliedMaxMhz = 1000u;
    s.appliedMinMhz = 600u;
    Decision dCool = step(s, makeSample(95u, 1u, 1u, 1000u, 78u));
    assert(dCool.shouldApply && dCool.newTier == 3u && dCool.targetMaxMhz == 1500u && dCool.targetMinMhz == 255u);
    recordApplyResult(s, true, dCool.targetMaxMhz, dCool.syncSoftMin, dCool.targetMinMhz);
    for (int i = 0; i < 8; ++i) {
        Decision dBlocked = step(s, makeSample(95u, 1u, 1u, 1000u, 78u));
        assert(!dBlocked.shouldApply && s.currentTier == 3u);
    }

    // Hotspot >= 85 C at tier 5 (2900 MHz) steps down after kThermalHoldTicks even at 95% busy.
    s.currentTier = 5u;
    s.appliedMaxMhz = 2900u;
    s.appliedMinMhz = 255u;
    for (uint32_t i = 0u; i + 1u < kThermalHoldTicks; ++i) {
        Decision dWarn = step(s, makeSample(95u, 1u, 1u, 1000u, 86u));
        assert(!dWarn.shouldApply && s.currentTier == 5u);
    }
    Decision dWarnStep = step(s, makeSample(95u, 1u, 1u, 1000u, 86u));
    assert(dWarnStep.shouldApply && dWarnStep.newTier == 4u && dWarnStep.targetMaxMhz == 2100u && dWarnStep.targetMinMhz == 255u);
    recordApplyResult(s, true, dWarnStep.targetMaxMhz, dWarnStep.syncSoftMin, dWarnStep.targetMinMhz);

    // Emergency hotspot >= 92 C steps down immediately in 1 tick (2100 -> 1500).
    Decision dEmerg = step(s, makeSample(95u, 1u, 1u, 1000u, 96u));
    assert(dEmerg.shouldApply && dEmerg.newTier == 3u && dEmerg.targetMaxMhz == 1500u && dEmerg.targetMinMhz == 255u);
    recordApplyResult(s, true, dEmerg.targetMaxMhz, dEmerg.syncSoftMin, dEmerg.targetMinMhz);
}

void testNonIrqFallbackAndLiveConfigure() {
    State s{};
    Config cfg{};
    cfg.startEnabled = false;
    init(s, cfg);

    // Disabled -> step is a no-op.
    Decision dOff = step(s, makeSample(90u));
    assert(!dOff.shouldApply);

    // Live enable + narrow range 300..1500.
    configure(s, true, 300u, 1500u);
    assert(s.enabled && s.floorMhz == 300u && s.ceilMhz == 1500u);

    // Non-IRQ fallback: submits > 0, eops == 0, busyNs == 0 uses dwords threshold.
    Sample nonIrq{};
    nonIrq.dtNs = 250000000ull;
    nonIrq.submits = 5u;
    nonIrq.eops = 0u;
    nonIrq.busyNs = 0u;
    nonIrq.submitDwords = 45000ull; // -> 90% -> jump to top tier (1500 MHz < 1900)
    Decision dFb = step(s, nonIrq);
    assert(dFb.busyPct == 90u && dFb.shouldApply && dFb.targetMaxMhz == 1500u);

    // Error tracking increments smuErrors and keeps softMinSynced clear until ok.
    recordApplyResult(s, false, 1500u, true);
    assert(s.smuErrors == 1u && !s.softMinSynced);
    recordApplyResult(s, true, 1500u, true);
    assert(s.softMinSynced && s.appliedMaxMhz == 1500u);
}

void testInteractiveDesktopWakeupAndHold() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 600u, true);

    // 1. From idle floor (300 MHz), a 36% busy tick immediately wakes to 1500 MHz (soft-min 1000) in 1 tick (50 ms).
    s.currentTier = 0u;
    s.appliedMaxMhz = 300u;
    s.appliedMinMhz = 255u;
    Decision dWake = step(s, makeSample(36u, 1u, 1u));
    assert(dWake.shouldApply && dWake.newTier == 3u && dWake.targetMaxMhz == 1500u && dWake.targetMinMhz == 1000u);
    recordApplyResult(s, true, dWake.targetMaxMhz, dWake.syncSoftMin, dWake.targetMinMhz);

    // 2. From 600 MHz, a continuous 100 Hz burst (5 submits/50ms, 20% busy) boosts to 1500 MHz
    //    immediately (soft-min 1000) and holds 1500 MHz steadily without oscillating back to 1000 MHz.
    s.currentTier = 1u;
    s.appliedMaxMhz = 600u;
    s.appliedMinMhz = 255u;
    Decision dBurst = step(s, makeSample(20u, 5u, 5u));
    assert(dBurst.shouldApply && dBurst.newTier == 3u && dBurst.targetMaxMhz == 1500u && dBurst.targetMinMhz == 1000u);
    recordApplyResult(s, true, dBurst.targetMaxMhz, dBurst.syncSoftMin, dBurst.targetMinMhz);
    for (uint32_t i = 0u; i < kDownHoldTicks + 10u; ++i) {
        Decision dHold = step(s, makeSample(20u, 5u, 5u));
        assert(!dHold.shouldApply && s.currentTier == 3u && dHold.targetMaxMhz == 1500u && dHold.targetMinMhz == 1000u);
    }

    // 3. Once the burst stops (idle), cools smoothly back to 1000 MHz and drops soft-min to 255 MHz.
    for (uint32_t i = 0u; i + 1u < kIdleFastDownTicks; ++i) {
        Decision dIdle = step(s, makeSample(0u, 0u, 0u, 0u));
        assert(!dIdle.shouldApply && s.currentTier == 3u);
    }
    Decision dDown = step(s, makeSample(0u, 0u, 0u, 0u));
    assert(dDown.shouldApply && dDown.newTier == 2u && dDown.targetMaxMhz == 1000u && dDown.targetMinMhz == 255u);
}

void testHeavyMultiClientBurstToHotStepTier() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 600u, true, 255u);

    // 1. Sustained multi-client 100 Hz burst (20 submits/50ms, 22% busy, cool 60 C):
    //    tick 1 immediately jumps to 1500 MHz (soft-min 1000), and after kHotUpHoldTicks
    //    sustained ticks steps cleanly to the first hot tier (2100 MHz, soft-min 1500)
    //    without jumping to 2900 MHz.
    Decision d1 = step(s, makeSample(22u, 20u, 20u, 4000u, 60u));
    assert(d1.shouldApply && d1.newTier == 3u && d1.targetMaxMhz == 1500u && d1.targetMinMhz == 1000u);
    recordApplyResult(s, true, d1.targetMaxMhz, d1.syncSoftMin, d1.targetMinMhz);
    for (uint32_t i = 1u; i + 1u < kHotUpHoldTicks; ++i) {
        Decision dHold = step(s, makeSample(22u, 20u, 20u, 4000u, 60u));
        assert(!dHold.shouldApply && s.currentTier == 3u);
    }
    Decision dBoost = step(s, makeSample(22u, 20u, 20u, 4000u, 60u));
    assert(dBoost.shouldApply && dBoost.newTier == 4u && dBoost.targetMaxMhz == 2100u && dBoost.targetMinMhz == 1500u);
    recordApplyResult(s, true, dBoost.targetMaxMhz, dBoost.syncSoftMin, dBoost.targetMinMhz);

    // 2. Holds 2100 MHz steadily while the heavy burst continues and hotspot stays < 75 C.
    for (uint32_t i = 0u; i < kHotDownHoldTicks + 10u; ++i) {
        Decision dKeep = step(s, makeSample(22u, 20u, 20u, 4000u, 62u));
        assert(!dKeep.shouldApply && s.currentTier == 4u && dKeep.targetMaxMhz == 2100u && dKeep.targetMinMhz == 1500u);
    }

    // 3. Thermal block (>= 75 C) immediately stops holding 2100 MHz and steps down to 1500 MHz
    //    in kHotDownHoldTicks with soft-min dropped to hwMinMhz (255).
    for (uint32_t i = 0u; i + 1u < kHotDownHoldTicks; ++i) {
        Decision dWarm = step(s, makeSample(22u, 20u, 20u, 4000u, 76u));
        assert(s.currentTier == 4u && dWarm.targetMinMhz == 255u);
        if (dWarm.shouldApply) recordApplyResult(s, true, dWarm.targetMaxMhz, dWarm.syncSoftMin, dWarm.targetMinMhz);
    }
    Decision dCool = step(s, makeSample(22u, 20u, 20u, 4000u, 76u));
    assert(dCool.shouldApply && dCool.newTier == 3u && dCool.targetMaxMhz == 1500u && dCool.targetMinMhz == 255u);
    recordApplyResult(s, true, dCool.targetMaxMhz, dCool.syncSoftMin, dCool.targetMinMhz);

    // 4. While warm (>= 75 C), heavyBurst cannot re-enter 2100 MHz.
    for (uint32_t i = 0u; i < kHotUpHoldTicks + 4u; ++i) {
        Decision dBlocked = step(s, makeSample(22u, 20u, 20u, 4000u, 76u));
        assert(!dBlocked.shouldApply && s.currentTier == 3u);
    }

    // 5. Once cooled back to 60 C and burst stops (submits drops to 4), 2100 MHz exits to 1500 MHz in kHotDownHoldTicks.
    s.currentTier = 4u;
    s.appliedMaxMhz = 2100u;
    s.appliedMinMhz = 1500u;
    for (uint32_t i = 0u; i + 1u < kHotDownHoldTicks; ++i) {
        Decision dCalm = step(s, makeSample(22u, 4u, 4u, 1000u, 60u));
        assert(!dCalm.shouldApply && s.currentTier == 4u);
    }
    Decision dStepDown = step(s, makeSample(22u, 4u, 4u, 1000u, 60u));
    assert(dStepDown.shouldApply && dStepDown.newTier == 3u && dStepDown.targetMaxMhz == 1500u && dStepDown.targetMinMhz == 1000u);
}

// The thermal thresholds follow the PPTable of the card when it was read: the upper clocks stay
// reachable at the temperatures the firmware runs the fan towards, and the fixed thresholds of the
// first governor remain the fallback.
static void testPptableThermalLimits() {
    // RX 7600: hotspot limit 110 C, fan target 89 C.
    const ThermalLimits rx7600 = deriveThermalLimits(110u, 89u);
    assert(rx7600.fromPptable);
    assert(rx7600.emergencyC == 105u && rx7600.stepDownC == 100u && rx7600.hotBlockC == 95u);
    assert(rx7600.hotBlockC > 89u);

    // A fan target close to the limit moves the hot block above it, below the step-down threshold.
    const ThermalLimits tight = deriveThermalLimits(100u, 88u);
    assert(tight.fromPptable && tight.emergencyC == 95u && tight.stepDownC == 90u && tight.hotBlockC == 89u);
    const ThermalLimits target = deriveThermalLimits(110u, 94u);
    assert(target.hotBlockC == 97u && target.stepDownC == 100u);

    // Unknown or implausible limits keep the conservative defaults.
    const uint32_t badLimits[] = {0u, 60u, 79u, 126u, 400u};
    for (uint32_t bad : badLimits) {
        const ThermalLimits fallback = deriveThermalLimits(bad, 89u);
        assert(!fallback.fromPptable);
        assert(fallback.hotBlockC == kThermalHotBlockC && fallback.stepDownC == kThermalStepDownC &&
               fallback.emergencyC == kThermalEmergencyC);
    }
    assert(deriveThermalLimits(110u, 0u).hotBlockC == 95u);

    // At 80 C the first governor refused the upper clocks; with the limits of the card it climbs.
    Config cfg{};
    cfg.startEnabled = true;
    cfg.hwMinMhz = 255u;
    cfg.hwMaxMhz = 2900u;
    State fixed{};
    init(fixed, cfg);
    assert(!fixed.thermal.fromPptable && fixed.thermal.hotBlockC == kThermalHotBlockC);
    for (uint32_t i = 0u; i < 40u; ++i) step(fixed, makeSample(100u, 20u, 20u, 50000u, 80u));
    assert(fixed.tiers[fixed.currentTier] < kHotTierMhz);

    cfg.thermal = rx7600;
    State native{};
    init(native, cfg);
    assert(native.thermal.fromPptable && native.thermal.hotBlockC == 95u);
    for (uint32_t i = 0u; i < 40u; ++i) step(native, makeSample(100u, 20u, 20u, 50000u, 80u));
    assert(native.tiers[native.currentTier] == 2900u);
    // It holds the top clock at the fan target and gives way only near the limit of the card.
    for (uint32_t i = 0u; i < 60u; ++i) step(native, makeSample(100u, 20u, 20u, 50000u, 92u));
    assert(native.tiers[native.currentTier] == 2900u);
    for (uint32_t i = 0u; i < kThermalHoldTicks; ++i) step(native, makeSample(100u, 20u, 20u, 50000u, 101u));
    assert(native.tiers[native.currentTier] < 2900u);
    const uint32_t beforeEmergency = native.currentTier;
    step(native, makeSample(100u, 20u, 20u, 50000u, 106u));
    assert(beforeEmergency == 0u || native.currentTier == beforeEmergency - 1u);

    // Unordered thresholds are refused, at init and on a running governor.
    Config unordered = cfg;
    unordered.thermal.hotBlockC = 101u;
    State refused{};
    init(refused, unordered);
    assert(refused.thermal.hotBlockC == kThermalHotBlockC && !refused.thermal.fromPptable);
    ThermalLimits inverted = rx7600;
    inverted.stepDownC = inverted.emergencyC;
    assert(!setThermalLimits(native, inverted) && native.thermal.stepDownC == 100u);
    assert(setThermalLimits(fixed, rx7600) && fixed.thermal.hotBlockC == 95u && fixed.thermal.fromPptable);
}

static void testSubmitWakeAndThermalOnlyCap() {
    // 1. Classic mode: needsSubmitWake() is true while capped below 1500 MHz,
    //    and a wakeBurst sample with >= kInteractiveBurstSubmits immediately
    //    lifts SoftMax to 1500 MHz even before busyNs accumulates.
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    s.currentTier = 0u;
    s.appliedMaxMhz = 300u;
    s.appliedMinMhz = 255u;
    s.softMinSynced = true;
    assert(needsSubmitWake(s));

    // A single 1 Hz cursor blink (1 submit, low busy) must not trigger wakeBurst boost.
    Sample singleBlink = makeSample(2u, 1u, 1u);
    singleBlink.wakeBurst = true;
    Decision dBlink = step(s, singleBlink);
    assert(!dBlink.shouldApply && s.currentTier == 0u && needsSubmitWake(s));

    // Two submits arriving back-to-back with wakeBurst jump straight to 1500 MHz.
    Sample burst = makeSample(0u, kInteractiveBurstSubmits, 0u);
    burst.wakeBurst = true;
    Decision dWake = step(s, burst);
    assert(dWake.shouldApply && dWake.newTier == 3u && dWake.targetMaxMhz == 1500u && dWake.targetMinMhz == 1000u);
    recordApplyResult(s, true, dWake.targetMaxMhz, dWake.syncSoftMin, dWake.targetMinMhz);
    assert(!needsSubmitWake(s));

    // 2. Thermal-only cap mode (gov=2): SoftMax stays uncapped at ceilMhz (2900 MHz)
    //    while cool, SoftMin dynamically rises on bursts and drops to hwMinMhz on idle,
    //    and thermal thresholds still cap/step down SoftMax safely.
    State u{};
    Config ucfg{};
    ucfg.startEnabled = true;
    ucfg.thermalOnlyCap = true;
    ucfg.thermal = deriveThermalLimits(110u, 89u);
    init(u, ucfg);
    assert(!needsSubmitWake(u));
    assert(u.lastTargetMhz == 2900u);

    // Idle keeps SoftMax uncapped (2900 MHz) and SoftMin at hwMinMhz (255 MHz).
    Decision uIdle = step(u, makeSample(0u, 0u, 0u, 0u, 55u));
    assert(uIdle.shouldApply && uIdle.targetMaxMhz == 2900u && uIdle.targetMinMhz == 255u);
    recordApplyResult(u, true, uIdle.targetMaxMhz, uIdle.syncSoftMin, uIdle.targetMinMhz);

    // Active 100 Hz burst keeps SoftMax at 2900 MHz and raises SoftMin to 1000 MHz once smoothed >= 10%.
    Decision uBurst{};
    for (int i = 0; i < 10 && !uBurst.shouldApply; ++i) {
        uBurst = step(u, makeSample(20u, kInteractiveBurstSubmits, kInteractiveBurstSubmits, 2000u, 60u));
    }
    assert(uBurst.shouldApply && uBurst.targetMaxMhz == 2900u && uBurst.targetMinMhz == 1000u);
    recordApplyResult(u, true, uBurst.targetMaxMhz, uBurst.syncSoftMin, uBurst.targetMinMhz);

    // Reaching hotBlockC (95 C) caps SoftMax to 1500 MHz and drops SoftMin to 255 MHz.
    Decision uWarm = step(u, makeSample(90u, 10u, 10u, 10000u, 96u));
    assert(uWarm.shouldApply && uWarm.targetMaxMhz == 1500u && uWarm.targetMinMhz == 255u);
    recordApplyResult(u, true, uWarm.targetMaxMhz, uWarm.syncSoftMin, uWarm.targetMinMhz);

    // Emergency (105 C) still steps down below 1500 MHz immediately.
    Decision uEmerg = step(u, makeSample(90u, 10u, 10u, 10000u, 106u));
    assert(uEmerg.shouldApply && uEmerg.targetMaxMhz < 1500u && uEmerg.targetMinMhz == 255u);
}

static void testAdaptiveSmoothingAndPingPongDwell() {
    // 1. Live-like noisy trace (0..62%) converges cleanly with tiny ripple and stays off hot boost tier 5.
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 600u, true, 255u);
    static constexpr uint32_t kLiveTrace[] = {
        16u, 11u, 24u, 3u, 48u, 62u, 24u, 42u, 3u, 8u, 20u, 0u, 0u,
        3u, 0u, 24u, 0u, 19u, 10u, 2u, 5u, 20u, 33u, 17u, 18u, 32u
    };
    uint32_t minSm = 100u, maxSm = 0u;
    for (int rep = 0; rep < 4; ++rep) {
        for (uint32_t raw : kLiveTrace) {
            Decision d = step(s, makeSample(raw, 1u, 1u));
            if (d.shouldApply) recordApplyResult(s, true, d.targetMaxMhz, d.syncSoftMin, d.targetMinMhz);
            if (rep == 3) {
                if (s.smoothBusyPct < minSm) minSm = s.smoothBusyPct;
                if (s.smoothBusyPct > maxSm) maxSm = s.smoothBusyPct;
            }
        }
    }
    assert(maxSm - minSm <= 4u);
    assert(s.oscPct >= 50u);
    assert(s.currentTier < 5u);

    // 2. Alternating 20 ms sawtooth (62% / 5%) from a neutral baseline converges near the mean (~34%)
    //    with zero tier transitions.
    State saw{};
    init(saw, cfg);
    recordApplyResult(saw, true, 600u, true, 255u);
    seedSmooth(saw, 34u);
    for (int i = 0; i < 200; ++i) {
        const uint32_t raw = (i % 2 == 0) ? 62u : 5u;
        Decision d = step(saw, makeSample(raw, 1u, 1u));
        if (d.shouldApply) recordApplyResult(saw, true, d.targetMaxMhz, d.syncSoftMin, d.targetMinMhz);
    }
    assert(saw.smoothBusyPct >= 30u && saw.smoothBusyPct <= 38u);
    assert(saw.transitions == 0u);

    // 3. Sustained step up (10% -> 85%) tracks crisply within 400 ms (20 ticks) and climbs to 2900 MHz.
    State up{};
    init(up, cfg);
    recordApplyResult(up, true, 600u, true, 255u);
    for (int i = 0; i < 20; ++i) step(up, makeSample(10u, 1u, 1u));
    for (int i = 0; i < 20; ++i) {
        Decision d = step(up, makeSample(85u, 2u, 2u, 10000u));
        if (d.shouldApply) recordApplyResult(up, true, d.targetMaxMhz, d.syncSoftMin, d.targetMinMhz);
    }
    assert(up.smoothBusyPct >= 80u && up.tiers[up.currentTier] == 2900u);

    // 4. Ping-pong down->up within kPingPongWindowTicks increases oscHoldBoost and extends down dwell,
    //    then decays back down after steady hold or idle.
    State pp{};
    init(pp, cfg);
    pp.currentTier = 5u;
    pp.appliedMaxMhz = 2900u;
    pp.appliedMinMhz = 2100u;
    pp.softMinSynced = true;
    seedSmooth(pp, 30u);
    for (uint32_t i = 0u; i < kHotDownHoldTicks; ++i) {
        Decision d = step(pp, makeSample(30u, 1u, 1u));
        if (d.shouldApply) recordApplyResult(pp, true, d.targetMaxMhz, d.syncSoftMin, d.targetMinMhz);
    }
    assert(pp.currentTier == 4u && pp.lastDownFromTier == 5u && pp.oscHoldBoost == 0u);

    // Bounce straight back up to tier 5 -> oscHoldBoost increments to 1.
    seedSmooth(pp, 85u);
    for (uint32_t i = 0u; i < kHotUpHoldTicks; ++i) {
        Decision d = step(pp, makeSample(85u, 2u, 2u));
        if (d.shouldApply) recordApplyResult(pp, true, d.targetMaxMhz, d.syncSoftMin, d.targetMinMhz);
    }
    assert(pp.currentTier == 5u && pp.oscHoldBoost == 1u);

    // Now holding at tier 5 requires 1.5x kHotDownHoldTicks (37 ticks) instead of 25.
    seedSmooth(pp, 30u);
    for (uint32_t i = 0u; i < kHotDownHoldTicks; ++i) {
        Decision d = step(pp, makeSample(30u, 1u, 1u));
        assert(!d.shouldApply && pp.currentTier == 5u);
    }
    const uint32_t extra = kHotDownHoldTicks / 2u;
    for (uint32_t i = 0u; i < extra; ++i) {
        Decision d = step(pp, makeSample(30u, 1u, 1u));
        if (d.shouldApply) recordApplyResult(pp, true, d.targetMaxMhz, d.syncSoftMin, d.targetMinMhz);
    }
    assert(pp.currentTier == 4u);

    // Emergency thermal drop still bypasses smoothing and dwell immediately in 1 tick.
    Decision dEm = step(pp, makeSample(95u, 2u, 2u, 20000u, kThermalEmergencyC));
    assert(dEm.shouldApply && pp.currentTier == 3u);

    // Full idle decay clears oscHoldBoost.
    for (uint32_t i = 0u; i < kIdleFastDownTicks; ++i) {
        Decision d = step(pp, makeSample(0u, 0u, 0u, 0u));
        if (d.shouldApply) recordApplyResult(pp, true, d.targetMaxMhz, d.syncSoftMin, d.targetMinMhz);
    }
    assert(pp.oscHoldBoost == 0u);

    // Steady hold decay also decrements oscHoldBoost.
    pp.oscHoldBoost = 2u;
    pp.steadyTicks = 0u;
    seedSmooth(pp, 40u);
    for (uint32_t i = 0u; i < kOscDecayTicks; ++i) step(pp, makeSample(40u, 1u, 1u));
    assert(pp.oscHoldBoost == 1u);
}

} // namespace

int main() {
    testTierTableAndClamping();
    testFastScaleUpAndHotZoneDebounce();
    testDesktopAnimationAntiRatchetAndSmoothDownshift();
    testAntiOscillationHold();
    testThermalProtection();
    testNonIrqFallbackAndLiveConfigure();
    testInteractiveDesktopWakeupAndHold();
    testHeavyMultiClientBurstToHotStepTier();
    testPptableThermalLimits();
    testSubmitWakeAndThermalOnlyCap();
    testAdaptiveSmoothingAndPingPongDwell();
    return 0;
}
