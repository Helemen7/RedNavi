// SPDX-License-Identifier: BSD-3-Clause
// Host test of the SMU metrics and PPTable decoders (RedNavi/smu13_metrics.h).
#include "smu13_metrics.h"
#include <stdio.h>
#include <string.h>

using namespace rn_smu;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static void put16(uint8_t *b, uint32_t off, uint16_t v) { b[off] = v & 0xff; b[off + 1] = v >> 8; }
static void put32(uint8_t *b, uint32_t off, uint32_t v) { put16(b, off, v & 0xffff); put16(b, off + 2, v >> 16); }

static uint32_t imgDword(void *ctx, uint32_t off) { return le32(static_cast<uint8_t *>(ctx) + off); }

static void testMetrics() {
    using M = wire::SmuMetrics;
    uint8_t img[kMetricsImageBytes] = {};
    put32(img, 0, 2100);                                        // CurrClock[GFX]
    put32(img, 2 * 4, 2500);                                    // UCLK
    put16(img, offsetof(M, AverageGfxclkFrequencyPostDs), 2090);
    put32(img, offsetof(M, MetricsCounter), 77);
    put16(img, offsetof(M, AvgVoltage) + 2, 900);
    put16(img, offsetof(M, AverageGfxActivity), 63);
    put16(img, offsetof(M, AverageUclkActivity), 0xFFFF);
    put16(img, offsetof(M, AverageSocketPower), 120);
    put16(img, offsetof(M, AvgTemperature) + kTempEdge * 2, 55);
    put16(img, offsetof(M, AvgTemperature) + kTempHotspot * 2, 68);
    img[offsetof(M, PcieRate)] = 4; img[offsetof(M, PcieWidth)] = 16;
    put16(img, offsetof(M, AvgFanRpm), 1200);
    img[offsetof(M, ThrottlingPercentage) + 3] = 5;
    Snapshot s = decodeMetrics(img);
    CHECK(s.valid && s.plausible);
    CHECK(s.currClockMhz[kClkGfx] == 2100 && s.currClockMhz[kClkUclk] == 2500);
    CHECK(s.avgGfxclkPostDsMhz == 2090 && s.metricsCounter == 77 && s.voltageMv[kSviSoc] == 900);
    CHECK(s.gfxActivityPct == 63 && s.uclkActivityPct == 0);
    CHECK(s.socketPowerW == 120 && s.tempC[kTempHotspot] == 68 && s.pcieRate == 4 && s.pcieWidth == 16 && s.fanRpm == 1200);
    CHECK(s.throttlerMask == (1u << 3));
    // All zero is not a metrics table.
    uint8_t zero[kMetricsImageBytes] = {};
    CHECK(!decodeMetrics(zero).plausible);
    // Activity above 100 is not.
    put16(img, offsetof(M, AverageGfxActivity), 500);
    CHECK(!decodeMetrics(img).plausible);
}

static void testReadImage() {
    uint8_t src[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}, dst[16] = {};
    Reader r; r.ctx = src; r.dword = imgDword;
    CHECK(readImage(r, dst, 16) && memcmp(src, dst, 16) == 0);
    CHECK(!readImage(r, dst, 6));
    Reader none;
    CHECK(!readImage(none, dst, 16));
}

static void testPptable() {
    static uint8_t t[0x1000];
    memset(t, 0, sizeof(t));
    t[wire::kPowerplayFormatRevOff] = 15;
    put16(t, wire::kPowerplayFormatIdOff, 0x80);
    put16(t, wire::kPowerplayTableSizeOff, wire::kSmcPptableOffset);
    put16(t, wire::kPowerplaySwShutdownTempOff, 110);
    const uint32_t b = wire::kSmcPptableOffset;
    put16(t, b + wire::kSkuSocketPowerLimitAcOff, 263);
    put16(t, b + wire::kSkuTemperatureLimitOff + kTempHotspot * 2, 110);
    put16(t, b + wire::kSkuTemperatureLimitOff + kTempEdge * 2, 100);
    put16(t, b + wire::kSkuFanTargetTemperatureOff + kTempHotspot * 2, 90);
    put16(t, b + wire::kSkuFanMaximumRpmOff, 3500);
    t[b + wire::kSkuFanZeroRpmEnableOff] = 1;
    Reader r; r.ctx = t; r.dword = imgDword;
    Pptable p = decodePptable(r);
    CHECK(p.valid && p.pptLimitAcW == 263 && p.tempLimitHotspotC == 110 && p.tempLimitEdgeC == 100);
    CHECK(p.fanTargetHotspotC == 90 && p.fanMaxRpm == 3500 && p.fanZeroRpmEnable == 1 && p.swShutdownTempC == 110);
    // Wrong table size: not recognised.
    put16(t, wire::kPowerplayTableSizeOff, 0x100);
    CHECK(!decodePptable(r).valid);
    // Hotspot limit out of range.
    put16(t, wire::kPowerplayTableSizeOff, wire::kSmcPptableOffset);
    put16(t, b + wire::kSkuTemperatureLimitOff + kTempHotspot * 2, 5);
    CHECK(!decodePptable(r).valid);
}

int main() {
    testMetrics(); testReadImage(); testPptable();
    if (failures) { printf("%d failures\n", failures); return 1; }
    printf("smu13_metrics_test: ok\n");
    return 0;
}
