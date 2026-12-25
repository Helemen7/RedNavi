// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Generic SMU 13.0.x telemetry monitor, thermal/clock governor, and fan-curve
// policy. Pure C++ with no kernel dependencies (host-testable).
//
// Notes grounded in Linux smu13_driver_if_v13_0_7.h / smu13_driver_if_v13_0_0.h:
// - MetricsCounter may monotonically advance OR reset after each metrics write
//   (counting reads per update interval). Handle both modes while detecting a
//   truly frozen table via full payload equality.
// - Fan curves on SMU 13.0.x require OverDriveTable_t (TABLE_OVERDRIVE), whose
//   layout is tied to driver_if_version. Leave PMFW auto fan control in charge
//   unless a matching verified interface is present.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <linux/errno.h>
#include "smu13.h"

namespace rn_smu13 {

constexpr u32 kDpmFeatureFanControlBit = 1u << 30;
constexpr uint8_t kFanAuto = 0xFF;

static_assert(SMU13_TABLE_SMU_METRICS == 5 && PPSMC_MSG_TransferTableSmu2Dram == 0x12);
static_assert(offsetof(rn_smu13_metrics, gfxclkPostDs) == 0x38);
static_assert(offsetof(rn_smu13_metrics, uclkPostDs) == 0x40);
static_assert(offsetof(rn_smu13_metrics, metricsCounter) == 0x50);
static_assert(offsetof(rn_smu13_metrics, gfxActivity) == 0x68);
static_assert(offsetof(rn_smu13_metrics, socketPower) == 0x74);
static_assert(offsetof(rn_smu13_metrics, boardPower) == 0x76);
static_assert(offsetof(rn_smu13_metrics, temperature) == 0x78);
static_assert(offsetof(rn_smu13_metrics, fanPwm) == 0x96);
static_assert(offsetof(rn_smu13_metrics, fanRpm) == 0x98);

inline bool temperaturesPlausible(const rn_smu13_metrics &m) {
    if (m.temperature[0] < 1u || m.temperature[0] > 160u) return false;
    if (m.temperature[1] < 1u || m.temperature[1] > 160u) return false;
    return m.temperature[1] + 5u >= m.temperature[0];
}

struct FanCurvePoint {
    uint8_t tempC;
    uint8_t pwmPct;
};

inline constexpr FanCurvePoint kDefaultFanCurve[] = {
    {45, 30},
    {55, 30},
    {65, 45},
    {75, 65},
    {85, 85},
    {90, 100},
};

inline bool validateFanCurve(const FanCurvePoint *points, size_t count) {
    if (!points || count < 2) return false;
    for (size_t i = 0; i < count; ++i) {
        if (points[i].pwmPct > 100) return false;
        if (i > 0 && (points[i].tempC <= points[i - 1].tempC || points[i].pwmPct < points[i - 1].pwmPct))
            return false;
    }
    return points[count - 1].tempC <= 95 && points[count - 1].pwmPct >= 80;
}

// Pure linear interpolation with hysteresis on step-down and fail-safe kFanAuto
// on stale/invalid telemetry so PMFW retains thermal protection.
inline uint8_t computeFanTargetPwm(u32 hotspotC, uint8_t previousPwm,
                                   const FanCurvePoint *curve, size_t count,
                                   uint8_t minPwm, bool zeroRpmEnabled,
                                   uint8_t zeroRpmStopTemp, bool staleOrInvalid,
                                   uint32_t stepDownHysteresisC = 4) {
    if (staleOrInvalid || hotspotC == 0 || hotspotC > 160 || !validateFanCurve(curve, count) || minPwm > 100)
        return kFanAuto;
    if (hotspotC >= 95) return 100;
    uint8_t target = curve[count - 1].pwmPct;
    if (zeroRpmEnabled && hotspotC <= zeroRpmStopTemp) {
        target = 0;
    } else if (hotspotC <= curve[0].tempC) {
        target = curve[0].pwmPct;
    } else {
        for (size_t i = 1; i < count; ++i) {
            if (hotspotC <= curve[i].tempC) {
                const u32 dt = curve[i].tempC - curve[i - 1].tempC;
                const u32 dp = curve[i].pwmPct - curve[i - 1].pwmPct;
                target = static_cast<uint8_t>(curve[i - 1].pwmPct + ((hotspotC - curve[i - 1].tempC) * dp) / dt);
                break;
            }
        }
    }
    if ((!zeroRpmEnabled || target > 0) && target < minPwm) target = minPwm;
    if (previousPwm != kFanAuto && target < previousPwm) {
        const u32 cooled = hotspotC + stepDownHysteresisC;
        const uint8_t held = computeFanTargetPwm(cooled, kFanAuto, curve, count, minPwm,
                                                 zeroRpmEnabled, zeroRpmStopTemp, false, 0);
        if (held > target) return previousPwm < held ? previousPwm : held;
    }
    return target;
}

enum class FanMode : u32 { PmfwAuto = 0, ThmManualCurve = 1, ThmFixedPwm = 2 };

inline const char *fanModeName(FanMode mode) {
    if (mode == FanMode::ThmManualCurve) return "thm-manual-curve";
    if (mode == FanMode::ThmFixedPwm) return "thm-fixed-pwm";
    return "pmfw-auto";
}

struct FanConfig {
    u32 mode = 0; // 0: pmfw auto, 1: thm dynamic curve, 2: thm fixed PWM (thermal-floor protected)
    uint8_t minPwm = 30;
    bool zeroRpmEnabled = true;
    uint8_t zeroRpmStopTemp = 50;
    uint8_t fixedPwm = 50;
};

// THM 13.0.x static-PWM fan curve controller (matches Linux smu_v13_0_set_fan_speed_pwm):
// avoids OverDriveTable_t layout coupling across PMFW driver_if_version values.
// Fails safely back to PMFW auto fan control on any error, stale sample, or teardown.
struct FanController {
    bool enabled = false;
    bool manualActive = false;
    bool failed = false;
    bool restoreFailed = false;
    bool savedRegs = false;
    FanConfig cfg {};
    u32 duty100 = 0;
    u32 lastThmBase = 0, lastCtrl0 = 0, lastCtrl1 = 0, lastCtrl2 = 0;
    u32 origCtrl0 = 0;
    u32 origCtrl2 = 0;
    uint8_t appliedPwm = kFanAuto;
    uint8_t lastTargetPwm = kFanAuto;
    int error = 0;

    void configure(const FanConfig &c) {
        *this = {};
        cfg = c;
        if (cfg.minPwm > 100) cfg.minPwm = 30;
        if (cfg.zeroRpmStopTemp < 30 || cfg.zeroRpmStopTemp > 65) cfg.zeroRpmStopTemp = 50;
        if (cfg.fixedPwm < 20) cfg.fixedPwm = 20;
        if (cfg.fixedPwm > 100) cfg.fixedPwm = 100;
        enabled = (cfg.mode == 1u || cfg.mode == 2u);
    }

    void configure(u32 fanModeArg) {
        FanConfig c {};
        c.mode = fanModeArg;
        configure(c);
    }

    FanMode mode() const {
        if (!manualActive) return FanMode::PmfwAuto;
        return cfg.mode == 2u ? FanMode::ThmFixedPwm : FanMode::ThmManualCurve;
    }

    template <class Send>
    bool restoreAuto(rn_device *adev, Send send) {
        lastTargetPwm = kFanAuto;
        if (!manualActive) {
            appliedPwm = kFanAuto;
            return true;
        }
        const int rc = send(PPSMC_MSG_EnableSmuFeaturesLow, kDpmFeatureFanControlBit, nullptr);
        if (rc) {
            error = rc;
            failed = true;
            restoreFailed = true;
            // PMFW fan control did not come back on: force 100% static duty,
            // keep manualActive and savedRegs set so later retries/teardown can restore.
            if (adev && adev->rmmio && adev->reg_offset[RN_THM_HWIP][0][0] != 0) {
                const u32 thm = adev->reg_offset[RN_THM_HWIP][0][0];
                if ((static_cast<u64>(thm) + regCG_FDO_CTRL2 + 1) * 4 <= adev->rmmio_size) {
                    const u32 cur0 = RREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL0);
                    WREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL0,
                                 REG_SET_FIELD(cur0, CG_FDO_CTRL0, FDO_STATIC_DUTY, duty100));
                    u32 cur2 = RREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL2);
                    cur2 = REG_SET_FIELD(cur2, CG_FDO_CTRL2, TMIN, 0u);
                    cur2 = REG_SET_FIELD(cur2, CG_FDO_CTRL2, FDO_PWM_MODE, RN_FDO_PWM_MODE_STATIC);
                    WREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL2, cur2);
                }
            }
            appliedPwm = 100u;
            return false;
        }
        if (adev && adev->rmmio && savedRegs && adev->reg_offset[RN_THM_HWIP][0][0] != 0) {
            const u32 thm = adev->reg_offset[RN_THM_HWIP][0][0];
            if ((static_cast<u64>(thm) + regCG_FDO_CTRL2 + 1) * 4 <= adev->rmmio_size) {
                WREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL0, origCtrl0);
                WREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL2, origCtrl2);
            }
        }
        appliedPwm = kFanAuto;
        manualActive = false;
        savedRegs = false;
        restoreFailed = false;
        return true;
    }

    template <class Send>
    bool apply(rn_device *adev, u32 runningLow, u32 hotspotC, bool staleOrInvalid, Send send) {
        const size_t nCurve = sizeof(kDefaultFanCurve) / sizeof(kDefaultFanCurve[0]);
        uint8_t target = computeFanTargetPwm(
            hotspotC, lastTargetPwm, kDefaultFanCurve, nCurve,
            cfg.minPwm, cfg.zeroRpmEnabled, cfg.zeroRpmStopTemp, staleOrInvalid);
        if (cfg.mode == 2u && !staleOrInvalid) {
            target = cfg.fixedPwm;
            if (hotspotC >= 95u) target = 100u;
            else if (hotspotC >= 85u && target < 85u) target = 85u;
        }
        if (!enabled) {
            lastTargetPwm = target;
            return true;
        }
        if (failed) {
            if (manualActive && restoreFailed) return restoreAuto(adev, send);
            lastTargetPwm = target;
            return true;
        }
        if (staleOrInvalid || target == kFanAuto) {
            return restoreAuto(adev, send);
        }
        if (!adev || !adev->rmmio || adev->reg_offset[RN_THM_HWIP][0][0] == 0 ||
            (static_cast<u64>(adev->reg_offset[RN_THM_HWIP][0][0]) + regCG_FDO_CTRL2 + 1) * 4 > adev->rmmio_size) {
            error = -ENODEV;
            failed = true;
            lastTargetPwm = target;
            return false;
        }
        if (!manualActive) {
            if (runningLow == ~0u || (runningLow & kDpmFeatureFanControlBit) == 0) {
                error = -EOPNOTSUPP;
                failed = true;
                lastTargetPwm = target;
                return false;
            }
            const u32 ctrl0 = RREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL0);
            const u32 ctrl1 = RREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL1);
            const u32 ctrl2 = RREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL2);
            const u32 d100 = REG_GET_FIELD(ctrl1, CG_FDO_CTRL1, FMAX_DUTY100);
            lastThmBase = adev->reg_offset[RN_THM_HWIP][0][0];
            lastCtrl0 = ctrl0;
            lastCtrl1 = ctrl1;
            lastCtrl2 = ctrl2;
            duty100 = d100;
            if (d100 == 0 || d100 > 255) {
                error = -ERANGE;
                failed = true;
                lastTargetPwm = target;
                return false;
            }
            origCtrl0 = ctrl0;
            origCtrl2 = ctrl2;
            savedRegs = true;
            duty100 = d100;
            error = send(PPSMC_MSG_DisableSmuFeaturesLow, kDpmFeatureFanControlBit, nullptr);
            if (error) {
                savedRegs = false;
                failed = true;
                lastTargetPwm = target;
                return false;
            }
            manualActive = true;
        }
        lastTargetPwm = target;
        if (target == appliedPwm) return true;
        u32 duty = (static_cast<u32>(target) * duty100 + 50u) / 100u;
        if (duty > duty100) duty = duty100;
        const u32 cur0 = RREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL0);
        WREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL0, REG_SET_FIELD(cur0, CG_FDO_CTRL0, FDO_STATIC_DUTY, duty));
        u32 cur2 = RREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL2);
        cur2 = REG_SET_FIELD(cur2, CG_FDO_CTRL2, TMIN, 0u);
        cur2 = REG_SET_FIELD(cur2, CG_FDO_CTRL2, FDO_PWM_MODE, RN_FDO_PWM_MODE_STATIC);
        WREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL2, cur2);
        appliedPwm = target;
        return true;
    }
};

} // namespace rn_smu13
