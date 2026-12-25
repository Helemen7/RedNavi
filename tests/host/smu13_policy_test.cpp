// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "smu13_policy.h"

static uint32_t gResp;
static uint32_t gThmCtrl0, gThmCtrl1, gThmCtrl2;

extern "C" u32 rn_rreg32(rn_device *, u32 reg) {
    if (reg == 0x16000 + mmMP1_SMN_C2PMSG_90) return gResp;
    if (reg == 0x16600 + regCG_FDO_CTRL0) return gThmCtrl0;
    if (reg == 0x16600 + regCG_FDO_CTRL1) return gThmCtrl1;
    if (reg == 0x16600 + regCG_FDO_CTRL2) return gThmCtrl2;
    return 0;
}
extern "C" void rn_wreg32(rn_device *, u32 reg, u32 val) {
    if (reg == 0x16000 + mmMP1_SMN_C2PMSG_66) gResp = PPSMC_Result_OK;
    else if (reg == 0x16600 + regCG_FDO_CTRL0) gThmCtrl0 = val;
    else if (reg == 0x16600 + regCG_FDO_CTRL2) gThmCtrl2 = val;
}
extern "C" u32 rn_vram_rd32(rn_device *, u64) { return 0; }
extern "C" void rn_vram_wr32(rn_device *, u64, u32) {}
extern "C" void rn_delay_us(unsigned long) {}
extern "C" void rn_sleep_ms(unsigned long) {}
extern "C" u64 rn_now_ns(void) { static u64 t; return t += 1000; }

int main() {
    using namespace rn_smu13;
    rn_device dev = {};
    dev.rmmio = reinterpret_cast<volatile u8 *>(1);
    dev.rmmio_size = 0x100000;
    dev.reg_offset[RN_MP1_HWIP][0][0] = 0x16000;
    gResp = PPSMC_Result_OK;

    // 1. Temperature plausibility check rejects 0, out-of-range, and inverted edge/hotspot.
    rn_smu13_metrics tm = {};
    tm.temperature[0] = 48;
    tm.temperature[1] = 56;
    assert(temperaturesPlausible(tm));
    tm.temperature[1] = 0;
    assert(!temperaturesPlausible(tm));
    tm.temperature[0] = 80;
    tm.temperature[1] = 60;
    assert(!temperaturesPlausible(tm));
    tm.temperature[0] = 45;
    tm.temperature[1] = 165;
    assert(!temperaturesPlausible(tm));

    // 2. Fan curve validation, interpolation, minPwm with zero-RPM off, hysteresis, and fail-safe.
    const size_t nCurve = sizeof(kDefaultFanCurve) / sizeof(kDefaultFanCurve[0]);
    assert(validateFanCurve(kDefaultFanCurve, nCurve));
    assert(computeFanTargetPwm(40, kFanAuto, kDefaultFanCurve, nCurve, 30, true, 50, false) == 0);
    assert(computeFanTargetPwm(40, kFanAuto, kDefaultFanCurve, nCurve, 30, false, 0, false) == 30);
    assert(computeFanTargetPwm(45, kFanAuto, kDefaultFanCurve, nCurve, 30, false, 0, false) == 30);
    const FanCurvePoint zeroStart[] = {{45, 0}, {55, 30}, {90, 100}};
    assert(computeFanTargetPwm(40, kFanAuto, zeroStart, 3, 30, false, 0, false) == 30);
    assert(computeFanTargetPwm(65, kFanAuto, kDefaultFanCurve, nCurve, 30, false, 0, false) == 45);
    assert(computeFanTargetPwm(75, kFanAuto, kDefaultFanCurve, nCurve, 30, false, 0, false) == 65);
    assert(computeFanTargetPwm(72, 65, kDefaultFanCurve, nCurve, 30, false, 0, false) == 65);
    assert(computeFanTargetPwm(96, 50, kDefaultFanCurve, nCurve, 30, false, 0, false) == 100);
    assert(computeFanTargetPwm(65, 50, kDefaultFanCurve, nCurve, 30, false, 0, true) == kFanAuto);
    assert(computeFanTargetPwm(0, 50, kDefaultFanCurve, nCurve, 30, false, 0, false) == kFanAuto);

    // 3. THM 13.0.x FanController: opt-in, validates duty100/THM, disables FAN_CONTROL once,
    //    applies PWM with hysteresis, restores registers + FAN_CONTROL on stale/teardown.
    const u32 running = kDpmFeatureFanControlBit;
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
    assert(!fc.manualActive && fanCalls == 0 && fc.lastTargetPwm == 100);

    fc.configure(1);
    assert(fc.apply(&dev, running, 95, false, fanSend));
    assert(fc.manualActive && fc.appliedPwm == 100 && fanCalls == 1);
    assert(fanMsg == PPSMC_MSG_DisableSmuFeaturesLow && fanArg == kDpmFeatureFanControlBit);
    assert((gThmCtrl0 & CG_FDO_CTRL0__FDO_STATIC_DUTY_MASK) == 200u);
    assert((gThmCtrl0 & ~CG_FDO_CTRL0__FDO_STATIC_DUTY_MASK) == 0xABCD0000u);
    assert((gThmCtrl2 & CG_FDO_CTRL2__TMIN_MASK) == 0u);
    assert(REG_GET_FIELD(gThmCtrl2, CG_FDO_CTRL2, FDO_PWM_MODE) == RN_FDO_PWM_MODE_STATIC);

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

    // DisableSmuFeaturesLow error leaves THM registers untouched.
    fc.configure(1);
    gThmCtrl1 = 200u;
    failFanMsg = 1;
    assert(!fc.apply(&dev, running, 80, false, fanSend));
    assert(fc.failed && !fc.manualActive && gThmCtrl0 == 0xABCD0010u && gThmCtrl2 == 0x00023850u);

    // EnableSmuFeaturesLow failure inside restoreAuto drives 100% static duty,
    // keeps manualActive set, and recovers cleanly once the SMU answers again.
    fc.configure(1);
    gThmCtrl0 = 0xABCD0010u;
    gThmCtrl1 = 200u;
    gThmCtrl2 = 0x00023850u;
    failFanMsg = 0;
    assert(fc.apply(&dev, running, 65, false, fanSend));
    assert(fc.manualActive && fc.appliedPwm == 45);
    assert((gThmCtrl0 & CG_FDO_CTRL0__FDO_STATIC_DUTY_MASK) == 90u);
    failFanMsg = 1;
    assert(!fc.apply(&dev, running, 65, true, fanSend));
    assert(fc.manualActive && fc.failed && fc.restoreFailed && fc.appliedPwm == 100 && fc.error == -EREMOTEIO);
    assert((gThmCtrl0 & CG_FDO_CTRL0__FDO_STATIC_DUTY_MASK) == 200u);
    assert((gThmCtrl2 & CG_FDO_CTRL2__TMIN_MASK) == 0u);
    assert(REG_GET_FIELD(gThmCtrl2, CG_FDO_CTRL2, FDO_PWM_MODE) == RN_FDO_PWM_MODE_STATIC);
    failFanMsg = 0;
    assert(fc.apply(&dev, running, 65, true, fanSend));
    assert(!fc.manualActive && !fc.restoreFailed && fc.appliedPwm == kFanAuto);
    assert(gThmCtrl0 == 0xABCD0010u && gThmCtrl2 == 0x00023850u);

    puts("smu13_policy_test: ok");
    return 0;
}
