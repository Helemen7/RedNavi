// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Read-only SMU 13.0.x telemetry: the layout of the SMU metrics table and of the combo PPTable the firmware hands out, and the decoders for them.
// Pure code (no kernel headers), so tests/host/smu13_metrics_test.cpp runs it on the Mac.
//
// Where the numbers come from: Linux drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu13_driver_if_v13_0_0.h (SmuMetrics_t, SkuTable_t, PPCLK_e, TEMP_e, SVI_PLANE_e,
// the TABLE_* ids) and drivers/gpu/drm/amd/pm/swsmu/inc/smu_v13_0_0_pptable.h (struct smu_13_0_0_powerplay_table). Linux drives SMU 13.0.10 (the RX 7800 XT)
// with those tables (smu_v13_0_0_ppt.c: smu_v13_0_0_get_pptable_from_pmfw reads TABLE_COMBO_PPTABLE, the metrics come from TABLE_SMU_METRICS).
// The offsets below were taken from a compile of those two headers; the static_asserts keep this file in step with them.
//
// Not verified on the card: the firmware we load (smu_13_0_10.bin 0x505c00) answers GetDriverIfVersion with 0x40, the header says 0x3D. The decoders therefore check that
// what they read looks plausible (clocks, temperatures and activity within sane limits) and say so in Snapshot::plausible; nothing acts on a table that is not.
// The first run on the 7800 XT is what tells whether the layout holds; the raw first words of both tables are published for that.
#ifndef REDNAVI_SMU13_METRICS_H
#define REDNAVI_SMU13_METRICS_H

#include <stddef.h>
#include <stdint.h>

namespace rn_smu {

// PPCLK_e.
constexpr uint32_t kClkGfx = 0, kClkSoc = 1, kClkUclk = 2, kClkFclk = 3, kClkDclk0 = 4, kClkVclk0 = 5;
constexpr uint32_t kPpClkCount = 13;
// TEMP_e.
constexpr uint32_t kTempEdge = 0, kTempHotspot = 1, kTempHotspotG = 2, kTempHotspotM = 3, kTempMem = 4, kTempVrGfx = 5, kTempVrMem0 = 6, kTempVrMem1 = 7, kTempVrSoc = 8;
constexpr uint32_t kTempCount = 13;
// SVI_PLANE_e.
constexpr uint32_t kSviGfx = 0, kSviSoc = 1, kSviCount = 5;
constexpr uint32_t kThrottlerCount = 22;

// SMU table ids (the argument of TransferTableSmu2Dram).
constexpr uint32_t kTableComboPptable = 1;
constexpr uint32_t kTableSmuMetrics = 5;

// What smu13_driver_if_v13_0_0.h says. The firmware on the 7800 XT reports 0x40 (docs/COMPAT.md): informational only.
constexpr uint32_t kHeaderDriverIfVersion = 0x3D;

namespace wire {

// SmuMetrics_t of smu13_driver_if_v13_0_0.h (Linux reads it inside SmuMetricsExternal_t, 0x188 bytes; the part that matters is the first 0xF4).
struct SmuMetrics {
    uint32_t CurrClock[kPpClkCount];
    uint16_t AverageGfxclkFrequencyTarget;
    uint16_t AverageGfxclkFrequencyPreDs;
    uint16_t AverageGfxclkFrequencyPostDs;
    uint16_t AverageFclkFrequencyPreDs;
    uint16_t AverageFclkFrequencyPostDs;
    uint16_t AverageMemclkFrequencyPreDs;
    uint16_t AverageMemclkFrequencyPostDs;
    uint16_t AverageVclk0Frequency;
    uint16_t AverageDclk0Frequency;
    uint16_t AverageVclk1Frequency;
    uint16_t AverageDclk1Frequency;
    uint16_t PCIeBusy;
    uint16_t dGPU_W_MAX;
    uint16_t padding;
    uint32_t MetricsCounter;
    uint16_t AvgVoltage[kSviCount];
    uint16_t AvgCurrent[kSviCount];
    uint16_t AverageGfxActivity;
    uint16_t AverageUclkActivity;
    uint16_t Vcn0ActivityPercentage;
    uint16_t Vcn1ActivityPercentage;
    uint32_t EnergyAccumulator;
    uint16_t AverageSocketPower;
    uint16_t AverageTotalBoardPower;
    uint16_t AvgTemperature[kTempCount];
    uint16_t AvgTemperatureFanIntake;
    uint8_t PcieRate;
    uint8_t PcieWidth;
    uint8_t AvgFanPwm;
    uint8_t Padding[1];
    uint16_t AvgFanRpm;
    uint8_t ThrottlingPercentage[kThrottlerCount];
    uint8_t VmaxThrottlingPercentage;
    uint8_t Padding1[3];
    uint32_t D3HotEntryCountPerMode[4];
    uint32_t D3HotExitCountPerMode[4];
    uint32_t ArmMsgReceivedCountPerMode[4];
    uint16_t ApuSTAPMSmartShiftLimit;
    uint16_t ApuSTAPMLimit;
    uint16_t AvgApuSocketPower;
    uint16_t AverageUclkActivity_MAX;
    uint32_t PublicSerialNumberLower;
    uint32_t PublicSerialNumberUpper;
};
static_assert(offsetof(SmuMetrics, AverageGfxclkFrequencyTarget) == 0x34, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, MetricsCounter) == 0x50, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, AvgVoltage) == 0x54, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, AverageGfxActivity) == 0x68, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, EnergyAccumulator) == 0x70, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, AverageSocketPower) == 0x74, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, AvgTemperature) == 0x78, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, AvgTemperatureFanIntake) == 0x92, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, PcieRate) == 0x94, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, AvgFanPwm) == 0x96, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, AvgFanRpm) == 0x98, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, ThrottlingPercentage) == 0x9a, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, D3HotEntryCountPerMode) == 0xb4, "SmuMetrics layout");
static_assert(offsetof(SmuMetrics, PublicSerialNumberUpper) == 0xf0, "SmuMetrics layout");
static_assert(sizeof(SmuMetrics) == 0xf4, "SmuMetrics layout");

// Where the fields of the SkuTable (the first member of PPTable_t, at smc_pptable in the powerplay table) that the code reads sit. Offsets of SkuTable_t of the same header.
constexpr uint32_t kPowerplayTableSizeOff = 0x06;          // u16 table_size: the offset of smc_pptable
constexpr uint32_t kPowerplayFormatRevOff = 0x02;          // u8 header.format_revision
constexpr uint32_t kPowerplayFormatIdOff = 0x10;           // u16 format_id
constexpr uint32_t kPowerplaySwShutdownTempOff = 0x1d;     // u16 software_shutdown_temp
constexpr uint32_t kSmcPptableOffset = 0x340;              // offsetof(smu_13_0_0_powerplay_table, smc_pptable)
constexpr uint32_t kSkuVersionOff = 0x000;                 // u32 Version
constexpr uint32_t kSkuSocketPowerLimitAcOff = 0x010;      // u16[4] SocketPowerLimitAc
constexpr uint32_t kSkuTemperatureLimitOff = 0x032;        // u16[TEMP_COUNT]
constexpr uint32_t kSkuHwCtfTempLimitOff = 0x04c;          // u16
constexpr uint32_t kSkuFanPwmMinOff = 0x52c;               // u16
constexpr uint32_t kSkuAcousticTargetRpmOff = 0x52e;       // u16
constexpr uint32_t kSkuAcousticLimitRpmOff = 0x530;        // u16
constexpr uint32_t kSkuFanMaximumRpmOff = 0x532;           // u16
constexpr uint32_t kSkuFanZeroRpmEnableOff = 0x53c;        // u8
constexpr uint32_t kSkuFanTargetTemperatureOff = 0x53e;    // u16[TEMP_COUNT]

} // namespace wire

// Little-endian reads from a table image.
inline uint16_t le16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
inline uint32_t le32(const uint8_t *p) { return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24); }

// Reads the dword at a byte offset (a multiple of 4) of the table the SMU copied into the driver table in VRAM.
struct Reader {
    void *ctx = nullptr;
    uint32_t (*dword)(void *ctx, uint32_t byteOffset) = nullptr;
};

// Copies `bytes` (a multiple of 4) of a table into buf. False when there is no reader.
inline bool readImage(const Reader &r, uint8_t *buf, uint32_t bytes) {
    if (!r.dword || (bytes & 3)) return false;
    for (uint32_t o = 0; o < bytes; o += 4) {
        const uint32_t v = r.dword(r.ctx, o);
        buf[o] = static_cast<uint8_t>(v);
        buf[o + 1] = static_cast<uint8_t>(v >> 8);
        buf[o + 2] = static_cast<uint8_t>(v >> 16);
        buf[o + 3] = static_cast<uint8_t>(v >> 24);
    }
    return true;
}

// One decoded SmuMetrics_t. Temperatures in degrees C, clocks in MHz, power in watts, voltages in mV, activity in percent.
struct Snapshot {
    bool valid = false;        // the image was read
    bool plausible = false;    // and what it holds looks like a metrics table (see decodeMetrics); nothing acts on a table that does not
    uint32_t metricsCounter = 0;
    uint32_t currClockMhz[kPpClkCount] = {};
    uint32_t avgGfxclkTargetMhz = 0, avgGfxclkPreDsMhz = 0, avgGfxclkPostDsMhz = 0;
    uint32_t avgUclkPreDsMhz = 0, avgUclkPostDsMhz = 0, avgFclkPreDsMhz = 0;
    uint32_t gfxActivityPct = 0, uclkActivityPct = 0, vcn0ActivityPct = 0;
    uint32_t socketPowerW = 0, boardPowerW = 0;
    uint32_t voltageMv[kSviCount] = {};
    uint32_t tempC[kTempCount] = {};
    uint32_t tempFanIntakeC = 0;
    uint32_t fanRpm = 0, fanPwmPct = 0;
    uint32_t pcieRate = 0, pcieWidth = 0;
    uint32_t throttlerMask = 0;          // bit n set when ThrottlingPercentage[n] is not 0
};

constexpr uint32_t kMetricsImageBytes = sizeof(wire::SmuMetrics);

// Decode a metrics image of kMetricsImageBytes. The table is plausible when the graphics clock is below 4 GHz, the temperatures of the edge and the hotspot are between 1 and 150 C,
// every activity figure is 0 to 100 (0xFFFF is what firmware without the sensor reports: treated as 0) and MetricsCounter is not 0.
inline Snapshot decodeMetrics(const uint8_t *img) {
    using M = wire::SmuMetrics;
    Snapshot s;
    s.valid = true;
    for (uint32_t i = 0; i < kPpClkCount; i++) s.currClockMhz[i] = le32(img + i * 4);
    s.avgGfxclkTargetMhz = le16(img + offsetof(M, AverageGfxclkFrequencyTarget));
    s.avgGfxclkPreDsMhz = le16(img + offsetof(M, AverageGfxclkFrequencyPreDs));
    s.avgGfxclkPostDsMhz = le16(img + offsetof(M, AverageGfxclkFrequencyPostDs));
    s.avgFclkPreDsMhz = le16(img + offsetof(M, AverageFclkFrequencyPreDs));
    s.avgUclkPreDsMhz = le16(img + offsetof(M, AverageMemclkFrequencyPreDs));
    s.avgUclkPostDsMhz = le16(img + offsetof(M, AverageMemclkFrequencyPostDs));
    s.metricsCounter = le32(img + offsetof(M, MetricsCounter));
    for (uint32_t i = 0; i < kSviCount; i++) s.voltageMv[i] = le16(img + offsetof(M, AvgVoltage) + i * 2);
    bool activityOk = true;
    const uint32_t act[3] = {le16(img + offsetof(M, AverageGfxActivity)), le16(img + offsetof(M, AverageUclkActivity)), le16(img + offsetof(M, Vcn0ActivityPercentage))};
    uint32_t *dst[3] = {&s.gfxActivityPct, &s.uclkActivityPct, &s.vcn0ActivityPct};
    for (int i = 0; i < 3; i++) {
        if (act[i] == 0xFFFF) *dst[i] = 0;
        else if (act[i] > 100) activityOk = false;
        else *dst[i] = act[i];
    }
    s.socketPowerW = le16(img + offsetof(M, AverageSocketPower));
    s.boardPowerW = le16(img + offsetof(M, AverageTotalBoardPower));
    for (uint32_t i = 0; i < kTempCount; i++) s.tempC[i] = le16(img + offsetof(M, AvgTemperature) + i * 2);
    s.tempFanIntakeC = le16(img + offsetof(M, AvgTemperatureFanIntake));
    s.pcieRate = img[offsetof(M, PcieRate)];
    s.pcieWidth = img[offsetof(M, PcieWidth)];
    s.fanPwmPct = img[offsetof(M, AvgFanPwm)];
    s.fanRpm = le16(img + offsetof(M, AvgFanRpm));
    for (uint32_t i = 0; i < kThrottlerCount; i++)
        if (img[offsetof(M, ThrottlingPercentage) + i]) s.throttlerMask |= 1u << i;
    s.plausible = activityOk && s.metricsCounter != 0 && s.currClockMhz[kClkGfx] < 4000 &&
                  s.tempC[kTempEdge] >= 1 && s.tempC[kTempEdge] <= 150 && s.tempC[kTempHotspot] >= 1 && s.tempC[kTempHotspot] <= 150;
    return s;
}

// What the combo PPTable says about power, temperature and the fan. Every field is 0 when the table was not recognised.
struct Pptable {
    bool valid = false;                // the header says the table has the layout of smu_13_0_0_powerplay_table (smc_pptable at 0x340)
    uint32_t formatRevision = 0, formatId = 0, tableSize = 0;
    uint32_t swShutdownTempC = 0;
    uint32_t skuVersion = 0;
    uint32_t pptLimitAcW = 0;
    uint32_t tempLimitEdgeC = 0, tempLimitHotspotC = 0, tempLimitMemC = 0;
    uint32_t hwCtfLimitC = 0;
    uint32_t fanTargetEdgeC = 0, fanTargetHotspotC = 0;
    uint32_t fanPwmMin = 0, fanMaxRpm = 0, acousticTargetRpm = 0, acousticLimitRpm = 0, fanZeroRpmEnable = 0;
};

namespace detail {
inline uint8_t u8(const Reader &r, uint32_t off) { return static_cast<uint8_t>(r.dword(r.ctx, off & ~3u) >> ((off & 3) * 8)); }
inline uint16_t u16(const Reader &r, uint32_t off) { return static_cast<uint16_t>(u8(r, off) | (u8(r, off + 1) << 8)); }
inline uint32_t u32(const Reader &r, uint32_t off) { return u16(r, off) | (static_cast<uint32_t>(u16(r, off + 2)) << 16); }
}

// Decode the powerplay table. The table is recognised by table_size: it is the offset of smc_pptable, 0x340 in the header we have (the RX 7600's firmware, whose layout is the
// same up to there, was seen with format revision 22 and format id 0x87, not the 15 and 0x80 the header says, so those two are published and not required).
inline Pptable decodePptable(const Reader &r) {
    using namespace wire;
    Pptable t;
    if (!r.dword) return t;
    t.formatRevision = detail::u8(r, kPowerplayFormatRevOff);
    t.formatId = detail::u16(r, kPowerplayFormatIdOff);
    t.tableSize = detail::u16(r, kPowerplayTableSizeOff);
    t.swShutdownTempC = detail::u16(r, kPowerplaySwShutdownTempOff);
    if (t.tableSize != kSmcPptableOffset) return t;
    const uint32_t b = kSmcPptableOffset;
    t.skuVersion = detail::u32(r, b + kSkuVersionOff);
    t.pptLimitAcW = detail::u16(r, b + kSkuSocketPowerLimitAcOff);
    t.tempLimitEdgeC = detail::u16(r, b + kSkuTemperatureLimitOff + kTempEdge * 2);
    t.tempLimitHotspotC = detail::u16(r, b + kSkuTemperatureLimitOff + kTempHotspot * 2);
    t.tempLimitMemC = detail::u16(r, b + kSkuTemperatureLimitOff + kTempMem * 2);
    t.hwCtfLimitC = detail::u16(r, b + kSkuHwCtfTempLimitOff);
    t.fanTargetEdgeC = detail::u16(r, b + kSkuFanTargetTemperatureOff + kTempEdge * 2);
    t.fanTargetHotspotC = detail::u16(r, b + kSkuFanTargetTemperatureOff + kTempHotspot * 2);
    t.fanPwmMin = detail::u16(r, b + kSkuFanPwmMinOff);
    t.fanMaxRpm = detail::u16(r, b + kSkuFanMaximumRpmOff);
    t.acousticTargetRpm = detail::u16(r, b + kSkuAcousticTargetRpmOff);
    t.acousticLimitRpm = detail::u16(r, b + kSkuAcousticLimitRpmOff);
    t.fanZeroRpmEnable = detail::u8(r, b + kSkuFanZeroRpmEnableOff);
    // A hotspot limit outside 60 to 150 C is not a temperature limit: the table is of another layout.
    t.valid = t.tempLimitHotspotC >= 60 && t.tempLimitHotspotC <= 150;
    return t;
}

} // namespace rn_smu

#endif
