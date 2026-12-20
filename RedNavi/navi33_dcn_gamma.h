// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Navi 33 DCN 3.2.1 output gamma (MPCC_OGAM) LUT translation and programming
// contract. Register offsets and custom-float bitfields match Linux v6.12
// dcn_3_2_1_offset.h, dcn_3_2_1_sh_mask.h, dcn30_mpc.c, and dcn30_cm_common.c
// (DMU segment 3). Integer-only Q32.32 math (no floating point in kext).
#ifndef REDNAVI_NAVI33_DCN_GAMMA_H
#define REDNAVI_NAVI33_DCN_GAMMA_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rn_navi33 {
namespace dcn_gamma {

constexpr uint32_t kMaxPipes = 4u;
constexpr uint32_t kMaxInputEntries = 1024u;
constexpr uint32_t kDefaultInputEntries = 256u;
// 10 exponential regions covering [2^-10, 2^0]:
// region 0 has 8 segments (2^3), regions 1..9 have 16 segments each (2^4).
// Total segments = 8 + 9*16 = 152, requiring 153 LUT points (0..152).
constexpr uint32_t kNumRegions = 10u;
constexpr uint32_t kHwRegionRegs = 17u; // REGION_0_1 .. REGION_32_33 (34 regions)
constexpr uint32_t kHwSegments = 152u;
constexpr uint32_t kHwPoints = kHwSegments + 1u; // 153 points including x = 1.0

// DMU segment 3 dword offsets (dcn_3_2_1_offset.h).
constexpr uint32_t kMpccMemPwrCtrl[kMaxPipes] = {0x000du, 0x0022u, 0x0037u, 0x004cu};
constexpr uint32_t kOgamBase[kMaxPipes] = {0x00a8u, 0x0106u, 0x0164u, 0x01c2u};

// Sub-offsets relative to kOgamBase[pipe].
constexpr uint32_t kOffControl = 0x00u;
constexpr uint32_t kOffLutIndex = 0x01u;
constexpr uint32_t kOffLutData = 0x02u;
constexpr uint32_t kOffLutControl = 0x03u;
constexpr uint32_t kOffRamABase = 0x04u;
constexpr uint32_t kOffRamBBase = 0x27u;

// Sub-offsets relative to RAMA or RAMB base.
constexpr uint32_t kRamStartCntlB = 0x00u;
constexpr uint32_t kRamStartCntlG = 0x01u;
constexpr uint32_t kRamStartCntlR = 0x02u;
constexpr uint32_t kRamStartSlopeB = 0x03u;
constexpr uint32_t kRamStartSlopeG = 0x04u;
constexpr uint32_t kRamStartSlopeR = 0x05u;
constexpr uint32_t kRamStartBaseB = 0x06u;
constexpr uint32_t kRamStartBaseG = 0x07u;
constexpr uint32_t kRamStartBaseR = 0x08u;
constexpr uint32_t kRamEndCntl1B = 0x09u;
constexpr uint32_t kRamEndCntl2B = 0x0au;
constexpr uint32_t kRamEndCntl1G = 0x0bu;
constexpr uint32_t kRamEndCntl2G = 0x0cu;
constexpr uint32_t kRamEndCntl1R = 0x0du;
constexpr uint32_t kRamEndCntl2R = 0x0eu;
constexpr uint32_t kRamOffsetB = 0x0fu;
constexpr uint32_t kRamOffsetG = 0x10u;
constexpr uint32_t kRamOffsetR = 0x11u;
constexpr uint32_t kRamRegion01 = 0x12u; // 17 consecutive dwords (REGION_0_1 .. REGION_32_33)

// MPCC_MEM_PWR_CTRL bits.
constexpr uint32_t kMemPwrDis = 1u << 2;
constexpr uint32_t kMemPwrStateMask = 3u << 8;

// MPCC_OGAM_CONTROL bits.
constexpr uint32_t kOgamModeMask = 3u << 0;
constexpr uint32_t kOgamModeBypass = 0u;
constexpr uint32_t kOgamModeRam = 2u;
constexpr uint32_t kOgamSelectBit = 1u << 2;        // 0 = RAMA, 1 = RAMB
constexpr uint32_t kOgamModeCurrentMask = 3u << 7;
constexpr uint32_t kOgamSelectCurrentBit = 1u << 9; // 0 = RAMA, 1 = RAMB

// MPCC_OGAM_LUT_CONTROL bits.
constexpr uint32_t kLutColorMaskR = 4u;
constexpr uint32_t kLutColorMaskG = 2u;
constexpr uint32_t kLutColorMaskB = 1u;
constexpr uint32_t kLutColorMaskAll = 7u;
constexpr uint32_t kLutHostSelRamB = 1u << 6;

// Encode a non-negative Q32.32 fixed-point value into AMD DCN3 unsigned custom
// float with 6 exponent bits (bias = 31) and `mantissaBits` (12 or 10) mantissa
// bits, matching Linux custom_float.c (`convert_to_custom_float_format`).
inline uint32_t encodeCustomFloatU6(uint64_t q32, uint32_t mantissaBits) {
    if (q32 == 0ull || (mantissaBits != 10u && mantissaBits != 12u)) return 0u;
    constexpr uint32_t kExpOffset = 31u; // (1 << (6 - 1)) - 1
    constexpr uint64_t kOne = 1ull << 32;
    const uint64_t maxFrac = ((1ull << (mantissaBits + 1u)) - 1ull) << (32u - mantissaBits);

    uint64_t v = q32;
    uint32_t exp = kExpOffset;
    if (v < kOne) {
        uint32_t shift = 0u;
        while (v < kOne && shift < kExpOffset) {
            v <<= 1;
            shift++;
        }
        if (v < kOne || shift >= kExpOffset) return 0u;
        exp = kExpOffset - shift;
    } else if (v >= maxFrac) {
        uint32_t shift = 0u;
        while (v >= maxFrac && (kExpOffset + shift) < 63u) {
            v >>= 1;
            shift++;
        }
        exp = kExpOffset + shift;
        if (exp > 63u) exp = 63u;
    }
    const uint64_t frac = (v >= kOne) ? (v - kOne) : 0ull;
    uint32_t mant = static_cast<uint32_t>(frac >> (32u - mantissaBits));
    const uint32_t mantMask = (1u << mantissaBits) - 1u;
    if (mant > mantMask) mant = mantMask;
    return ((exp & 0x3fu) << mantissaBits) | (mant & mantMask);
}

inline uint32_t encodeFloat6e12(uint64_t q32) { return encodeCustomFloatU6(q32, 12u); }
inline uint32_t encodeFloat6e10(uint64_t q32) { return encodeCustomFloatU6(q32, 10u); }

// True when the input 16-bit RGB LUT matches an identity ramp within +/- 2 LSB
// (macOS often sends identity tables on boot or when Night Shift/True Tone is off).
inline bool isIdentityLut(const uint16_t *r, const uint16_t *g, const uint16_t *b, uint32_t count) {
    if (!r || !g || !b || count < 2u || count > kMaxInputEntries) return false;
    const uint32_t denom = count - 1u;
    for (uint32_t i = 0u; i < count; i++) {
        const uint32_t expected = (i * 65535u + denom / 2u) / denom;
        const uint32_t dr = r[i] > expected ? r[i] - expected : expected - r[i];
        const uint32_t dg = g[i] > expected ? g[i] - expected : expected - g[i];
        const uint32_t db = b[i] > expected ? b[i] - expected : expected - b[i];
        if (dr > 2u || dg > 2u || db > 2u) return false;
    }
    return true;
}

// Sample a 16-bit channel LUT [0..65535] at normalized Q32.32 coordinate x in [0, 1.0].
// Returns normalized Q32.32 y in [0, 1.0].
inline uint64_t sampleLutQ32(const uint16_t *lut, uint32_t count, uint64_t xQ32) {
    constexpr uint64_t kOne = 1ull << 32;
    if (!lut || count < 2u) return xQ32 > kOne ? kOne : xQ32;
    if (xQ32 >= kOne) return (static_cast<uint64_t>(lut[count - 1u]) << 32) / 65535ull;
    // posQ32 = x * (count - 1) in Q32.32
    const uint64_t pos = xQ32 * static_cast<uint64_t>(count - 1u);
    const uint32_t idx = static_cast<uint32_t>(pos >> 32);
    const uint64_t frac = pos & 0xffffffffull;
    if (idx + 1u >= count) return (static_cast<uint64_t>(lut[count - 1u]) << 32) / 65535ull;
    const uint64_t y0 = lut[idx];
    const uint64_t y1 = lut[idx + 1u];
    // Linear interpolation in Q32.32 without overflow: y0 + (y1 - y0) * frac / 2^32.
    const uint64_t yScaled = (y0 << 32) +
        (y1 >= y0 ? ((y1 - y0) * frac) : 0ull) -
        (y1 < y0 ? ((y0 - y1) * frac) : 0ull);
    return yScaled / 65535ull;
}

struct HwLut {
    bool bypass {true};
    bool rgbEqual {true};
    uint32_t pointCount {0};
    // Corner control register values (ready to write directly).
    uint32_t startCntl[3] {};   // B, G, R (6e12 x0 = 2^-10, start_segment = 0)
    uint32_t startSlope[3] {};  // B, G, R (6e12 slope = y0 / x0)
    uint32_t startBase[3] {};   // B, G, R (0)
    uint32_t endCntl1[3] {};    // B, G, R (6e12 y_end)
    uint32_t endCntl2[3] {};    // B, G, R (bits 15:0 = 6e10 x_end=1.0, bits 31:16 = 6e10 slope=0)
    uint32_t offset[3] {};      // B, G, R (0)
    uint32_t regionRegs[kHwRegionRegs] {}; // REGION_0_1 .. REGION_32_33
    uint32_t lutR[kHwPoints] {};
    uint32_t lutG[kHwPoints] {};
    uint32_t lutB[kHwPoints] {};
};

// Build a DCN 3.2.1 MPCC_OGAM hardware LUT from macOS 16-bit R/G/B gamma arrays.
// Returns false on invalid arguments; sets `out->bypass = true` for identity tables.
inline bool buildHwLut(const uint16_t *r, const uint16_t *g, const uint16_t *b,
                       uint32_t count, HwLut *out) {
    if (!out || !r || !g || !b || count < 2u || count > kMaxInputEntries) return false;
    memset(out, 0, sizeof(*out));
    if (isIdentityLut(r, g, b, count)) {
        out->bypass = true;
        return true;
    }

    static constexpr uint8_t kSegBits[kNumRegions] = {3, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    constexpr uint64_t kOne = 1ull << 32;
    constexpr uint64_t kXStart = kOne >> 10; // 2^-10

    uint32_t pt = 0u;
    uint32_t offsets[34] {};
    uint8_t segs[34] {};
    uint32_t curOff = 0u;
    for (uint32_t regIdx = 0u; regIdx < kNumRegions; regIdx++) {
        const uint32_t nSeg = 1u << kSegBits[regIdx];
        offsets[regIdx] = curOff;
        segs[regIdx] = kSegBits[regIdx];
        curOff += nSeg;

        // Region `regIdx` covers [2^(-10 + regIdx), 2^(-9 + regIdx)].
        const uint64_t regionBase = kOne >> (10u - regIdx);
        const uint64_t step = regionBase >> kSegBits[regIdx];
        for (uint32_t s = 0u; s < nSeg; s++) {
            const uint64_t x = regionBase + static_cast<uint64_t>(s) * step;
            out->lutR[pt] = encodeFloat6e12(sampleLutQ32(r, count, x));
            out->lutG[pt] = encodeFloat6e12(sampleLutQ32(g, count, x));
            out->lutB[pt] = encodeFloat6e12(sampleLutQ32(b, count, x));
            pt++;
        }
    }
    // Last point: x = 1.0 (2^0).
    const uint64_t yEndR = sampleLutQ32(r, count, kOne);
    const uint64_t yEndG = sampleLutQ32(g, count, kOne);
    const uint64_t yEndB = sampleLutQ32(b, count, kOne);
    out->lutR[pt] = encodeFloat6e12(yEndR);
    out->lutG[pt] = encodeFloat6e12(yEndG);
    out->lutB[pt] = encodeFloat6e12(yEndB);
    pt++;
    offsets[kNumRegions] = curOff; // 152

    // Pack the 17 REGION_2i_2i+1 registers (2 regions per dword).
    for (uint32_t i = 0u; i < kHwRegionRegs; i++) {
        const uint32_t r0 = 2u * i;
        const uint32_t r1 = r0 + 1u;
        out->regionRegs[i] =
            (offsets[r0] & 0x1ffu) |
            (static_cast<uint32_t>(segs[r0] & 0x7u) << 12) |
            ((offsets[r1] & 0x1ffu) << 16) |
            (static_cast<uint32_t>(segs[r1] & 0x7u) << 28);
    }

    // Corner points: index 0 = B, 1 = G, 2 = R.
    const uint16_t *ch[3] = {b, g, r};
    const uint64_t yEnds[3] = {yEndB, yEndG, yEndR};
    const uint32_t xStartF = encodeFloat6e12(kXStart);
    const uint32_t xEndF = encodeFloat6e10(kOne);
    for (uint32_t c = 0u; c < 3u; c++) {
        const uint64_t yZero = sampleLutQ32(ch[c], count, 0ull);
        const uint64_t y0 = sampleLutQ32(ch[c], count, kXStart);
        // Linear slope from 0 to xStart = 2^-10 is (y(2^-10) - y(0)) / 2^-10.
        const uint64_t slope0 = (y0 > yZero) ? ((y0 - yZero) << 10) : 0ull;
        out->startCntl[c] = xStartF & 0x3ffffu;
        out->startSlope[c] = encodeFloat6e12(slope0) & 0x3ffffu;
        out->startBase[c] = encodeFloat6e12(yZero) & 0x3ffffu;
        out->endCntl1[c] = encodeFloat6e12(yEnds[c]) & 0x3ffffu;
        out->endCntl2[c] = xEndF & 0xffffu; // end slope = 0 in bits 31:16
        out->offset[c] = 0u;
    }

    bool equal = true;
    for (uint32_t i = 0u; i < pt; i++) {
        if (out->lutR[i] != out->lutG[i] || out->lutR[i] != out->lutB[i]) {
            equal = false;
            break;
        }
    }
    out->bypass = false;
    out->rgbEqual = equal;
    out->pointCount = pt;
    return true;
}

// Convert macOS IOFramebuffer setGammaTable inputs (8-bit or 16-bit, 1 or 3
// channels) into canonical 16-bit R/G/B arrays of `dataCount` entries.
inline bool normalizeMacGammaTable(uint32_t channelCount, uint32_t dataCount,
                                   uint32_t dataWidth, const void *data,
                                   uint16_t *outR, uint16_t *outG, uint16_t *outB) {
    if (!data || !outR || !outG || !outB) return false;
    if ((channelCount != 1u && channelCount != 3u) || dataCount < 2u || dataCount > kMaxInputEntries)
        return false;
    if (dataWidth == 8u) {
        const uint8_t *src = static_cast<const uint8_t *>(data);
        for (uint32_t i = 0u; i < dataCount; i++) {
            const uint16_t vr = static_cast<uint16_t>((static_cast<uint16_t>(src[i]) << 8) | src[i]);
            if (channelCount == 1u) {
                outR[i] = outG[i] = outB[i] = vr;
            } else {
                const uint8_t g8 = src[dataCount + i];
                const uint8_t b8 = src[2u * dataCount + i];
                outR[i] = vr;
                outG[i] = static_cast<uint16_t>((static_cast<uint16_t>(g8) << 8) | g8);
                outB[i] = static_cast<uint16_t>((static_cast<uint16_t>(b8) << 8) | b8);
            }
        }
        return true;
    }
    if (dataWidth == 16u) {
        const uint16_t *src = static_cast<const uint16_t *>(data);
        if (channelCount == 1u) {
            for (uint32_t i = 0u; i < dataCount; i++) outR[i] = outG[i] = outB[i] = src[i];
        } else {
            memcpy(outR, src, dataCount * sizeof(uint16_t));
            memcpy(outG, src + dataCount, dataCount * sizeof(uint16_t));
            memcpy(outB, src + 2u * dataCount, dataCount * sizeof(uint16_t));
        }
        return true;
    }
    return false;
}

// Select the inactive LUT bank (0 = RAMA, 1 = RAMB) given the current
// MPCC_OGAM_CONTROL register value so updates flip atomically at VUpdate.
inline uint32_t selectNextRamBank(uint32_t controlReg) {
    const uint32_t curMode = (controlReg & kOgamModeCurrentMask) >> 7;
    if (curMode != kOgamModeRam) return 0u; // currently bypass -> program RAMA
    const bool curIsRamB = (controlReg & kOgamSelectCurrentBit) != 0u;
    return curIsRamB ? 0u : 1u;
}

// Program `lut` into MPCC_OGAM[pipe] through MMIO callbacks operating on DMU
// segment 3 dword offsets. Returns true on success (false if SRAM power-up times out).
template <typename ReadFn, typename WriteFn, typename DelayUsFn>
inline bool programPipeOgam(uint32_t pipe, const HwLut &lut,
                            ReadFn &&rd3, WriteFn &&wr3, DelayUsFn &&delayUs) {
    if (pipe >= kMaxPipes) return false;
    const uint32_t base = kOgamBase[pipe];
    const uint32_t ctrl = rd3(base + kOffControl);
    if (ctrl == 0xffffffffu) return false;

    if (lut.bypass || lut.pointCount == 0u || lut.pointCount > kHwPoints) {
        wr3(base + kOffControl, (ctrl & ~kOgamModeMask) | kOgamModeBypass);
        return true;
    }

    // 1. Power up MPCC OGAM SRAM and wait for PWR_STATE == 0 (up to 100 us).
    const uint32_t pwrReg = kMpccMemPwrCtrl[pipe];
    const uint32_t pwr0 = rd3(pwrReg);
    if (pwr0 == 0xffffffffu) return false;
    wr3(pwrReg, pwr0 | kMemPwrDis);
    bool powered = false;
    for (uint32_t i = 0u; i < 20u; i++) {
        if ((rd3(pwrReg) & kMemPwrStateMask) == 0u) { powered = true; break; }
        delayUs(10u);
    }
    if (!powered) return false;

    // 2. Pick the inactive LUT RAM bank (A or B) for tear-free double-buffered update.
    const uint32_t nextBank = selectNextRamBank(ctrl);
    const uint32_t ramBase = base + (nextBank == 0u ? kOffRamABase : kOffRamBBase);
    const uint32_t hostSel = nextBank ? kLutHostSelRamB : 0u;

    // 3. Program corner points and exponential region boundaries.
    wr3(ramBase + kRamStartCntlB, lut.startCntl[0]);
    wr3(ramBase + kRamStartCntlG, lut.startCntl[1]);
    wr3(ramBase + kRamStartCntlR, lut.startCntl[2]);
    wr3(ramBase + kRamStartSlopeB, lut.startSlope[0]);
    wr3(ramBase + kRamStartSlopeG, lut.startSlope[1]);
    wr3(ramBase + kRamStartSlopeR, lut.startSlope[2]);
    wr3(ramBase + kRamStartBaseB, lut.startBase[0]);
    wr3(ramBase + kRamStartBaseG, lut.startBase[1]);
    wr3(ramBase + kRamStartBaseR, lut.startBase[2]);
    wr3(ramBase + kRamEndCntl1B, lut.endCntl1[0]);
    wr3(ramBase + kRamEndCntl2B, lut.endCntl2[0]);
    wr3(ramBase + kRamEndCntl1G, lut.endCntl1[1]);
    wr3(ramBase + kRamEndCntl2G, lut.endCntl2[1]);
    wr3(ramBase + kRamEndCntl1R, lut.endCntl1[2]);
    wr3(ramBase + kRamEndCntl2R, lut.endCntl2[2]);
    wr3(ramBase + kRamOffsetB, lut.offset[0]);
    wr3(ramBase + kRamOffsetG, lut.offset[1]);
    wr3(ramBase + kRamOffsetR, lut.offset[2]);
    for (uint32_t i = 0u; i < kHwRegionRegs; i++)
        wr3(ramBase + kRamRegion01 + i, lut.regionRegs[i]);

    // 4. Stream LUT_DATA entries into the chosen bank.
    if (lut.rgbEqual) {
        wr3(base + kOffLutControl, hostSel | kLutColorMaskAll);
        wr3(base + kOffLutIndex, 0u);
        for (uint32_t i = 0u; i < lut.pointCount; i++)
            wr3(base + kOffLutData, lut.lutR[i] & 0x3ffffu);
    } else {
        wr3(base + kOffLutControl, hostSel | kLutColorMaskR);
        wr3(base + kOffLutIndex, 0u);
        for (uint32_t i = 0u; i < lut.pointCount; i++)
            wr3(base + kOffLutData, lut.lutR[i] & 0x3ffffu);

        wr3(base + kOffLutControl, hostSel | kLutColorMaskG);
        wr3(base + kOffLutIndex, 0u);
        for (uint32_t i = 0u; i < lut.pointCount; i++)
            wr3(base + kOffLutData, lut.lutG[i] & 0x3ffffu);

        wr3(base + kOffLutControl, hostSel | kLutColorMaskB);
        wr3(base + kOffLutIndex, 0u);
        for (uint32_t i = 0u; i < lut.pointCount; i++)
            wr3(base + kOffLutData, lut.lutB[i] & 0x3ffffu);
    }

    // 5. Enable OGAM RAM mode and flip MPCC_OGAM_SELECT to the newly written bank.
    uint32_t nextCtrl = (ctrl & ~(kOgamModeMask | kOgamSelectBit)) | kOgamModeRam;
    if (nextBank) nextCtrl |= kOgamSelectBit;
    wr3(base + kOffControl, nextCtrl);
    return true;
}

} // namespace dcn_gamma
} // namespace rn_navi33

#endif
