// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "smu13_policy.h"

static constexpr u64 kVramMcBase = 0x8000000000ULL;
static uint32_t gResp;
static uint32_t gFailMsg;
static uint32_t gMsgs[16];
static uint32_t gMsgCount;
static uint32_t gThmCtrl0, gThmCtrl1, gThmCtrl2;
static uint8_t gTable[sizeof(rn_smu13_metrics)];

extern "C" u32 rn_rreg32(rn_device *, u32 reg) {
    if (reg == 0x16000 + mmMP1_SMN_C2PMSG_90) return gResp;
    if (reg == 0x16600 + regCG_FDO_CTRL0) return gThmCtrl0;
    if (reg == 0x16600 + regCG_FDO_CTRL1) return gThmCtrl1;
    if (reg == 0x16600 + regCG_FDO_CTRL2) return gThmCtrl2;
    return 0;
}
extern "C" void rn_wreg32(rn_device *, u32 reg, u32 val) {
    if (reg == 0x16000 + mmMP1_SMN_C2PMSG_66) {
        if (gMsgCount < 16) gMsgs[gMsgCount++] = val;
        if (gFailMsg && val == gFailMsg) gResp = PPSMC_Result_Failed;
        else gResp = PPSMC_Result_OK;
    } else if (reg == 0x16600 + regCG_FDO_CTRL0) {
        gThmCtrl0 = val;
    } else if (reg == 0x16600 + regCG_FDO_CTRL2) {
        gThmCtrl2 = val;
    }
}
extern "C" u32 rn_vram_rd32(rn_device *, u64 off) {
    assert(off >= RN_SMU_DRIVER_TABLE_OFF && off + 4 <= RN_SMU_DRIVER_TABLE_OFF + sizeof(gTable));
    u32 word = 0;
    memcpy(&word, gTable + (off - RN_SMU_DRIVER_TABLE_OFF), sizeof(word));
    return word;
}
extern "C" void rn_vram_wr32(rn_device *, u64, u32) {}
extern "C" void rn_delay_us(unsigned long) {}
extern "C" void rn_sleep_ms(unsigned long) {}
extern "C" u64 rn_now_ns(void) { static u64 t; return t += 1000; }

static rn_smu13_metrics makeSample(u32 counter, u16 edge, u16 hotspot, u16 watts, u16 gfxclk, u16 rpm, u8 pwm) {
    rn_smu13_metrics m = {};
    m.currClock[0] = gfxclk;
    m.currClock[1] = 1200;
    m.currClock[2] = 1100;
    m.gfxclkPostDs = gfxclk;
    m.uclkPostDs = 1100;
    m.fclkPostDs = 1600;
    m.metricsCounter = counter;
    m.socketPower = watts;
    m.boardPower = watts + 15;
    m.temperature[0] = edge;
    m.temperature[1] = hotspot;
    m.temperature[4] = 64;
    m.fanPwm = pwm;
    m.fanRpm = rpm;
    return m;
}

static uint32_t readSetup(const char *group, const char *key) {
    const u64 tbl = kVramMcBase + RN_SMU_DRIVER_TABLE_OFF;
    if (!strcmp(group, "smu-info")) {
        if (!strcmp(key, "mp1_base")) return 0x16000;
        if (!strcmp(key, "smu_version_arg")) return 0x526100;
        if (!strcmp(key, "driver_if_version_arg")) return 0x40;
        if (!strcmp(key, "drv_hi_arg")) return static_cast<u32>(tbl >> 32);
        if (!strcmp(key, "drv_lo_arg")) return static_cast<u32>(tbl);
        if (!strcmp(key, "running_lo_arg")) return 0x71ffffffu;
        return 0;
    }
    return ~0u;
}

int main() {
    using namespace rn_smu13;
    rn_device dev = {};
    dev.rmmio = reinterpret_cast<volatile u8 *>(1);
    dev.rmmio_size = 0x100000;
    dev.reg_offset[RN_MP1_HWIP][0][0] = 0x16000;
    gResp = PPSMC_Result_OK;
    gFailMsg = 0;

    // 1. Per-interval MetricsCounter drop (matching observed RX 7600 6946 -> 750) is accepted,
    //    while driver_if mismatch marks telemetry provisional.
    MetricsMonitor mon;
    assert(!mon.start(dev, kVramMcBase, 0x35, readSetup));
    assert(mon.provisional && mon.fwVersion == 0x526100 && mon.driverIf == 0x40);

    rn_smu13_metrics out = {};
    rn_smu13_metrics s1 = makeSample(6946, 48, 56, 42, 1800, 900, 32);
    memcpy(gTable, &s1, sizeof(s1));
    assert(mon.sample(&dev, out) == SampleResult::Priming);
    assert(out.fanRpm == 900 && out.fanPwm == 32);

    rn_smu13_metrics s2 = makeSample(750, 49, 57, 40, 1700, 920, 33);
    memcpy(gTable, &s2, sizeof(s2));
    assert(mon.sample(&dev, out) == SampleResult::Fresh);
    assert(mon.counterMode == CounterMode::PerInterval && mon.counterDrops == 1 && !mon.stopped);

    // 2. Identical payload & counter stalls after kStallRepeats (15 * 200 ms = 3.0 s).
    static_assert(kStallRepeats == 15, "3.0 s stall tolerance at 200 ms cadence");
    for (u32 i = 0; i < kStallRepeats - 1; ++i) {
        assert(mon.sample(&dev, out) == SampleResult::Stale && !mon.stopped);
    }
    assert(mon.sample(&dev, out) == SampleResult::Stalled && mon.stopped);

    // 3. Invalid payload (empty / all-ones / inverted temps) rejected.
    assert(!mon.start(dev, kVramMcBase, 0x35, readSetup));
    memset(gTable, 0, sizeof(gTable));
    assert(mon.sample(&dev, out) == SampleResult::Invalid);
    assert(!mon.start(dev, kVramMcBase, 0x35, readSetup));
    memset(gTable, 0xFF, sizeof(gTable));
    assert(mon.sample(&dev, out) == SampleResult::Invalid);
    assert(!mon.start(dev, kVramMcBase, 0x35, readSetup));
    rn_smu13_metrics badTemp = makeSample(10, 80, 60, 50, 1200, 0, 0);
    memcpy(gTable, &badTemp, sizeof(badTemp));
    assert(mon.sample(&dev, out) == SampleResult::Invalid);

    // The fields that programs read: the decoder's load, left out when it is no percentage.
    {
        u32 vcn = ~0u;
        bool stuckClock = false;
        auto read = [&](const rn_smu13_metrics &m) {
            vcn = ~0u;
            publishFields(m, 1, mon, [&](const char *key, u64 v) {
                if (!strcmp(key, "vcn_activity_pct")) vcn = static_cast<u32>(v);
                if (!strcmp(key, "gfxclk_current_mhz")) stuckClock = true;
            });
        };
        rn_smu13_metrics p = makeSample(11, 50, 58, 40, 1500, 900, 32);
        read(p);
        assert(vcn == 0);
        p.vcn0Activity = 12;
        p.vcn1Activity = 30;
        read(p);
        assert(vcn == 30);
        p.vcn0Activity = 0xffff;
        read(p);
        assert(vcn == ~0u && !stuckClock);
    }

    // 4. Transfer error stops monitor and records errno.
    assert(!mon.start(dev, kVramMcBase, 0x35, readSetup));
    gFailMsg = PPSMC_MSG_SetDriverDramAddrLow;
    assert(mon.sample(&dev, out) == SampleResult::Failed && mon.stopped && mon.error == -EREMOTEIO);
    gFailMsg = 0;
    gResp = PPSMC_Result_OK;

    // 5. Thermal governor refuses unverified interface by default, works once calibrated/opted in.
    const u32 running = kDpmFeatureGfxclkBit | kDpmFeatureThrottlersBit | kDpmFeatureFanControlBit;
    assert(selectControlMode(2, false, running, true, false) == ControlMode::Off);
    assert(selectControlMode(2, false, running, true, true) == ControlMode::Apply);
    assert(selectControlMode(2, false, running, false, false) == ControlMode::Apply);
    assert(selectControlMode(2, true, running, false, false) == ControlMode::Off);
    assert(selectControlMode(1, true, 0, true, false) == ControlMode::Preview);

    static_assert(kSamplePeriodMs == 200, "200 ms dynamic SMU13 tick");
    {
        LoadTracker lt;
        assert(lt.update(1000000000ull, 0) == 101);
        // 50 ms is rejected (< 80 ms guard), 200 ms is accepted.
        assert(lt.update(1050000000ull, 10000000ull) == 101);
        assert(lt.update(1250000000ull, 50000000ull) == 20);
        assert(lt.update(2250000000ull, 550000000ull) == 50);
    }

    ThermalGovernor gov;
    gov.mode = ControlMode::Apply;
    u32 lastMaxFreq = 0, lastMinFreq = 255;
    struct SentCmd { u32 msg; u32 arg; };
    SentCmd cmdLog[64] {};
    u32 cmdCount = 0;
    auto clearLog = [&]() { cmdCount = 0; };
    auto rx7600Send = [&](u32 msg, u32 arg, u32 *res) -> int {
        if (cmdCount < 64) cmdLog[cmdCount++] = {msg, arg};
        if (msg == PPSMC_MSG_GetMinDpmFreq) { *res = 255; return 0; }
        if (msg == PPSMC_MSG_GetMaxDpmFreq) { *res = 2900; return 0; }
        if (msg == PPSMC_MSG_SetSoftMaxByFreq) {
            // Invariant: PMFW never receives SoftMax < currently active SoftMin!
            const u32 effMax = arg == 0xFFFFu ? 2900u : arg;
            assert(effMax >= lastMinFreq);
            lastMaxFreq = arg;
            return 0;
        }
        if (msg == PPSMC_MSG_SetSoftMinByFreq) {
            const u32 effMax = (lastMaxFreq == 0 || lastMaxFreq == 0xFFFFu) ? 2900u : lastMaxFreq;
            assert(arg >= 255u && arg <= effMax);
            lastMinFreq = arg;
            return 0;
        }
        return -EINVAL;
    };

    // Conservative stepped Navi 33 thermal envelope: Hot (>= 95 C hotspot) -> Warm2 (>= 90 C) -> Warm1 (>= 85 C) -> Dynamic,
    // with 10-tick (2.0 s @ 200 ms) -4 C cooling hysteresis per step.
    rn_smu13_metrics hot = makeSample(100, 76, 96, 165, 2500, 2600, 100);
    assert(gov.tick(hot, 90, true, rx7600Send, true, true));
    assert(gov.tick(hot, 90, true, rx7600Send, true, true));
    assert(gov.tick(hot, 90, true, rx7600Send, true, true));
    assert(gov.band == ThermalBand::Hot && lastMaxFreq == 255 && gov.targetMinMhz == 255);
    // boostNow() must NEVER override Hot/Warm2/Warm1!
    assert(!gov.canFastBoost());
    assert(gov.boostNow(rx7600Send) && gov.band == ThermalBand::Hot && lastMaxFreq == 255);

    rn_smu13_metrics cool = makeSample(105, 58, 70, 60, 1200, 1400, 50);
    for (u32 i = 0; i < kThermalCoolSamples - 1; ++i) assert(gov.tick(cool, 40, false, rx7600Send));
    assert(gov.band == ThermalBand::Hot);
    assert(gov.tick(cool, 40, false, rx7600Send) && gov.band == ThermalBand::Warm2 && lastMaxFreq == 1900);
    for (u32 i = 0; i < kThermalCoolSamples - 1; ++i) assert(gov.tick(cool, 40, false, rx7600Send));
    assert(gov.band == ThermalBand::Warm2);
    assert(gov.tick(cool, 40, false, rx7600Send) && gov.band == ThermalBand::Warm1 && lastMaxFreq == 2450);
    for (u32 i = 0; i < kThermalCoolSamples - 1; ++i) assert(gov.tick(cool, 40, false, rx7600Send));
    assert(gov.band == ThermalBand::Warm1);
    // 10th cool tick exits Warm1 directly into Medium (40% load -> SoftMax 2000, SoftMin 500).
    assert(gov.tick(cool, 40, false, rx7600Send) && gov.band == ThermalBand::Medium);
    assert(lastMaxFreq == 2000 && lastMinFreq == 500);

    // 6. Fan curve validation, interpolation, hysteresis, fail-safe, and OD interface gate.
    assert(validateFanCurve(kDefaultFanCurve, sizeof(kDefaultFanCurve) / sizeof(kDefaultFanCurve[0])));
    assert(!canOverrideFan(0x40, 0x35, running));
    assert(canOverrideFan(0x35, 0x35, running));
    assert(!canOverrideFan(0x35, 0x35, 0));
    const size_t nCurve = sizeof(kDefaultFanCurve) / sizeof(kDefaultFanCurve[0]);
    assert(computeFanTargetPwm(40, kFanAuto, kDefaultFanCurve, nCurve, 30, true, 50, false) == 0);
    assert(computeFanTargetPwm(65, kFanAuto, kDefaultFanCurve, nCurve, 30, false, 0, false) == 45);
    assert(computeFanTargetPwm(75, kFanAuto, kDefaultFanCurve, nCurve, 30, false, 0, false) == 65);
    assert(computeFanTargetPwm(72, 65, kDefaultFanCurve, nCurve, 30, false, 0, false) == 65);  // hysteresis hold
    assert(computeFanTargetPwm(96, 50, kDefaultFanCurve, nCurve, 30, false, 0, false) == 100);
    assert(computeFanTargetPwm(65, 50, kDefaultFanCurve, nCurve, 30, false, 0, true) == kFanAuto);  // fail-safe

    // 7. THM 13.0.x FanController: opt-in, validates duty100/THM, disables FAN_CONTROL once,
    //    applies PWM with hysteresis, restores registers + FAN_CONTROL on stale/teardown.
    dev.reg_offset[RN_THM_HWIP][0][0] = 0x16600;
    gThmCtrl0 = 0xABCD0010u;
    gThmCtrl1 = 200u;  // FMAX_DUTY100 = 200
    gThmCtrl2 = 0x00023850u;
    u32 fanMsg = 0, fanArg = 0;
    int fanCalls = 0, failFanMsg = 0;
    auto fanSend = [&](u32 msg, u32 arg, u32 *) -> int {
        ++fanCalls;
        fanMsg = msg;
        fanArg = arg;
        return failFanMsg ? -EREMOTEIO : 0;
    };
    FanController fc;
    fc.configure(0);
    assert(fc.apply(&dev, running, 95, false, fanSend));
    assert(!fc.manualActive && fanCalls == 0 && fc.lastTargetPwm == 100);  // preview only

    fc.configure(1);
    assert(fc.apply(&dev, running, 95, false, fanSend));
    assert(fc.manualActive && fc.appliedPwm == 100 && fanCalls == 1);
    assert(fanMsg == PPSMC_MSG_DisableSmuFeaturesLow && fanArg == kDpmFeatureFanControlBit);
    assert((gThmCtrl0 & CG_FDO_CTRL0__FDO_STATIC_DUTY_MASK) == 200u);
    assert((gThmCtrl0 & ~CG_FDO_CTRL0__FDO_STATIC_DUTY_MASK) == 0xABCD0000u);
    assert((gThmCtrl2 & CG_FDO_CTRL2__TMIN_MASK) == 0u);
    assert(REG_GET_FIELD(gThmCtrl2, CG_FDO_CTRL2, FDO_PWM_MODE) == RN_FDO_PWM_MODE_STATIC);

    // 75 C -> 65% PWM -> duty 130 (Wait: 4C hysteresis from 95C stays 100% until cooled past 90C)
    assert(fc.apply(&dev, running, 88, false, fanSend) && fc.appliedPwm == 100 && fanCalls == 1);
    assert(fc.apply(&dev, running, 65, false, fanSend) && fc.appliedPwm == 53 && fanCalls == 1);
    assert((gThmCtrl0 & CG_FDO_CTRL0__FDO_STATIC_DUTY_MASK) == 106u);

    // Stale telemetry restores original THM regs and re-enables PMFW FAN_CONTROL.
    assert(fc.apply(&dev, running, 65, true, fanSend));
    assert(!fc.manualActive && fc.appliedPwm == kFanAuto && fanCalls == 2);
    assert(fanMsg == PPSMC_MSG_EnableSmuFeaturesLow && fanArg == kDpmFeatureFanControlBit);
    assert(gThmCtrl0 == 0xABCD0010u && gThmCtrl2 == 0x00023850u);

    // Invalid duty100 == 0 fails safely without disabling PMFW FAN_CONTROL.
    fc.configure(1);
    gThmCtrl1 = 0u;
    fanCalls = 0;
    assert(!fc.apply(&dev, running, 80, false, fanSend));
    assert(fc.failed && !fc.manualActive && fanCalls == 0 && fc.error == -ERANGE);

    // DisableSmuFeaturesLow error leaves THM registers untouched.
    fc.configure(1);
    gThmCtrl1 = 200u;
    failFanMsg = 1;
    assert(!fc.apply(&dev, running, 80, false, fanSend));
    assert(fc.failed && !fc.manualActive && gThmCtrl0 == 0xABCD0010u && gThmCtrl2 == 0x00023850u);

    // 8. Strictly dynamic 4-band ladder (Idle / Desktop / Medium / Burst), <1 ms boostNow(),
    //    1.6 s burst hold across CPU gaps, clean drop back to Idle, and conservative 85/90/95 C caps.
    {
        ThermalGovernor gov2;
        gov2.mode = ControlMode::Apply;
        lastMaxFreq = 0;
        lastMinFreq = 255;
        clearLog();

        // Prime 3 ticks on steady dual-head desktop load (14% -> Desktop band: SoftMin=255, SoftMax=1250).
        rn_smu13_metrics desk = makeSample(1, 48, 56, 40, 1200, 1100, 38);
        for (int i = 0; i < 3; ++i) assert(gov2.tick(desk, 14, false, rx7600Send));
        assert(gov2.band == ThermalBand::Desktop && lastMaxFreq == 1250 && lastMinFreq == 255);
        assert(gov2.appliedMhz == 1250 && gov2.appliedMinMhz == 0 && gov2.canFastBoost());

        // True idle (<= 3%, no pending, no recent submit): holds Desktop for 9 ticks, enters Idle (650 MHz) on tick 10.
        rn_smu13_metrics idle = makeSample(2, 44, 50, 30, 600, 950, 30);
        for (u32 i = 0; i < kIdleEntrySamples - 1; ++i) {
            assert(gov2.tick(idle, 1, false, rx7600Send, false, false));
            assert(gov2.band == ThermalBand::Desktop && lastMaxFreq == 1250);
        }
        assert(gov2.tick(idle, 1, false, rx7600Send, false, false));
        assert(gov2.band == ThermalBand::Idle && lastMaxFreq == 650 && lastMinFreq == 255);
        assert(gov2.canFastBoost());

        // pending or recentSubmit at 2% load moves cleanly to Desktop (1250 MHz), NOT 2900 MHz!
        assert(gov2.tick(idle, 2, false, rx7600Send, true, false));
        assert(gov2.band == ThermalBand::Desktop && lastMaxFreq == 1250 && lastMinFreq == 255);

        // <1 ms submit-triggered boostNow() snaps immediately to Burst (SoftMax=0xFFFF BEFORE SoftMin=2450).
        clearLog();
        assert(gov2.boostNow(rx7600Send));
        assert(gov2.band == ThermalBand::Burst && lastMaxFreq == 0xFFFFu && lastMinFreq == 2450);
        assert(gov2.appliedMhz == 0 && gov2.appliedMinMhz == 2450 && !gov2.canFastBoost());
        assert(cmdCount == 2 &&
               cmdLog[0].msg == PPSMC_MSG_SetSoftMaxByFreq && cmdLog[0].arg == 0xFFFFu &&
               cmdLog[1].msg == PPSMC_MSG_SetSoftMinByFreq && cmdLog[1].arg == 2450u);

        // 78 C and 84 C hotspot during Geekbench load (90% busy) stay in Burst below the 85 C Warm1 threshold.
        rn_smu13_metrics gb78 = makeSample(3, 66, 78, 150, 2850, 2400, 92);
        rn_smu13_metrics gb84 = makeSample(4, 72, 84, 158, 2880, 2600, 98);
        assert(gov2.tick(gb78, 90, true, rx7600Send, true, true) && gov2.band == ThermalBand::Burst);
        assert(gov2.tick(gb84, 90, true, rx7600Send, true, false) && gov2.band == ThermalBand::Burst);
        assert(lastMaxFreq == 0xFFFFu && lastMinFreq == 2450);

        // Inter-subtest CPU gap (load=0%, burstHint=false): holds Burst across 7 ticks (1.4 s),
        // then drops cleanly on tick 8 (1.6 s) with SoftMin=255 sent BEFORE SoftMax=1250!
        for (u32 i = 0; i < kBurstHoldSamples - 1; ++i) {
            assert(gov2.tick(desk, 0, false, rx7600Send, false, false));
            assert(gov2.band == ThermalBand::Burst && lastMinFreq == 2450 && lastMaxFreq == 0xFFFFu);
        }
        clearLog();
        assert(gov2.tick(desk, 0, false, rx7600Send, false, false));
        assert(gov2.band == ThermalBand::Desktop && lastMinFreq == 255 && lastMaxFreq == 1250);
        assert(cmdCount == 2 &&
               cmdLog[0].msg == PPSMC_MSG_SetSoftMinByFreq && cmdLog[0].arg == 255u &&
               cmdLog[1].msg == PPSMC_MSG_SetSoftMaxByFreq && cmdLog[1].arg == 1250u);

        // Warm1 override at 85 C hotspot during active burst drops SoftMin -> 255 BEFORE capping SoftMax -> 2450.
        assert(gov2.boostNow(rx7600Send) && gov2.band == ThermalBand::Burst && lastMinFreq == 2450);
        clearLog();
        rn_smu13_metrics warm85 = makeSample(5, 72, 85, 160, 2800, 2700, 100);
        assert(gov2.tick(warm85, 95, true, rx7600Send, true, true));
        assert(gov2.band == ThermalBand::Warm1 && lastMinFreq == 255 && lastMaxFreq == 2450);
        assert(cmdCount == 2 &&
               cmdLog[0].msg == PPSMC_MSG_SetSoftMinByFreq && cmdLog[0].arg == 255u &&
               cmdLog[1].msg == PPSMC_MSG_SetSoftMaxByFreq && cmdLog[1].arg == 2450u);

        // Edge temperature backstop (edge >= 80 C -> Warm2 1900 MHz even if hotspot is 84 C).
        rn_smu13_metrics edgeWarm2 = makeSample(6, 80, 84, 155, 2400, 2700, 100);
        assert(gov2.tick(edgeWarm2, 85, true, rx7600Send, true, true));
        assert(gov2.band == ThermalBand::Warm2 && lastMinFreq == 255 && lastMaxFreq == 1900);

        // B2a: Burst (PMFW holding lastMinFreq=2450, lastMaxFreq=0xFFFF) -> resetApplied() -> Medium (500/2000).
        // Must execute 3-step sequence: SoftMin=255 -> SoftMax=2000 -> SoftMin=500 (never sending SoftMax=2000 while lastMinFreq==2450!).
        gov2.band = ThermalBand::Desktop;
        gov2.cooling = 0;
        assert(gov2.boostNow(rx7600Send) && gov2.band == ThermalBand::Burst);
        assert(lastMinFreq == 2450 && lastMaxFreq == 0xFFFFu);
        gov2.burstHold = 0;
        gov2.resetApplied();
        clearLog();
        assert(gov2.tick(desk, 40, true, rx7600Send, true, false));
        assert(gov2.band == ThermalBand::Medium && lastMinFreq == 500 && lastMaxFreq == 2000);
        assert(cmdCount == 3 &&
               cmdLog[0].msg == PPSMC_MSG_SetSoftMinByFreq && cmdLog[0].arg == 255u &&
               cmdLog[1].msg == PPSMC_MSG_SetSoftMaxByFreq && cmdLog[1].arg == 2000u &&
               cmdLog[2].msg == PPSMC_MSG_SetSoftMinByFreq && cmdLog[2].arg == 500u);

        // B2b: Burst (PMFW holding lastMinFreq=2450) -> resetApplied() -> Desktop (255/1250) drops SoftMin to 255 first!
        assert(gov2.boostNow(rx7600Send) && gov2.band == ThermalBand::Burst && lastMinFreq == 2450);
        gov2.burstHold = 0;
        gov2.resetApplied();
        clearLog();
        assert(gov2.tick(desk, 14, false, rx7600Send, false, false));
        assert(gov2.band == ThermalBand::Desktop && lastMinFreq == 255 && lastMaxFreq == 1250);
        assert(cmdCount == 2 &&
               cmdLog[0].msg == PPSMC_MSG_SetSoftMinByFreq && cmdLog[0].arg == 255u &&
               cmdLog[1].msg == PPSMC_MSG_SetSoftMaxByFreq && cmdLog[1].arg == 1250u);

        // B2c: Burst (PMFW holding lastMinFreq=2450) -> resetApplied() -> restoreAuto() resets SoftMin=255 AND SoftMax=0xFFFF!
        assert(gov2.boostNow(rx7600Send) && gov2.band == ThermalBand::Burst && lastMinFreq == 2450);
        gov2.resetApplied();
        clearLog();
        gov2.restoreAuto(rx7600Send);
        assert(lastMinFreq == 255 && lastMaxFreq == 0xFFFFu && gov2.appliedMhz == 0 && gov2.appliedMinMhz == 0);
        assert(cmdCount == 2 &&
               cmdLog[0].msg == PPSMC_MSG_SetSoftMinByFreq && cmdLog[0].arg == 255u &&
               cmdLog[1].msg == PPSMC_MSG_SetSoftMaxByFreq && cmdLog[1].arg == 0xFFFFu);

        // 8b. Dynamic-Idle Wallpaper Regression Test:
        // (a) burstHint enters Burst immediately from Idle or Desktop,
        // (b) continuous burstHint=true at loadPct=23% (<= 25% Desktop ceiling) does NOT pin Burst:
        //     expires cleanly after 1.6 s (kBurstHoldSamples=8) into Desktop (SoftMin=255, SoftMax=1250)
        //     and stays in Desktop without bouncing even if burstHint remains true at 23%,
        // (c) once burstHint clears (or load > 25%), burstHint re-arms and continuous loadPct=60% holds Burst cleanly.
        gov2.burstHold = 0;
        for (u32 i = 0; i < kIdleEntrySamples; ++i) {
            assert(gov2.tick(idle, 1, false, rx7600Send, false, false));
        }
        assert(gov2.band == ThermalBand::Idle && lastMaxFreq == 650 && lastMinFreq == 255);

        // (a) burstHint enters Burst immediately from Idle!
        rn_smu13_metrics aerial23 = makeSample(10, 52, 60, 44, 1250, 1100, 38);
        assert(gov2.tick(aerial23, 23, true, rx7600Send, true, true));
        assert(gov2.band == ThermalBand::Burst && lastMaxFreq == 0xFFFFu && lastMinFreq == 2450);

        // (b) Continuous burstHint=true at loadPct=23% counts down 7 hold ticks and drops to Desktop on tick 8 (1.6 s)!
        for (u32 i = 0; i < kBurstHoldSamples - 1; ++i) {
            assert(gov2.tick(aerial23, 23, true, rx7600Send, true, true));
            assert(gov2.band == ThermalBand::Burst);
        }
        clearLog();
        assert(gov2.tick(aerial23, 23, true, rx7600Send, true, true));
        assert(gov2.band == ThermalBand::Desktop && lastMinFreq == 255 && lastMaxFreq == 1250);
        assert(cmdCount == 2 &&
               cmdLog[0].msg == PPSMC_MSG_SetSoftMinByFreq && cmdLog[0].arg == 255u &&
               cmdLog[1].msg == PPSMC_MSG_SetSoftMaxByFreq && cmdLog[1].arg == 1250u);
        // Stays in Desktop (no 1.6 s sawtooth bounce) if noisy 23% burstHint continues:
        for (int i = 0; i < 5; ++i) {
            assert(gov2.tick(aerial23, 23, true, rx7600Send, true, true));
            assert(gov2.band == ThermalBand::Desktop && lastMinFreq == 255 && lastMaxFreq == 1250);
        }

        // One quiet tick (burstHint=false) re-arms instant burstHint entry from Desktop:
        assert(gov2.tick(aerial23, 20, false, rx7600Send, true, false));
        assert(gov2.band == ThermalBand::Desktop && gov2.canFastBoost());
        assert(gov2.tick(aerial23, 20, true, rx7600Send, true, true));
        assert(gov2.band == ThermalBand::Burst && lastMaxFreq == 0xFFFFu && lastMinFreq == 2450);

        // (c) Continuous compute load at loadPct=60% holds Burst indefinitely even without burstHint!
        rn_smu13_metrics heavy60 = makeSample(11, 68, 79, 145, 2890, 2100, 75);
        for (int i = 0; i < 20; ++i) {
            assert(gov2.tick(heavy60, 60, true, rx7600Send, true, false));
            assert(gov2.band == ThermalBand::Burst && lastMaxFreq == 0xFFFFu && lastMinFreq == 2450);
        }

        // (d) Idle-only fast wake predicate (shouldIdleFastWake):
        //     - triggers from Idle on single GFX IB >= 512 dwords (Particle/RAW/Fluid Sim)
        //     - triggers from Idle on 2 non-compositor submits within 50 ms
        //     - NEVER triggers when !inIdle (Desktop 60 Hz wallpaper) or !fastBoostable.
        static_assert(shouldIdleFastWake(true, true, true, 512u, 0ull, 100000000ull), "Idle large GFX IB wakes");
        static_assert(!shouldIdleFastWake(true, true, true, 256u, 0ull, 100000000ull), "Idle first small GFX IB waits");
        static_assert(!shouldIdleFastWake(true, true, false, 1024u, 0ull, 100000000ull), "Idle first non-GFX waits for 2nd");
        static_assert(shouldIdleFastWake(true, true, true, 64u, 100000000ull, 145000000ull), "Idle 2nd submit <= 50 ms wakes");
        static_assert(!shouldIdleFastWake(true, true, true, 64u, 100000000ull, 160000000ull), "Idle > 50 ms gap does not wake");
        static_assert(!shouldIdleFastWake(true, false, true, 2048u, 100000000ull, 116666666ull), "Desktop 60 Hz never triggers Idle wake");
        static_assert(!shouldIdleFastWake(false, true, true, 2048u, 100000000ull, 110000000ull), "Thermal/suppressed blocks Idle wake");
    }

    // 8. SMU 13.0.7 OverDriveTable_t hardware fan curve: validates readback, uploads, verifies, restores boot table.
    {
        rn_smu13_0_7_od_table hwOd {};
        hwOd.fanMode = SMU13_FAN_MODE_AUTO;
        hwOd.fanZeroRpmEnable = 1;
        hwOd.fanZeroRpmStopTemp = 50;
        const u8 bt[6] = {30, 50, 65, 78, 88, 95};
        const u8 bp[6] = {25, 35, 50, 65, 80, 100};
        for (int i = 0; i < 6; i++) { hwOd.fanLinearTempPoints[i] = bt[i]; hwOd.fanLinearPwmPoints[i] = bp[i]; }
        hwOd.gfxclkFmax = 2900;
        int odWrites = 0;
        auto rdOd = [&](rn_smu13_0_7_od_table *o) { *o = hwOd; return 0; };
        auto wrOd = [&](const rn_smu13_0_7_od_table *in) { hwOd = *in; ++odWrites; return 0; };

        FanController odc;
        odc.configure(1);
        assert(odc.applyOdCurve(running, false, rdOd, wrOd));
        assert(odc.odActive && odc.mode() == FanMode::OdFanCurve && odWrites == 1);
        assert(hwOd.fanMode == SMU13_FAN_MODE_MANUAL_LINEAR && hwOd.fanZeroRpmEnable == 0);
        assert(hwOd.gfxclkFmax == 2900);  // clocks untouched
        assert(hwOd.fanLinearTempPoints[0] == 35 && hwOd.fanLinearPwmPoints[0] == 30);
        assert(hwOd.fanLinearTempPoints[5] == 95 && hwOd.fanLinearPwmPoints[5] == 100);  // point 5 preserved
        assert((hwOd.featureCtrlMask & ((1u << SMU13_OD_FEATURE_FAN_CURVE_BIT) | (1u << SMU13_OD_FEATURE_ZERO_FAN_BIT))) != 0);
        // Second tick is a no-op while PMFW runs the curve
        assert(odc.applyOdCurve(running, false, rdOd, wrOd) && odWrites == 1);
        // Stale restores boot table
        assert(odc.applyOdCurve(running, true, rdOd, wrOd));
        assert(!odc.odActive && odWrites == 2 && hwOd.fanMode == SMU13_FAN_MODE_AUTO && hwOd.fanZeroRpmEnable == 1);

        // Corrupt boot table is rejected with -EPROTO before any write
        rn_smu13_0_7_od_table badOd {};
        badOd.fanMode = 99;
        int badWrites = 0;
        FanController badc;
        badc.configure(1);
        assert(!badc.applyOdCurve(running, false, [&](rn_smu13_0_7_od_table *o) { *o = badOd; return 0; },
                                  [&](const rn_smu13_0_7_od_table *) { ++badWrites; return 0; }));
        assert(badc.failed && badc.error == -EPROTO && badWrites == 0);
    }

    puts("smu13_policy_test: ok");
    return 0;
}
