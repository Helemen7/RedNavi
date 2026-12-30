// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// What a DisplayPort stream needs beyond the timing, as plain arithmetic for the kext and tests/host/dp_stream_test.cpp: how many
// bits per colour fit the link, the pixel format registers for them, and the plane's start-up for lines shorter than the firmware's.
#ifndef RN_DP_STREAM_H
#define RN_DP_STREAM_H

#include <stdint.h>
#include "edid.h"
#include "hdmi_mode.h"

namespace rn_dp {

// One way to send a mode: DPCD rate code, bits per colour (RGB), one pixel per clock as the firmware does it or
// two as Linux does it (half the DTO clock, needed above the 716 MHz reference of the DTO).
// dsc: compressed to 16 bits per pixel (rn_dsc.h), bpc is then what goes into the compressor.
struct Try { uint8_t rate, bpc; bool onePixel; bool dsc {false}; };

// Whether DPCD 202h (two lanes a byte) has every bit of mask set for each lane of the link: 1 clock recovery, 2 equalisation, 4 symbol lock.
inline bool lanesHave(const uint8_t *status, unsigned lanes, unsigned mask) {
    for (unsigned i = 0; i < lanes; i++) if (((status[i / 2] >> (i & 1 ? 4 : 0)) & mask) != mask) return false;
    return lanes != 0;
}

// One DPCD transfer, asked again while the monitor answers AUX DEFER (reply 2, "not yet"). Linux gives it seven more goes. The iiyama PL2470H deferred
// the first read of the lane status after every drive change in the equalisation, 27 of 27 in the Linux run of 2026-12-28, and never otherwise in
// a training. Nothing else is asked again: a monitor that is gone does not answer at all. transfer(&reply) says whether it was acknowledged.
constexpr uint32_t aux_defer = 2, aux_defer_retries = 7;
template <class Transfer, class Pause> inline bool untilAnswered(Transfer transfer, Pause pause) {
    for (uint32_t i = 0;; i++) {
        uint32_t reply = 0xff;
        if (transfer(&reply)) return true;
        if (reply != aux_defer || i == aux_defer_retries) return false;
        pause();
    }
}

// The rate code to train at, at most: what the monitor names in DPCD 1 (HBR3 only with TPS4, its training pattern), as a rate that exists.
inline uint8_t maxRateOf(uint8_t dpcdRate, bool tps4) {
    return dpcdRate >= 0x1e && tps4 ? 0x1e : dpcdRate >= 0x14 ? 0x14 : dpcdRate >= 0x0a ? 0x0a : 0x06;
}

// At most 95% of the 8b/10b payload, without DSC.
inline bool fits(const rn_mode &m, unsigned rate, unsigned bpc, unsigned lanes = 4) {
    return static_cast<uint64_t>(m.pclk_khz) * bpc * 3 * 100 <= static_cast<uint64_t>(rate) * 216000ull * lanes * 95;
}

inline bool timingOk(const rn_mode &m) {
    return m.pclk_khz && m.refresh_hz && m.hactive >= 640 && m.vactive >= 480 && m.hactive <= 4096 && m.vactive <= 2160 && m.hsync && m.vsync &&
           static_cast<uint32_t>(m.hactive) + m.hfp + m.hsync + m.hbp == m.htotal &&
           static_cast<uint32_t>(m.vactive) + m.vfp + m.vsync + m.vbp == m.vtotal;
}

// The ways to try for a mode, best first, at most three; 0 when the link cannot carry it. A mode the firmware's own setup covers
// starts with that setup, because it is the one known to give a picture. A monitor without HBR2 gets its own fastest rate instead.
inline unsigned tries(const rn_mode &m, unsigned maxRate, Try out[3], unsigned lanes = 4) {
    unsigned n = 0;
    if (!timingOk(m)) return 0;
    const uint8_t usual = static_cast<uint8_t>(maxRate < 0x14 ? maxRate : 0x14);
    if (m.pclk_khz <= 340000 && fits(m, usual, 10, lanes)) out[n++] = {usual, 10, true};
    const unsigned rates[] = {usual, 0x1e};
    for (unsigned r : rates) if (r <= maxRate && n < 3 && fits(m, r, 8, lanes)) out[n++] = {static_cast<uint8_t>(r), 8, false};
    if (!n && fits(m, maxRate, 6, lanes)) { out[0] = out[1] = {static_cast<uint8_t>(maxRate), 6, false}; n = 2; }      // the same twice: training can fail once
    return n;
}

// Where the link carries fewer than 8 bits per colour, DSC goes first and the way known to work stays behind it. 16 bits per pixel, with 3% for FEC.
inline unsigned compressedFirst(Try out[3], unsigned n, uint8_t bpc) {
    if (!n || n > 2 || out[0].bpc >= 8 || out[0].rate != 0x1e) return n;
    for (unsigned i = n; i; i--) out[i] = out[i - 1];
    out[0] = {0x1e, bpc, false, true};
    return n + 1;
}

// DCFCLK the SMU may go down to between two requests of the plane (dml32_CalculateDCFCLKDeepSleep: one unscaled 4 byte plane, 64 byte bus, 15% margin).
inline uint32_t deepSleepMhz(const rn_mode &m) { return static_cast<uint32_t>((static_cast<uint64_t>(m.pclk_khz) * 115 / 1600 + 999) / 1000); }

struct Format {
    uint32_t dtoPhase;       // DP_DTO0_PHASE (modulo 716.67 MHz in Hz)
    uint32_t rateDiv;        // OTG_PIXEL_RATE_DIV bits 2:0 (K1 bit 0, K2 bits 2:1: 1 by two, 3 by four)
    uint32_t pixelFormat;    // DP_PIXEL_FORMAT: component depth 26:24, two pixels per cycle bit 30, RGB
    uint32_t msa;            // DP_MSA_COLORIMETRY: MISC0 in 31:24
    uint32_t vidTiming;      // DP_VID_TIMING: M/N generation bit 8, N times two bit 10
    uint32_t fifoMode;       // DIG_FIFO_CTRL0 bit 8: two pixels
    uint32_t dynExp, fmtControl, fmtDepth;       // FMT: expansion, dither frame counter, spatial dither to bpc
};

inline Format format(const rn_mode &m, unsigned bpc, bool onePixel) {
    Format f {};
    const uint32_t depth = bpc >= 10 ? 2 : bpc >= 8 ? 1 : 0;        // the same code in DP_COMPONENT_DEPTH, MISC0 bits 7:5 and FMT_SPATIAL_DITHER_DEPTH
    f.dtoPhase = m.pclk_khz * (onePixel ? 1000u : 500u);
    f.rateDiv = onePixel ? 6 : 2;
    f.pixelFormat = (depth << 24) | (onePixel ? 0 : 1u << 30);
    f.msa = (depth << 5) << 24;
    f.vidTiming = 0x100u | (onePixel ? 0 : 1u << 10);
    f.fifoMode = onePixel ? 0 : 1u << 8;
    f.dynExp = depth == 2 ? 0x01 : depth == 1 ? 0x11 : 0;           // opp1_set_dyn_expansion
    f.fmtDepth = 0xc100u | (depth << 11);                           // spatial dither, RGB random, high pass
    if (!depth) { f.fmtDepth |= 1u << 13; f.fmtControl = (15u << 8) | (2u << 12); }      // 6 bits: a new pattern each frame (opp1_set_spatial_dither)
    return f;
}

// computeRegs keeps the firmware's start-up line, which is a number of lines. With shorter lines the plane would have less time
// to fetch its first ones: the start-up and the prefetch get the firmware's time back, as far as the blank allows.
inline void keepStartupTime(rn_hdmi::PipeRegs &r, const rn_hdmi::PipeBaseline &b, const rn_mode &m, uint32_t prefetchBase, uint32_t *prefetch) {
    *prefetch = prefetchBase;
    const uint32_t vsBase = b.vStartup & 0x3ffu;
    const uint64_t num = static_cast<uint64_t>(b.mode.htotal) * m.pclk_khz, den = static_cast<uint64_t>(m.htotal) * b.mode.pclk_khz;
    if (!vsBase || !den || num <= den) return;
    uint32_t vs = static_cast<uint32_t>((vsBase * num + den - 1) / den);
    const uint32_t room = static_cast<uint32_t>(m.vtotal) - m.vactive - 1u;
    if (vs > room) vs = room;
    if (vs <= r.vStartup) return;
    r.vStartup = vs;
    const uint32_t blankEnd = static_cast<uint32_t>(m.vsync) + m.vbp;
    r.vtgControl = (r.vtgControl & 0xffff8000u) | ((vs > blankEnd ? vs - blankEnd : 0u) & 0x7fffu);
    uint32_t lines = (prefetchBase >> 24) * vs / vsBase;           // DST_Y_PREFETCH, quarter lines, same share of the start-up
    if (lines > 255) lines = 255;
    *prefetch = (prefetchBase & 0x00ffffffu) | (lines << 24);
}

}

#endif
