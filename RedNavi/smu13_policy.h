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

constexpr u32 kSamplePeriodMs = 200;
constexpr u32 kStallRepeats = 15;           // 15 * 200 ms = 3.0 s tolerance before declaring metrics stalled
constexpr u32 kDpmFeatureGfxclkBit = 1u << 1;

// Dynamic 4-band GFXCLK ladder & Navi 33 thermal envelope (200 ms sample period).
constexpr u32 kIdleBusyCeilingPct = 3;
constexpr u32 kDesktopBusyCeilingPct = 25;
constexpr u32 kMediumBusyCeilingPct = 55;
constexpr u32 kIdleEntrySamples = 10;      // 10 * 200 ms = 2.0 s settle before Idle (650 MHz)
constexpr u32 kBurstHoldSamples = 8;       // 8 * 200 ms = 1.6 s SoftMin hold across CPU gaps
constexpr u32 kThermalCoolSamples = 10;    // 10 * 200 ms = 2.0 s cooling hold per step-down
constexpr u32 kThermalHysteresisC = 4;     // -4 C step-down hysteresis

constexpr u32 kIdleMaxMhz = 650;
constexpr u32 kDesktopMaxMhz = 1250;
constexpr u32 kMediumMinMhz = 500;
constexpr u32 kMediumMaxMhz = 2000;
constexpr u32 kBurstMinMhz = 2450;

// Conservative stepped thermal envelope matching upstream's 85 C / 95 C defaults
// (AMD's RX 7600 TjMax is 110 C, so 85/90/95 C hotspot keeps >= 15 C headroom on
// third-party cards while still avoiding premature single-step cliffs).
// Thermal caps always override dynamic boost and reset SoftMin to floorMhz.
constexpr u32 kWarm1HotspotC = 85;
constexpr u32 kWarm1EdgeC = 75;
constexpr u32 kWarm1MaxMhz = 2450;
constexpr u32 kWarm2HotspotC = 90;
constexpr u32 kWarm2EdgeC = 80;
constexpr u32 kWarm2MaxMhz = 1900;
constexpr u32 kHotHotspotC = 95;
constexpr u32 kHotEdgeC = 85;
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
static_assert(offsetof(rn_smu13_metrics, vcn0Activity) == 0x6c);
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
                if (++repeats >= kStallRepeats) return SampleResult::Stalled;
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

// The load of the video engine: the busier of its two instances. More than 100 is no reading and is left out.
inline constexpr u32 vcnLoad(const rn_smu13_metrics &m) { return m.vcn0Activity > m.vcn1Activity ? m.vcn0Activity : m.vcn1Activity; }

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
    // currClock[0] is left out: on an RX 7600 (PMFW 0x526100) it reads 1200 at rest and under load alike.
    if (m.currClock[2] <= 6000) add("uclk_current_mhz", m.currClock[2]);
    if (m.fanRpm <= 20000) add("fan_rpm", m.fanRpm);
    if (m.fanPwm <= 100) add("fan_pwm_pct", m.fanPwm);
    if (m.gfxActivity <= 100) add("gfx_activity_pct", m.gfxActivity);
    if (m.uclkActivity <= 100) add("uclk_activity_pct", m.uclkActivity);
    if (vcnLoad(m) <= 100) add("vcn_activity_pct", vcnLoad(m));
}

enum class ThermalBand : u32 {
    Idle = 0,
    Desktop = 1,
    Medium = 2,
    Burst = 3,
    Warm1 = 4,
    Warm2 = 5,
    Hot = 6
};
enum class ControlMode : u32 { Off, Preview, Apply };

inline constexpr bool isThermalBand(ThermalBand b) {
    return b == ThermalBand::Warm1 || b == ThermalBand::Warm2 || b == ThermalBand::Hot;
}

inline const char *thermalBandName(ThermalBand b) {
    switch (b) {
    case ThermalBand::Idle: return "idle";
    case ThermalBand::Desktop: return "desktop";
    case ThermalBand::Medium: return "medium";
    case ThermalBand::Burst: return "burst";
    case ThermalBand::Warm1: return "warm1";
    case ThermalBand::Warm2: return "warm2";
    case ThermalBand::Hot: return "hot";
    default: return "unknown";
    }
}

inline constexpr u32 clampMhz(u32 v, u32 lo, u32 hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// Strictly when fast-boostable and currently in Idle (650 MHz), wake powerBurstSrc immediately
// on a single large non-compositor GFX IB (>= 512 dwords) or 2 non-compositor submits within 50 ms.
// Returns false in Desktop/Medium/Burst so 60 Hz wallpaper/UI at <= 25% load stays in Desktop (1250 MHz).
inline constexpr bool shouldIdleFastWake(bool fastBoostable, bool inIdle, bool gfx,
                                         u32 ibDwords, u64 prevNonCompNs, u64 nowNs) {
    if (!fastBoostable || !inIdle) return false;
    if (gfx && ibDwords >= 512u) return true;
    return prevNonCompNs != 0 && nowNs >= prevNonCompNs && (nowNs - prevNonCompNs) <= 50000000ull;
}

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
    // Accepts 80 ms .. 2500 ms intervals so 200 ms kSamplePeriodMs and 1 s tests both work.
    u32 update(u64 now, u64 busy) {
        const u64 elapsed = now - at, jobs = busy - completed;
        const bool ok = at && now > at && busy >= completed &&
                        elapsed >= 80000000ull && elapsed <= 2500000000ull;
        at = now;
        completed = busy;
        if (!ok) return 101;
        return jobs >= elapsed ? 100 : static_cast<u32>(jobs * 100 / elapsed);
    }
};

struct ThermalGovernor {
    ControlMode mode = ControlMode::Off;
    ThermalBand band = ThermalBand::Desktop;
    u32 idleTicks = 0, burstHold = 0, cooling = 0, good = 0;
    u32 floorMhz = 0, ceilingMhz = 0;
    u32 appliedMhz = 0, appliedMinMhz = 0;
    u32 targetMhz = 0, targetMinMhz = 0;
    bool maxApplied = false, minApplied = false, forceReapply = false;
    bool burstSuppressed = false;
    int error = 0;

    void pause() {
        idleTicks = burstHold = cooling = good = 0;
        burstSuppressed = false;
    }

    void resetApplied() {
        appliedMhz = 0;
        appliedMinMhz = 0;
        maxApplied = false;
        minApplied = false;
        forceReapply = true;
    }

    bool canFastBoost() const {
        return mode == ControlMode::Apply && !error && good >= 3 && ceilingMhz != 0 &&
               !isThermalBand(band) && band != ThermalBand::Burst && !burstSuppressed;
    }

    void decideDynamic(u32 loadPct, bool pending, bool recentSubmit, bool burstHint) {
        if (!burstHint || loadPct > kDesktopBusyCeilingPct) {
            burstSuppressed = false;
        }
        // burstHint enters Burst instantly out of Idle/Desktop/Medium, but once already in Burst
        // it only refreshes burstHold when measured load exceeds Desktop ceiling (> 25%).
        const bool allowHint = burstHint && !burstSuppressed &&
                               (band != ThermalBand::Burst || loadPct > kDesktopBusyCeilingPct);
        if (loadPct > kMediumBusyCeilingPct || allowHint) {
            band = ThermalBand::Burst;
            burstHold = kBurstHoldSamples;
            idleTicks = 0;
            return;
        }
        if (burstHold > 0) {
            --burstHold;
            if (burstHold > 0) {
                band = ThermalBand::Burst;
                idleTicks = 0;
                return;
            }
            if (burstHint && loadPct <= kDesktopBusyCeilingPct) {
                burstSuppressed = true;
            }
        }
        if (loadPct > kDesktopBusyCeilingPct) {
            band = ThermalBand::Medium;
            idleTicks = 0;
        } else if (loadPct > kIdleBusyCeilingPct || pending || recentSubmit) {
            band = ThermalBand::Desktop;
            idleTicks = 0;
        } else {
            if (idleTicks < kIdleEntrySamples) ++idleTicks;
            if (idleTicks >= kIdleEntrySamples) {
                band = ThermalBand::Idle;
            } else if (band != ThermalBand::Idle) {
                band = ThermalBand::Desktop;
            }
        }
    }

    void decide(u32 edgeC, u32 hotspotC, u32 loadPct, bool pending,
                bool recentSubmit = false, bool burstHint = false) {
        const bool hotNow = hotspotC >= kHotHotspotC || edgeC >= kHotEdgeC;
        const bool warm2Now = hotspotC >= kWarm2HotspotC || edgeC >= kWarm2EdgeC;
        const bool warm1Now = hotspotC >= kWarm1HotspotC || edgeC >= kWarm1EdgeC;

        if (hotNow) {
            band = ThermalBand::Hot;
            cooling = burstHold = idleTicks = 0;
            return;
        }
        if (band == ThermalBand::Hot) {
            const bool cooled = hotspotC <= (kHotHotspotC - kThermalHysteresisC) &&
                                edgeC <= (kHotEdgeC - kThermalHysteresisC);
            cooling = cooled ? cooling + 1 : 0;
            if (cooling >= kThermalCoolSamples) {
                band = ThermalBand::Warm2;
                cooling = 0;
            }
            burstHold = idleTicks = 0;
            return;
        }
        if (warm2Now) {
            band = ThermalBand::Warm2;
            cooling = burstHold = idleTicks = 0;
            return;
        }
        if (band == ThermalBand::Warm2) {
            const bool cooled = hotspotC <= (kWarm2HotspotC - kThermalHysteresisC) &&
                                edgeC <= (kWarm2EdgeC - kThermalHysteresisC);
            cooling = cooled ? cooling + 1 : 0;
            if (cooling >= kThermalCoolSamples) {
                band = ThermalBand::Warm1;
                cooling = 0;
            }
            burstHold = idleTicks = 0;
            return;
        }
        if (warm1Now) {
            band = ThermalBand::Warm1;
            cooling = burstHold = idleTicks = 0;
            return;
        }
        if (band == ThermalBand::Warm1) {
            const bool cooled = hotspotC <= (kWarm1HotspotC - kThermalHysteresisC) &&
                                edgeC <= (kWarm1EdgeC - kThermalHysteresisC);
            cooling = cooled ? cooling + 1 : 0;
            if (cooling < kThermalCoolSamples) {
                burstHold = idleTicks = 0;
                return;
            }
            cooling = 0;
        }
        decideDynamic(loadPct, pending, recentSubmit, burstHint);
    }

    void computeTargets(u32 *outMin, u32 *outMax) const {
        u32 maxM = ceilingMhz;
        u32 minM = floorMhz;
        switch (band) {
        case ThermalBand::Idle:
            maxM = clampMhz(kIdleMaxMhz, floorMhz, ceilingMhz);
            minM = floorMhz;
            break;
        case ThermalBand::Desktop:
            maxM = clampMhz(kDesktopMaxMhz, floorMhz, ceilingMhz);
            minM = floorMhz;
            break;
        case ThermalBand::Medium:
            maxM = clampMhz(kMediumMaxMhz, floorMhz, ceilingMhz);
            minM = clampMhz(kMediumMinMhz, floorMhz, maxM);
            break;
        case ThermalBand::Burst:
            maxM = ceilingMhz;
            minM = clampMhz(kBurstMinMhz, floorMhz, maxM);
            break;
        case ThermalBand::Warm1:
            maxM = clampMhz(kWarm1MaxMhz, floorMhz, ceilingMhz);
            minM = floorMhz;
            break;
        case ThermalBand::Warm2:
            maxM = clampMhz(kWarm2MaxMhz, floorMhz, ceilingMhz);
            minM = floorMhz;
            break;
        case ThermalBand::Hot:
            maxM = floorMhz;
            minM = floorMhz;
            break;
        }
        *outMin = minM;
        *outMax = maxM;
    }

    template <class Send>
    bool ensureDpmBounds(Send send) {
        if (ceilingMhz) return true;
        error = send(PPSMC_MSG_GetMinDpmFreq, 0, &floorMhz);
        if (error) return false;
        error = send(PPSMC_MSG_GetMaxDpmFreq, 0, &ceilingMhz);
        if (error) return false;
        if (floorMhz < 100 || floorMhz >= ceilingMhz || ceilingMhz > 4000) {
            error = -ERANGE;
            return false;
        }
        return true;
    }

    template <class Send>
    bool applyClocks(Send send) {
        if (!ensureDpmBounds(send)) return false;
        computeTargets(&targetMinMhz, &targetMhz);

        if (forceReapply) {
            // PMFW soft-limit state is unknown (e.g. after OD fan upload while previously in Burst):
            // 1) drop SoftMin to floorMhz first so SoftMax cannot be < active SoftMin,
            // 2) program SoftMax,
            // 3) raise SoftMin if targetMinMhz > floorMhz.
            if (floorMhz) {
                error = send(PPSMC_MSG_SetSoftMinByFreq, floorMhz, nullptr);
                if (error) return false;
                appliedMinMhz = floorMhz;
                minApplied = true;
            }
            const u32 reqMax = targetMhz == ceilingMhz ? 0xFFFFu : targetMhz;
            error = send(PPSMC_MSG_SetSoftMaxByFreq, reqMax, nullptr);
            if (error) return false;
            appliedMhz = targetMhz == ceilingMhz ? 0u : targetMhz;
            maxApplied = true;
            if (targetMinMhz > floorMhz) {
                error = send(PPSMC_MSG_SetSoftMinByFreq, targetMinMhz, nullptr);
                if (error) return false;
                appliedMinMhz = targetMinMhz;
                minApplied = true;
            }
            forceReapply = false;
            return true;
        }

        const u32 curMin = minApplied ? appliedMinMhz : floorMhz;
        const u32 curMax = maxApplied ? (appliedMhz ? appliedMhz : ceilingMhz) : ceilingMhz;
        const bool needMin = minApplied ? targetMinMhz != appliedMinMhz : targetMinMhz != floorMhz;
        const bool needMax = maxApplied ? targetMhz != curMax : targetMhz != ceilingMhz;

        // Order writes so PMFW never sees SoftMin > SoftMax:
        // lower SoftMin before lowering SoftMax; raise SoftMax before raising SoftMin.
        if (needMin && targetMinMhz <= curMin) {
            error = send(PPSMC_MSG_SetSoftMinByFreq, targetMinMhz, nullptr);
            if (error) return false;
            appliedMinMhz = targetMinMhz;
            minApplied = true;
        }
        if (needMax) {
            const u32 reqMax = targetMhz == ceilingMhz ? 0xFFFFu : targetMhz;
            error = send(PPSMC_MSG_SetSoftMaxByFreq, reqMax, nullptr);
            if (error) return false;
            appliedMhz = targetMhz == ceilingMhz ? 0u : targetMhz;
            maxApplied = true;
        }
        if (needMin && targetMinMhz > curMin) {
            error = send(PPSMC_MSG_SetSoftMinByFreq, targetMinMhz, nullptr);
            if (error) return false;
            appliedMinMhz = targetMinMhz;
            minApplied = true;
        }
        return true;
    }

    template <class Send>
    void restoreAuto(Send send) {
        if (floorMhz && ((minApplied && appliedMinMhz > floorMhz) || forceReapply)) {
            (void)send(PPSMC_MSG_SetSoftMinByFreq, floorMhz, nullptr);
        }
        if ((maxApplied && appliedMhz != 0) || forceReapply) {
            (void)send(PPSMC_MSG_SetSoftMaxByFreq, 0xFFFFu, nullptr);
        }
        appliedMhz = 0;
        appliedMinMhz = 0;
        maxApplied = false;
        minApplied = false;
        forceReapply = false;
    }

    // Immediate (<1 ms) submit-triggered burst boost on powerLoop.
    // Never overrides Warm1/Warm2/Hot thermal throttling.
    template <class Send>
    bool boostNow(Send send) {
        if (mode != ControlMode::Apply || error || good < 3 || !ceilingMhz) return !error;
        if (isThermalBand(band) || burstSuppressed) return true;
        band = ThermalBand::Burst;
        burstHold = kBurstHoldSamples;
        idleTicks = 0;
        return applyClocks(send);
    }

    template <class Send>
    bool tick(const rn_smu13_metrics &m, u32 loadPct, bool pending, Send send,
              bool recentSubmit = false, bool burstHint = false) {
        if (mode == ControlMode::Off || error) return !error;
        if (!plausible(m)) {
            error = -EINVAL;
            return false;
        }
        const bool thermalActive = isThermalBand(band) ||
                                   m.temperature[1] >= kWarm1HotspotC ||
                                   m.temperature[0] >= kWarm1EdgeC;
        if (loadPct > 100 && !thermalActive) {
            pause();
            return true;
        }
        const u32 effLoad = loadPct > 100 ? kDesktopBusyCeilingPct : loadPct;
        decide(m.temperature[0], m.temperature[1], effLoad, pending, recentSubmit, burstHint);
        if (good < 3) ++good;
        if (mode == ControlMode::Preview || good < 3) return true;
        return applyClocks(send);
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
