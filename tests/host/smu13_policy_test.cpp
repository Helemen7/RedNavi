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

    // 2. Identical payload & counter stalls after 3 repeats.
    assert(mon.sample(&dev, out) == SampleResult::Stale);
    assert(mon.sample(&dev, out) == SampleResult::Stale);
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

    ThermalGovernor gov;
    gov.mode = ControlMode::Apply;
    u32 lastFreq = 0;
    auto fakeSend = [&](u32 msg, u32 arg, u32 *res) -> int {
        if (msg == PPSMC_MSG_GetMinDpmFreq) { *res = 500; return 0; }
        if (msg == PPSMC_MSG_GetMaxDpmFreq) { *res = 2600; return 0; }
        if (msg == PPSMC_MSG_SetSoftMaxByFreq) { lastFreq = arg; return 0; }
        return -EINVAL;
    };
    rn_smu13_metrics hot = makeSample(100, 72, 96, 165, 2500, 2400, 88);
    assert(gov.tick(hot, 80, true, fakeSend));
    assert(gov.tick(hot, 80, true, fakeSend));
    assert(gov.tick(hot, 80, true, fakeSend));
    assert(gov.band == ThermalBand::Hot && lastFreq == 500);
    rn_smu13_metrics cool = makeSample(105, 55, 70, 60, 1200, 1400, 50);
    for (int i = 0; i < 4; ++i) assert(gov.tick(cool, 50, false, fakeSend));
    assert(gov.band == ThermalBand::Hot);  // hysteresis holds
    assert(gov.tick(cool, 50, false, fakeSend) && gov.band == ThermalBand::Warm && lastFreq == 1200);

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

    // Fixed PWM mode respects configured duty and forces thermal safety floor at >=85C / >=95C.
    FanConfig fixedCfg{};
    fixedCfg.mode = 2;
    fixedCfg.fixedPwm = 40;
    fc.configure(fixedCfg);
    gThmCtrl1 = 200u;
    failFanMsg = 0;
    assert(fc.apply(&dev, running, 50, false, fanSend) && fc.manualActive && fc.appliedPwm == 40);
    assert(fc.mode() == FanMode::ThmFixedPwm);
    assert(fc.apply(&dev, running, 86, false, fanSend) && fc.appliedPwm == 85);
    assert(fc.apply(&dev, running, 96, false, fanSend) && fc.appliedPwm == 100);
    assert(fc.apply(&dev, running, 60, true, fanSend) && !fc.manualActive && fc.appliedPwm == kFanAuto);

    // publishFields exposes live GFX/SOC/MEM voltages in mV when plausible.
    rn_smu13_metrics vm = makeSample(200, 50, 60, 45, 1600, 0, 0);
    vm.voltage[0] = 890;
    vm.voltage[1] = 950;
    vm.voltage[2] = 1350;
    u32 sawGfxMv = 0, sawSocMv = 0, sawMemMv = 0;
    publishFields(vm, 12345, mon, [&](const char *k, u64 v) {
        if (!strcmp(k, "vdd_gfx_mv")) sawGfxMv = static_cast<u32>(v);
        if (!strcmp(k, "vdd_soc_mv")) sawSocMv = static_cast<u32>(v);
        if (!strcmp(k, "vdd_mem_mv")) sawMemMv = static_cast<u32>(v);
    });
    assert(sawGfxMv == 890 && sawSocMv == 950 && sawMemMv == 1350);

    // DisableSmuFeaturesLow error leaves THM registers untouched.
    fc.configure(1);
    gThmCtrl1 = 200u;
    failFanMsg = 1;
    assert(!fc.apply(&dev, running, 80, false, fanSend));
    assert(fc.failed && !fc.manualActive && gThmCtrl0 == 0xABCD0010u && gThmCtrl2 == 0x00023850u);

    // 8. Normal band resets soft-max to 0xFFFF (automatic ceiling).
    ThermalGovernor gov2;
    gov2.mode = ControlMode::Apply;
    lastFreq = 0;
    rn_smu13_metrics idle = makeSample(1, 45, 52, 25, 600, 0, 0);
    for (int i = 0; i < 5; ++i) assert(gov2.tick(idle, 5, false, fakeSend));
    assert(gov2.band == ThermalBand::Light && lastFreq == 1550 && gov2.appliedMhz == 1550);
    rn_smu13_metrics busy = makeSample(2, 60, 70, 90, 2200, 1200, 45);
    assert(gov2.tick(busy, 80, true, fakeSend));
    assert(gov2.band == ThermalBand::Normal && lastFreq == 0xFFFFu && gov2.appliedMhz == 0);

    // 9. UtilizationSmoother damps sawtooth bursts, handles reset/clamp, preserves low load, decays to 0.
    {
        constexpr u64 kSec = 1000000000ull;
        UtilizationSmoother us;
        u64 t = kSec, b = 0;
        assert(us.update(t, b) == 0);                          // baseline only
        t += kSec; b += kSec / 4;
        assert(us.update(t, b) == 25);                         // first interval primes immediately
        // Alternating 0% / 25% sawtooth settles into a narrow band around ~12.5%.
        u32 lo = 100, hi = 0;
        for (int i = 0; i < 20; ++i) {
            t += kSec;
            if (i % 2 == 1) b += kSec / 4;
            const u32 pct = us.update(t, b);
            if (i >= 12) { if (pct < lo) lo = pct; if (pct > hi) hi = pct; }
        }
        assert(lo >= 10 && hi <= 15 && (hi - lo) <= 4);
        // Idle decays cleanly all the way to exact 0.
        for (int i = 0; i < 40; ++i) { t += kSec; (void)us.update(t, b); }
        assert(us.smoothBp == 0 && us.update(t + kSec, b) == 0);
        // Counter decrease is clamped to 0% rather than wrapping.
        assert(us.update(t + 2 * kSec, b - 100) == 0);
        // Low steady desktop load (2%) stays visible.
        u64 t2 = kSec, b2 = 0;
        UtilizationSmoother low;
        (void)low.update(t2, b2);
        u32 pct2 = 0;
        for (int i = 0; i < 10; ++i) { t2 += kSec; b2 += 20000000ull; pct2 = low.update(t2, b2); }
        assert(pct2 == 2);
        // Over-100% dual-queue burst clamps cleanly to 100%.
        t2 += kSec; b2 += 3 * kSec;
        assert(low.update(t2, b2) <= 100 && low.smoothBp <= 10000);
    }

    puts("smu13_policy_test: ok");
    return 0;
}
