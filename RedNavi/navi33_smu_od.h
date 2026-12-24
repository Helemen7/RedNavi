// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_NAVI33_SMU_OD_H
#define REDNAVI_NAVI33_SMU_OD_H

// Host-portable read-only baseline inspector and safe dynamic voltage-offset
// controller for Navi 33 SMU 13.0.7 OverDriveTable_t (TABLE_OVERDRIVE = 8).
//
// Safety model:
// - Read-only TransferTableSmu2Dram(TABLE_OVERDRIVE) is always safe to inspect.
// - Writes via TransferTableDram2Smu(TABLE_OVERDRIVE) are NEVER issued unless:
//   1) targetOffsetMv < 0 (strictly clamped to [-50, 0] mV; never overvolts),
//   2) vfMaskBit != 0 (caller supplies the verified OD_FEATURE_GFX_VF_CURVE bit;
//      this header never guesses an unverified FeatureCtrlMask bit position),
//   3) driverIfVersion == kRefDriverIfVersion (0x35) OR (allowUnverified &&
//      isBaselineSane(baseline) passed on the live table read),
//   4) baseline read succeeded and hotspot < kThermalRollbackC (85 C).
// - Every write is read-modify-write from the live baseline, preserving all
//   unrelated FeatureCtrlMask bits and all non-voltage OverDriveTable fields.
// - Any thermal spike, stale/invalid metrics, SMU error, or teardown restores
//   the original FeatureCtrlMask and VoltageOffsetPerZoneBoundary[] values.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rn_navi33 {
namespace smu_od {

constexpr uint32_t kMsgTransferTableSmu2Dram = 0x12u;
constexpr uint32_t kMsgTransferTableDram2Smu = 0x13u;
constexpr uint32_t kTableOverDrive = 8u;
constexpr uint32_t kRefDriverIfVersion = 0x35u;
constexpr uint32_t kNumOdFanMaxPoints = 6u;
constexpr uint32_t kNumVfZones = 6u;

constexpr int32_t kMinVoltOffsetMv = -50;
constexpr int32_t kMaxVoltOffsetMv = 0;
constexpr uint32_t kThermalRollbackC = 85u;
constexpr uint64_t kDefaultWriteCooldownNs = 1000000000ull; // 1 s

struct OverDriveTable {
    uint32_t FeatureCtrlMask;
    int16_t VoltageOffsetPerZoneBoundary[kNumVfZones];
    uint32_t Reserved;
    int16_t GfxclkFmin;
    int16_t GfxclkFmax;
    uint16_t UclkFmin;
    uint16_t UclkFmax;
    int16_t Ppt;
    int16_t Tdc;
    uint8_t FanLinearPwmPoints[kNumOdFanMaxPoints];
    uint8_t FanLinearTempPoints[kNumOdFanMaxPoints];
    uint16_t FanMinimumPwm;
    uint16_t AcousticTargetRpmThreshold;
    uint16_t AcousticLimitRpmThreshold;
    uint16_t FanTargetTemperature;
    uint8_t FanZeroRpmEnable;
    uint8_t FanZeroRpmStopTemp;
    uint8_t FanMode;
    uint8_t MaxOpTemp;
    uint8_t Padding[4];
    uint32_t Spare[12];
    uint32_t MmHubPadding[8];
};

static_assert(offsetof(OverDriveTable, FeatureCtrlMask) == 0x000u, "OverDriveTable.FeatureCtrlMask");
static_assert(offsetof(OverDriveTable, VoltageOffsetPerZoneBoundary) == 0x004u, "OverDriveTable.VoltageOffsetPerZoneBoundary");
static_assert(offsetof(OverDriveTable, GfxclkFmin) == 0x014u, "OverDriveTable.GfxclkFmin");
static_assert(offsetof(OverDriveTable, GfxclkFmax) == 0x016u, "OverDriveTable.GfxclkFmax");
static_assert(offsetof(OverDriveTable, UclkFmin) == 0x018u, "OverDriveTable.UclkFmin");
static_assert(offsetof(OverDriveTable, UclkFmax) == 0x01Au, "OverDriveTable.UclkFmax");
static_assert(offsetof(OverDriveTable, FanLinearPwmPoints) == 0x020u, "OverDriveTable.FanLinearPwmPoints");
static_assert(offsetof(OverDriveTable, FanLinearTempPoints) == 0x026u, "OverDriveTable.FanLinearTempPoints");
static_assert(offsetof(OverDriveTable, FanMinimumPwm) == 0x02Cu, "OverDriveTable.FanMinimumPwm");
static_assert(offsetof(OverDriveTable, FanZeroRpmEnable) == 0x034u, "OverDriveTable.FanZeroRpmEnable");
static_assert(offsetof(OverDriveTable, FanMode) == 0x036u, "OverDriveTable.FanMode");
static_assert(offsetof(OverDriveTable, MaxOpTemp) == 0x037u, "OverDriveTable.MaxOpTemp");
static_assert(sizeof(OverDriveTable) == 0x08Cu, "OverDriveTable size");

struct Transport {
    void *ctx = nullptr;
    int (*send)(void *ctx, uint32_t msg, uint32_t arg, uint32_t *out) = nullptr;
    uint32_t (*rd32)(void *ctx, uint64_t vramOff) = nullptr;
    void (*wr32)(void *ctx, uint64_t vramOff, uint32_t val) = nullptr;
};

struct Config {
    int32_t targetOffsetMv = 0;   // clamped to [-50, 0]
    bool dynamic = false;         // apply offset only on active tier >= 1
    bool allowUnverified = false; // allow write when driverIf != 0x35 AND baseline is sane
    uint32_t vfMaskBit = 0u;      // required non-zero bitmask for FeatureCtrlMask
    uint64_t cooldownNs = kDefaultWriteCooldownNs;
};

struct Snapshot {
    bool valid = false;
    bool sane = false;
    int32_t readRc = -1;
    uint32_t driverIfVersion = 0u;
    OverDriveTable table{};
};

inline int32_t clampOffsetMv(int32_t mv) {
    if (mv < kMinVoltOffsetMv) return kMinVoltOffsetMv;
    if (mv > kMaxVoltOffsetMv) return kMaxVoltOffsetMv;
    return mv;
}

inline bool isBaselineSane(const OverDriveTable &t) {
    if (t.FanZeroRpmEnable > 1u || t.FanMode > 2u) return false;
    if (t.MaxOpTemp != 0u && (t.MaxOpTemp < 70u || t.MaxOpTemp > 125u)) return false;
    if (t.FanMinimumPwm > 100u) return false;
    for (uint32_t i = 0; i < kNumVfZones; ++i) {
        if (t.VoltageOffsetPerZoneBoundary[i] < -200 || t.VoltageOffsetPerZoneBoundary[i] > 200)
            return false;
    }
    if (t.GfxclkFmin < -500 || t.GfxclkFmin > 3500) return false;
    if (t.GfxclkFmax < -500 || t.GfxclkFmax > 4000) return false;
    if (t.UclkFmax > 4000u || t.UclkFmin > 4000u) return false;
    if (t.FanZeroRpmStopTemp > 100u) return false;
    for (uint32_t i = 0; i < kNumOdFanMaxPoints; ++i) {
        if (t.FanLinearPwmPoints[i] > 100u || t.FanLinearTempPoints[i] > 125u) return false;
    }
    // Reject all-zero or uninitialized/corrupt garbage tables.
    const bool anyClockOrTemp = (t.GfxclkFmax != 0) || (t.UclkFmax != 0) ||
                                (t.MaxOpTemp != 0u) || (t.FanTargetTemperature != 0u);
    return anyClockOrTemp;
}

inline bool readSnapshot(const Transport &tx, uint64_t tableVramOff,
                         uint32_t driverIfVersion, Snapshot &out) {
    out = {};
    out.driverIfVersion = driverIfVersion;
    if (!tx.send || !tx.rd32) {
        out.readRc = -19; // -ENODEV
        return false;
    }
    const int rc = tx.send(tx.ctx, kMsgTransferTableSmu2Dram, kTableOverDrive, nullptr);
    out.readRc = rc;
    if (rc != 0) return false;
    uint8_t *dst = reinterpret_cast<uint8_t *>(&out.table);
    for (uint32_t off = 0; off < sizeof(OverDriveTable); off += 4u) {
        const uint32_t word = tx.rd32(tx.ctx, tableVramOff + off);
        memcpy(dst + off, &word, sizeof(word));
    }
    out.valid = true;
    out.sane = isBaselineSane(out.table);
    return true;
}

inline void writeTable(const Transport &tx, uint64_t tableVramOff, const OverDriveTable &t) {
    const uint8_t *src = reinterpret_cast<const uint8_t *>(&t);
    for (uint32_t off = 0; off < sizeof(OverDriveTable); off += 4u) {
        uint32_t word = 0u;
        memcpy(&word, src + off, sizeof(word));
        tx.wr32(tx.ctx, tableVramOff + off, word);
    }
}

struct VoltageOdController {
    Config cfg{};
    Snapshot baseline{};
    bool active = false;
    bool failed = false;
    int32_t targetOffsetMv = 0;
    int32_t appliedOffsetMv = 0;
    int32_t lastWriteRc = 0;
    uint32_t writes = 0u;
    uint64_t lastWriteNs = 0u;
    const char *status = "uninitialized";

    void configure(const Config &c) {
        *this = {};
        cfg = c;
        cfg.targetOffsetMv = clampOffsetMv(c.targetOffsetMv);
        if (cfg.targetOffsetMv == 0) status = "read-only (volt_mv=0)";
        else status = "priming";
    }

    bool loadBaseline(const Transport &tx, uint64_t tableVramOff, uint32_t driverIfVersion) {
        const bool ok = readSnapshot(tx, tableVramOff, driverIfVersion, baseline);
        if (!ok) {
            status = "baseline-read-failed";
            return false;
        }
        if (!baseline.sane) {
            status = "blocked: baseline-sanity-failed";
            return false;
        }
        if (cfg.targetOffsetMv == 0) {
            status = "read-only (volt_mv=0)";
        } else if (cfg.vfMaskBit == 0u) {
            status = "blocked: vf_mask_unset";
        } else if (driverIfVersion != kRefDriverIfVersion && !cfg.allowUnverified) {
            status = "blocked: unverified driver_if_version";
        } else {
            status = "armed";
        }
        return true;
    }

    bool writesPermitted() const {
        if (failed || cfg.targetOffsetMv >= 0 || !baseline.valid || !baseline.sane) return false;
        if (cfg.vfMaskBit == 0u) return false;
        if (baseline.driverIfVersion != kRefDriverIfVersion && !cfg.allowUnverified) return false;
        return true;
    }

    int32_t computeDesired(uint32_t govTier, uint32_t hotspotC, bool staleOrInvalid) const {
        if (!writesPermitted() || staleOrInvalid || hotspotC == 0u || hotspotC >= kThermalRollbackC)
            return 0;
        if (cfg.dynamic && govTier == 0u) return 0;
        return clampOffsetMv(cfg.targetOffsetMv);
    }

    // Caller must hold smuLock. Returns true when state is healthy (even if no write was needed).
    bool tick(const Transport &tx, uint64_t tableVramOff, uint64_t nowNs,
              uint32_t govTier, uint32_t hotspotC, bool staleOrInvalid) {
        targetOffsetMv = computeDesired(govTier, hotspotC, staleOrInvalid);
        if (targetOffsetMv == appliedOffsetMv) return !failed;
        if (targetOffsetMv != 0 && lastWriteNs != 0u && nowNs >= lastWriteNs &&
            (nowNs - lastWriteNs) < cfg.cooldownNs) {
            return true;
        }
        if (!tx.send || !tx.wr32 || !baseline.valid) return false;

        OverDriveTable mod = baseline.table;
        if (targetOffsetMv == 0) {
            // Restore exact original feature mask and voltage offsets.
            mod.FeatureCtrlMask = baseline.table.FeatureCtrlMask;
            memcpy(mod.VoltageOffsetPerZoneBoundary, baseline.table.VoltageOffsetPerZoneBoundary,
                   sizeof(mod.VoltageOffsetPerZoneBoundary));
        } else {
            mod.FeatureCtrlMask |= cfg.vfMaskBit;
            for (uint32_t i = 0; i < kNumVfZones; ++i) {
                mod.VoltageOffsetPerZoneBoundary[i] = static_cast<int16_t>(targetOffsetMv);
            }
        }
        writeTable(tx, tableVramOff, mod);
        const int rc = tx.send(tx.ctx, kMsgTransferTableDram2Smu, kTableOverDrive, nullptr);
        lastWriteRc = rc;
        lastWriteNs = nowNs;
        if (rc != 0) {
            failed = true;
            active = false;
            status = "write-failed (disabled)";
            return false;
        }
        appliedOffsetMv = targetOffsetMv;
        active = (appliedOffsetMv != 0);
        ++writes;
        status = active ? (cfg.dynamic ? "active: dynamic-undervolt" : "active: static-undervolt")
                        : (staleOrInvalid || hotspotC >= kThermalRollbackC ? "rollback: stock-voltage" : "idle: stock-voltage");
        return true;
    }

    void restore(const Transport &tx, uint64_t tableVramOff) {
        targetOffsetMv = 0;
        if (!active && appliedOffsetMv == 0) return;
        if (!tx.send || !tx.wr32 || !baseline.valid) return;
        writeTable(tx, tableVramOff, baseline.table);
        lastWriteRc = tx.send(tx.ctx, kMsgTransferTableDram2Smu, kTableOverDrive, nullptr);
        appliedOffsetMv = 0;
        active = false;
        status = "restored: stock-voltage";
    }
};

} // namespace smu_od
} // namespace rn_navi33

#endif
