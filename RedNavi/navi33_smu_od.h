// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_NAVI33_SMU_OD_H
#define REDNAVI_NAVI33_SMU_OD_H

// Host-portable read-only baseline inspector for Navi 33 SMU 13.0.7
// OverDriveTable_t (TABLE_OVERDRIVE = 8). Read-only TransferTableSmu2Dram is
// used to derive thermal limits for the GFXCLK governor; OverDrive writes are
// intentionally omitted until wired and verified on hardware.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rn_navi33 {
namespace smu_od {

constexpr uint32_t kMsgTransferTableSmu2Dram = 0x12u;
constexpr uint32_t kTableOverDrive = 8u;
constexpr uint32_t kRefDriverIfVersion = 0x35u;
constexpr uint32_t kNumOdFanMaxPoints = 6u;
constexpr uint32_t kNumVfZones = 6u;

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
};

struct Snapshot {
    bool valid = false;
    bool sane = false;
    int32_t readRc = -1;
    uint32_t driverIfVersion = 0u;
    OverDriveTable table{};
};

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

} // namespace smu_od
} // namespace rn_navi33

#endif
