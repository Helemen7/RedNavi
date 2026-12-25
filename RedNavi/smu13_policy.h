// SPDX-License-Identifier: BSD-3-Clause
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

constexpr u32 kSamplePeriodMs = 1000;
constexpr u32 kDpmFeatureGfxclkBit = 1u << 1;
constexpr u32 kDpmFeatureThrottlersBit = 1u << 24;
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

template <class Read>
inline const char *checkSetup(const rn_device &gpu, u64 vramBase, Read read,
                              u32 *outFwVersion = nullptr, u32 *outDriverIf = nullptr) {
    const u32 mp1 = gpu.reg_offset[RN_MP1_HWIP][0][0];
    if (!gpu.rmmio || !mp1 || mp1 != read("smu-info", "mp1_base") ||
        (static_cast<u64>(mp1) + mmMP1_SMN_C2PMSG_90 + 1) * 4 > gpu.rmmio_size) {
        return "invalid MP1 mapping";
    }
    const u32 fwVer = read("smu-info", "smu_version_arg");
    const u32 drvIf = read("smu-info", "driver_if_version_arg");
    if (read("smu-info", "smu_version_rc") || !fwVer || fwVer == ~0u ||
        read("smu-info", "driver_if_version_rc") || !drvIf || drvIf == ~0u) {
        return "SMU version query failed";
    }
    const u64 table = vramBase + RN_SMU_DRIVER_TABLE_OFF;
    if (read("smu-info", "drv_hi_rc") || read("smu-info", "drv_lo_rc") ||
        read("smu-info", "drv_hi_arg") != static_cast<u32>(table >> 32) ||
        read("smu-info", "drv_lo_arg") != static_cast<u32>(table) ||
        read("smu-info", "enable_all_rc") || read("smu-info", "running_lo_rc") ||
        read("smu-info", "running_hi_rc")) {
        return "incomplete SMU setup";
    }
    if (outFwVersion) *outFwVersion = fwVer;
    if (outDriverIf) *outDriverIf = drvIf;
    return nullptr;
}

template <class Reject>
inline bool validFields(const rn_smu13_metrics &m, Reject reject) {
    bool ok = true;
    auto check = [&](const char *key, u32 value, u32 low, u32 high) {
        if (value < low || value > high) { reject(key, value); ok = false; }
    };
    check("bad_edge", m.temperature[0], 1, 160);
    check("bad_hotspot", m.temperature[1], 1, 160);
    check("bad_socket", m.socketPower, 1, 1000);
    check("bad_gfxclk", m.gfxclkPostDs, 0, 6000);
    check("bad_uclk", m.uclkPostDs, 0, 6000);
    check("bad_fclk", m.fclkPostDs, 0, 6000);
    check("bad_socclk", m.currClock[1], 0, 6000);
    if (m.temperature[1] + 5u < m.temperature[0]) {
        reject("inconsistent_temperatures", 1);
        ok = false;
    }
    return ok;
}

inline bool plausible(const rn_smu13_metrics &m) {
    return validFields(m, [](const char *, u32) {});
}

enum class SampleResult : u32 { Priming, Fresh, Stale, Stalled, Invalid, Failed };
enum class SampleStage : u32 { Setup, Mailbox, AddressHigh, AddressLow, Transfer, Decode, Freshness };
enum class CounterMode : u32 { Unknown = 0, Monotonic = 1, PerInterval = 2 };

inline const char *counterModeName(CounterMode mode) {
    switch (mode) {
    case CounterMode::Monotonic: return "monotonic";
    case CounterMode::PerInterval: return "per-interval";
    default: return "unknown";
    }
}

struct MetricsMonitor {
    bool primed = false;
    bool stopped = true;
    bool provisional = false;
    u32 fwVersion = 0;
    u32 driverIf = 0;
    u32 refDriverIf = 0;
    u32 lastCounter = 0;
    u32 repeats = 0;
    u32 counterDrops = 0;
    int error = 0;
    SampleStage stage = SampleStage::Setup;
    CounterMode counterMode = CounterMode::Unknown;
    u64 destination = 0;
    uint8_t lastBytes[sizeof(rn_smu13_metrics)] {};

    template <class Read>
    const char *start(const rn_device &gpu, u64 vramBase, u32 expectedRefIf, Read read) {
        *this = {};
        if (const char *reason = checkSetup(gpu, vramBase, read, &fwVersion, &driverIf)) return reason;
        refDriverIf = expectedRefIf;
        provisional = expectedRefIf != 0 && driverIf != expectedRefIf;
        destination = vramBase + RN_SMU_DRIVER_TABLE_OFF;
        stopped = false;
        return nullptr;
    }

    // Caller must hold smuLock across all three mailbox commands and the table copy.
    SampleResult sample(rn_device *adev, rn_smu13_metrics &m) {
        if (stopped) return SampleResult::Failed;
        stopped = true;
        stage = SampleStage::Mailbox;
        if (RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90) != PPSMC_Result_OK) {
            error = -EIO;
            return SampleResult::Failed;
        }
        stage = SampleStage::AddressHigh;
        error = rn_smu13_send(adev, PPSMC_MSG_SetDriverDramAddrHigh, static_cast<u32>(destination >> 32), nullptr, nullptr, 100000);
        if (error) return SampleResult::Failed;
        stage = SampleStage::AddressLow;
        error = rn_smu13_send(adev, PPSMC_MSG_SetDriverDramAddrLow, static_cast<u32>(destination), nullptr, nullptr, 100000);
        if (error) return SampleResult::Failed;
        stage = SampleStage::Transfer;
        error = rn_smu13_read_metrics(adev, RN_SMU_DRIVER_TABLE_OFF, &m);
        if (error) return SampleResult::Failed;
        stage = SampleStage::Decode;
        if (!plausible(m)) return SampleResult::Invalid;
        stage = SampleStage::Freshness;
        const bool samePayload = primed && memcmp(lastBytes, &m, sizeof(m)) == 0;
        if (primed) {
            if (samePayload && m.metricsCounter == lastCounter) {
                if (++repeats >= 3) return SampleResult::Stalled;
                stopped = false;
                return SampleResult::Stale;
            }
            if (m.metricsCounter < lastCounter) {
                // PMFW may reset MetricsCounter after writing each interval table.
                // Accept when non-zero and payload/fields stay valid; record the mode.
                if (m.metricsCounter == 0 && samePayload) return SampleResult::Invalid;
                counterMode = CounterMode::PerInterval;
                ++counterDrops;
            } else if (m.metricsCounter > lastCounter && counterMode == CounterMode::Unknown) {
                counterMode = CounterMode::Monotonic;
            }
        }
        const bool first = !primed;
        primed = true;
        lastCounter = m.metricsCounter;
        memcpy(lastBytes, &m, sizeof(m));
        repeats = 0;
        stopped = false;
        return first ? SampleResult::Priming : SampleResult::Fresh;
    }

    template <class Add>
    void diagnostics(const rn_smu13_metrics &m, Add add) const {
        add("stage", static_cast<u32>(stage));
        add("driver_if_version", driverIf);
        add("ref_driver_if_version", refDriverIf);
        if (primed) add("previous_counter", lastCounter);
        if (counterDrops) add("counter_drops", counterDrops);
        if (stage != SampleStage::Decode && stage != SampleStage::Freshness) return;
        add("counter", m.metricsCounter);
        if (stage == SampleStage::Freshness) {
            if (repeats) add("repeats", repeats);
            return;
        }
        const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&m);
        bool zero = true, ones = true;
        for (size_t i = 0; i < sizeof(m); ++i) {
            zero &= bytes[i] == 0;
            ones &= bytes[i] == 0xFF;
        }
        if (zero) add("empty_prefix", 1);
        else if (ones) add("all_ones_prefix", 1);
        else validFields(m, add);
    }
};

template <class Add>
inline void publishFields(const rn_smu13_metrics &m, u64 now, const MetricsMonitor &mon, Add add) {
    add("sample_uptime_ns", now);
    add("counter", m.metricsCounter);
    add("counter_drops", mon.counterDrops);
    add("telemetry_provisional", mon.provisional ? 1u : 0u);
    add("driver_if_version", mon.driverIf);
    add("temp_edge_c", m.temperature[0]);
    add("temp_hotspot_c", m.temperature[1]);
    if (m.temperature[4] && m.temperature[4] <= 160) add("temp_mem_c", m.temperature[4]);
    add("socket_power_w", m.socketPower);
    if (m.boardPower && m.boardPower <= 1000) add("board_power_w", m.boardPower);
    add("gfxclk_mhz", m.gfxclkPostDs);
    add("uclk_mhz", m.uclkPostDs);
    add("fclk_mhz", m.fclkPostDs);
    add("socclk_mhz", m.currClock[1]);
    if (m.currClock[0] <= 6000) add("gfxclk_current_mhz", m.currClock[0]);
    if (m.currClock[2] <= 6000) add("uclk_current_mhz", m.currClock[2]);
    if (m.fanRpm <= 20000) add("fan_rpm", m.fanRpm);
    if (m.fanPwm <= 100) add("fan_pwm_pct", m.fanPwm);
    if (m.gfxActivity <= 100) add("gfx_activity_pct", m.gfxActivity);
    if (m.uclkActivity <= 100) add("uclk_activity_pct", m.uclkActivity);
}

enum class ThermalBand : u32 { Normal, Light, Warm, Hot };
enum class ControlMode : u32 { Off, Preview, Apply };

inline ControlMode selectControlMode(u32 arg, bool pinned, u32 runningLow,
                                     bool provisional, bool allowUnverified) {
    if (arg == 1) return ControlMode::Preview;
    if (arg != 2 || pinned || runningLow == ~0u) return ControlMode::Off;
    if (provisional && !allowUnverified) return ControlMode::Off;
    constexpr u32 required = kDpmFeatureGfxclkBit | kDpmFeatureThrottlersBit;
    if ((runningLow & required) != required) return ControlMode::Off;
    return ControlMode::Apply;
}

struct LoadTracker {
    u64 at = 0, completed = 0;
    // Returns 101 when no valid interval was measured (never infer idle on a gap).
    u32 update(u64 now, u64 busy) {
        const u64 elapsed = now - at, jobs = busy - completed;
        const bool ok = at && now > at && busy >= completed &&
                        elapsed >= 500000000ull && elapsed <= 2500000000ull;
        at = now;
        completed = busy;
        if (!ok) return 101;
        return jobs >= elapsed ? 100 : static_cast<u32>(jobs * 100 / elapsed);
    }
};

struct ThermalGovernor {
    ControlMode mode = ControlMode::Off;
    ThermalBand band = ThermalBand::Normal;
    u32 light = 0, cooling = 0, good = 0;
    u32 floorMhz = 0, ceilingMhz = 0, appliedMhz = 0, targetMhz = 0;
    int error = 0;

    void pause() { light = cooling = good = 0; }

    void decide(u32 hotspotC, u32 loadPct, bool pending) {
        if (hotspotC >= 95) {
            band = ThermalBand::Hot;
            light = cooling = 0;
        } else if (band == ThermalBand::Hot || band == ThermalBand::Warm) {
            const u32 release = band == ThermalBand::Hot ? 88 : 78;
            cooling = hotspotC <= release ? cooling + 1 : 0;
            if (cooling >= 5) {
                band = band == ThermalBand::Hot ? ThermalBand::Warm : ThermalBand::Normal;
                cooling = 0;
            }
        } else if (hotspotC >= 85) {
            band = ThermalBand::Warm;
            light = 0;
        } else if (pending || loadPct > 5) {
            band = ThermalBand::Normal;
            light = 0;
        } else {
            if (light < 5) ++light;
            if (light == 5) band = ThermalBand::Light;
        }
    }

    template <class Send>
    bool tick(const rn_smu13_metrics &m, u32 loadPct, bool pending, Send send) {
        if (mode == ControlMode::Off || error) return !error;
        if (!plausible(m)) {
            error = -EINVAL;
            return false;
        }
        if (loadPct > 100) {
            pause();
            return true;
        }
        decide(m.temperature[1], loadPct, pending);
        if (good < 3) ++good;
        if (mode == ControlMode::Preview || good < 3) return true;
        if (!ceilingMhz) {
            error = send(PPSMC_MSG_GetMinDpmFreq, 0, &floorMhz);
            if (error) return false;
            error = send(PPSMC_MSG_GetMaxDpmFreq, 0, &ceilingMhz);
            if (error) return false;
            if (floorMhz < 100 || floorMhz >= ceilingMhz || ceilingMhz > 4000) {
                error = -ERANGE;
                return false;
            }
        }
        const u32 span = ceilingMhz - floorMhz;
        // With DisallowGfxOff active, SMU 13.0.7 holds 2900 MHz / 71 W at 0% idle unless Light
        // band sets a soft ceiling. Use floor + span/3 (~1136 MHz on RX 7600: ~2x faster than the
        // old 585 MHz cap, smooth even on frame 1) and exit Light immediately at >5% load (no deadband).
        targetMhz = band == ThermalBand::Hot ? floorMhz
                  : (band == ThermalBand::Warm || band == ThermalBand::Light) ? floorMhz + span / 3
                  : ceilingMhz;
        if (targetMhz == appliedMhz || (!appliedMhz && targetMhz == ceilingMhz)) return true;
        const u32 reqArg = targetMhz == ceilingMhz ? 0xFFFFu : targetMhz;
        error = send(PPSMC_MSG_SetSoftMaxByFreq, reqArg, nullptr);
        if (error) return false;
        appliedMhz = targetMhz == ceilingMhz ? 0u : targetMhz;
        return true;
    }
};

struct FanCurvePoint {
    uint8_t tempC;
    uint8_t pwmPct;
};

inline constexpr FanCurvePoint kDefaultFanCurve[] = {
    {45, 0},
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

// OverDriveTable_t uploads are blocked unless driver_if_version matches a
// verified layout and firmware FAN_CONTROL is active.
inline bool canOverrideFan(u32 driverIfVersion, u32 verifiedOdIfVersion,
                           u32 runningLow) {
    return verifiedOdIfVersion != 0 && driverIfVersion == verifiedOdIfVersion &&
           runningLow != ~0u && (runningLow & kDpmFeatureFanControlBit) != 0;
}

// Pure linear interpolation with hysteresis on step-down and fail-safe kFanAuto
// on stale/invalid telemetry so PMFW retains thermal protection.
inline uint8_t computeFanTargetPwm(u32 hotspotC, uint8_t previousPwm,
                                   const FanCurvePoint *curve, size_t count,
                                   uint8_t minPwm, bool zeroRpmEnabled,
                                   uint8_t zeroRpmStopTemp, bool staleOrInvalid,
                                   uint32_t stepDownHysteresisC = 4) {
    if (staleOrInvalid || !validateFanCurve(curve, count) || minPwm > 100) return kFanAuto;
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
    if (target > 0 && target < minPwm) target = minPwm;
    if (previousPwm != kFanAuto && target < previousPwm) {
        const u32 cooled = hotspotC + stepDownHysteresisC;
        const uint8_t held = computeFanTargetPwm(cooled, kFanAuto, curve, count, minPwm,
                                                 zeroRpmEnabled, zeroRpmStopTemp, false, 0);
        if (held > target) return previousPwm < held ? previousPwm : held;
    }
    return target;
}

enum class FanMode : u32 { PmfwAuto = 0, ThmManualCurve = 1, OdFanCurve = 2 };

inline const char *fanModeName(FanMode mode) {
    switch (mode) {
    case FanMode::ThmManualCurve: return "thm-manual-curve";
    case FanMode::OdFanCurve: return "od-fan-curve";
    default: return "pmfw-auto";
    }
}

inline bool validateOdFanTable(const rn_smu13_0_7_od_table &t) {
    if (t.fanMode > SMU13_FAN_MODE_MANUAL_LINEAR || t.fanZeroRpmEnable > 1u) return false;
    for (unsigned i = 0; i < SMU13_OD_FAN_POINTS; i++) {
        if (t.fanLinearTempPoints[i] > 115u || t.fanLinearPwmPoints[i] > 100u) return false;
    }
    return true;
}

// THM 13.0.x static-PWM fan curve controller (matches Linux smu_v13_0_set_fan_speed_pwm):
// avoids OverDriveTable_t layout coupling across PMFW driver_if_version values.
// Fails safely back to PMFW auto fan control on any error, stale sample, or teardown.
struct FanController {
    bool enabled = false;
    bool manualActive = false;
    bool odActive = false;
    bool odSaved = false;
    bool odReadOk = false;
    bool failed = false;
    bool savedRegs = false;
    u32 duty100 = 0;
    u32 origCtrl0 = 0;
    u32 origCtrl2 = 0;
    uint8_t appliedPwm = kFanAuto;
    uint8_t lastTargetPwm = kFanAuto;
    int error = 0;
    rn_smu13_0_7_od_table bootOd {};
    rn_smu13_0_7_od_table activeOd {};

    void configure(u32 fanModeArg) {
        *this = {};
        enabled = fanModeArg == 1;
    }

    FanMode mode() const {
        if (odActive) return FanMode::OdFanCurve;
        return manualActive ? FanMode::ThmManualCurve : FanMode::PmfwAuto;
    }

    template <class WriteOd>
    void restoreOdAuto(WriteOd writeOd) {
        if (!odActive) return;
        if (odSaved) (void)writeOd(&bootOd);
        odActive = false;
    }

    // SMU 13.0.7 (RX 7600 / Navi 33) hardware 6-point linear fan curve via PMFW OverDriveTable_t.
    // Reads live boot table, validates layout sanity, modifies only fan curve & zero-RPM fields,
    // uploads via TransferTableDram2Smu(TABLE_OVERDRIVE), and verifies PMFW readback.
    template <class ReadOd, class WriteOd>
    bool applyOdCurve(u32 runningLow, bool staleOrInvalid, ReadOd readOd, WriteOd writeOd) {
        if (!enabled || failed) return true;
        if (staleOrInvalid) {
            restoreOdAuto(writeOd);
            return true;
        }
        if (odActive) return true;
        if (runningLow == ~0u || (runningLow & kDpmFeatureFanControlBit) == 0) {
            error = -EOPNOTSUPP;
            failed = true;
            return false;
        }
        rn_smu13_0_7_od_table boot {};
        error = readOd(&boot);
        if (error) {
            failed = true;
            return false;
        }
        bootOd = boot;
        odReadOk = true;
        if (!validateOdFanTable(boot)) {
            error = -EPROTO;
            failed = true;
            return false;
        }
        rn_smu13_0_7_od_table next = boot;
        static constexpr u8 kTemp[5] = {35u, 50u, 62u, 72u, 82u};
        static constexpr u8 kPwm[5]  = {30u, 45u, 62u, 78u, 95u};
        for (unsigned i = 0; i < 5u; i++) {
            next.fanLinearTempPoints[i] = kTemp[i];
            next.fanLinearPwmPoints[i] = kPwm[i];
        }
        if (boot.fanLinearTempPoints[5] < 85u || boot.fanLinearTempPoints[5] > 105u ||
            boot.fanLinearPwmPoints[5] < 95u || boot.fanLinearPwmPoints[5] > 100u) {
            next.fanLinearTempPoints[5] = 92u;
            next.fanLinearPwmPoints[5] = 100u;
        }
        next.fanMode = SMU13_FAN_MODE_MANUAL_LINEAR;
        next.fanZeroRpmEnable = 0u;
        next.featureCtrlMask |= (1u << SMU13_OD_FEATURE_FAN_CURVE_BIT) | (1u << SMU13_OD_FEATURE_ZERO_FAN_BIT);
        error = writeOd(&next);
        if (error) {
            failed = true;
            return false;
        }
        rn_smu13_0_7_od_table verify {};
        error = readOd(&verify);
        if (error || verify.fanMode != SMU13_FAN_MODE_MANUAL_LINEAR) {
            (void)writeOd(&boot);
            error = error ? error : -EIO;
            failed = true;
            return false;
        }
        activeOd = verify;
        odSaved = true;
        odActive = true;
        return true;
    }

    template <class Send>
    void restoreAuto(rn_device *adev, Send send) {
        lastTargetPwm = kFanAuto;
        appliedPwm = kFanAuto;
        if (!manualActive) return;
        if (adev && adev->rmmio && savedRegs && adev->reg_offset[RN_THM_HWIP][0][0] != 0) {
            const u32 thm = adev->reg_offset[RN_THM_HWIP][0][0];
            if ((static_cast<u64>(thm) + regCG_FDO_CTRL2 + 1) * 4 <= adev->rmmio_size) {
                WREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL0, origCtrl0);
                WREG32_SOC15(RN_THM, 0, regCG_FDO_CTRL2, origCtrl2);
            }
        }
        (void)send(PPSMC_MSG_EnableSmuFeaturesLow, kDpmFeatureFanControlBit, nullptr);
        manualActive = false;
        savedRegs = false;
    }

    template <class Send>
    bool apply(rn_device *adev, u32 runningLow, u32 hotspotC, bool staleOrInvalid, Send send) {
        const size_t nCurve = sizeof(kDefaultFanCurve) / sizeof(kDefaultFanCurve[0]);
        const uint8_t target = computeFanTargetPwm(
            hotspotC, lastTargetPwm, kDefaultFanCurve, nCurve, 30, true, 50, staleOrInvalid);
        if (!enabled || failed) {
            lastTargetPwm = target;
            return true;
        }
        if (staleOrInvalid || target == kFanAuto) {
            restoreAuto(adev, send);
            return true;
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
