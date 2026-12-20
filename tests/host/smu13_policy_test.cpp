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
static uint8_t gTable[sizeof(rn_smu13_metrics)];

extern "C" u32 rn_rreg32(rn_device *, u32 reg) {
    if (reg == 0x16000 + mmMP1_SMN_C2PMSG_90) return gResp;
    return 0;
}
extern "C" void rn_wreg32(rn_device *, u32 reg, u32 val) {
    if (reg == 0x16000 + mmMP1_SMN_C2PMSG_66) {
        if (gMsgCount < 16) gMsgs[gMsgCount++] = val;
        if (gFailMsg && val == gFailMsg) gResp = PPSMC_Result_Failed;
        else gResp = PPSMC_Result_OK;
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

    puts("smu13_policy_test: ok");
    return 0;
}
