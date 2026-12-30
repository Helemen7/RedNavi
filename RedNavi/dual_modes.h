// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// The second head at other refresh rates, 1920x1080 only: what follows from the timing is computed here, what only a Linux capture can give is named in
// from_capture, and a mode without those values is refused. 144 Hz ran on hardware on 2026-12-26, 165 Hz has not. Pure functions for the driver and tests/host/dual_modes_test.cpp.
// Every formula gives Linux's value at 60, 144 and 165 Hz (tests/fixtures/pipe1_747e*.tsv) and, where a record has the register, in the
// single-screen records at 720p60, 1080p60 and 1080p144 (docs/logs/linux-reference/modes/). The plane is linear XRGB8888, unscaled.
#pragma once
#include "dual_pipe.h"
#include "rn_dp_stream.h"

namespace rn_dual {
constexpr uint32_t hbr2 = 0x14;
constexpr rn_mode mode_60 = {148500, 1920, 88, 44, 148, 2200, 1080, 4, 5, 36, 1125, 1, 1, 0, 16, 60};
constexpr rn_mode mode_144 = {325670, 1920, 24, 32, 80, 2056, 1080, 3, 5, 12, 1100, 1, 1, 0, 0, 144};      // fb-timing of the iiyama PL2470H
constexpr rn_mode mode_165 = {380960, 1920, 48, 64, 48, 2080, 1080, 3, 5, 22, 1110, 1, 0, 0, 0, 165};      // same monitor

// Registers that change with the mode, or with both modes, and have no formula with evidence behind it.
struct Range { uint8_t base; uint16_t first, last; const char *why; };
constexpr Range from_capture[] = {
    {2, 0x1bae, 0x1bae, "OTG_H_TIMING_CNTL: bit 17 differs between the records of 60 and 144 Hz"},
    {2, 0x1c08, 0x1c08, "VREADY: depends on DPPCLK and the deep-sleep DCFCLK of both heads"},
    {2, 0x1c07, 0x1c07, "VUPDATE width, the high half: as VREADY. The low half, the offset, is a formula"},
    {2, 0x706, 0x706, "MIN_TTU_VBLANK"},
    {2, 0x707, 0x708, "time for one request, normal and prefetch: rounded differently for linear surfaces, one record only"},
    {2, 0x722, 0x722, "DST_AFTER_SCALER: only where after_scaler() cannot tell"},
    {2, 0x723, 0x723, "prefetch: lines and ratio"},
    {2, 0x725, 0x725, "VBLANK_PARAMETERS_0"},
    {2, 0x735, 0x735, "PER_LINE_DELIVERY_PRE: follows the prefetch ratio"},
    {2, two_head_first, two_head_first + two_head_count - 1, "watermarks and bandwidth fractions: one set for both heads together"},
};

// The delay through the scaler is 219.78 to 221.05 pixels in all records. False where the two ends give different register values.
inline bool after_scaler(const rn_mode &m, uint32_t *out) {
    *out = 21978u * 500u / m.pclk_khz;
    return *out == 22104u * 500u / m.pclk_khz;
}
inline uint32_t vstartup(const rn_mode &m) { return static_cast<uint32_t>(m.vtotal) - m.vactive - 1; }
inline uint32_t vupdate_offset(const rn_mode &m) { return (m.htotal + 2u) / 4; }
inline uint32_t dp_m(const rn_mode &m, uint32_t rate) { return static_cast<uint32_t>(m.pclk_khz * 0x8000ull / (rate * 27000)); }      // N is 0x8000
// The register 1:0x64 for a mode, from the value it has. Shared with HDMI: only ever raised, and before the guard is read.
inline uint32_t dispclk(const rn_mode &m, uint32_t current) { int changed; return rn_dispclk_register(current, &m, &changed); }

// The value of a register that follows from the timing alone. False: not one of those.
inline bool formula(const rn_mode &m, uint8_t base, uint16_t dword, uint32_t rate, uint32_t *out) {
    const uint32_t hblank = m.hsync + m.hbp, vblank = m.vsync + m.vbp, vstart = m.vtotal - m.vfp;      // both counted from the start of sync
    // HUBP counts in cycles of 50 MHz.
    auto cycles = [&m](uint32_t pixels, uint32_t scale) { return static_cast<uint32_t>(pixels * 50000ull * scale / m.pclk_khz); };
    if (base == 1 && dword == 0x85) { *out = m.pclk_khz * 500; return true; }                          // DP_DTO1_PHASE, two pixels a cycle
    if (base != 2) return false;
    switch (dword) {
        case 0x1baa: *out = m.htotal - 1u; return true;
        case 0x1bab: *out = hblank << 16 | (m.htotal - m.hfp); return true;
        case 0x1bac: *out = static_cast<uint32_t>(m.hsync) << 16; return true;
        case 0x1bad: *out = !m.hsync_pos; return true;
        case 0x1baf: *out = m.vtotal - 1u; return true;
        case 0x1bb6: *out = vblank << 16 | vstart; return true;
        case 0x1bb7: *out = static_cast<uint32_t>(m.vsync) << 16; return true;
        case 0x1bb8: *out = !m.vsync_pos; return true;
        case 0x1c06: *out = vstartup(m); return true;
        case 0x52f: *out = vstart << 16 | (vstartup(m) - vblank - 1); return true;                     // VTG1 without its enable, bit 31
        case 0x254c: *out = static_cast<uint32_t>(m.htotal) << 16 | m.vtotal; return true;             // MSA
        case 0x254d: *out = hblank << 16 | vblank; return true;
        case 0x254e: *out = (m.hsync | (m.hsync_pos ? 0u : 0x8000u)) << 16 | m.vsync | (m.vsync_pos ? 0u : 0x8000u); return true;
        case 0x254f: *out = static_cast<uint32_t>(m.hactive) << 16 | m.vactive; return true;
        case 0x2512: *out = dp_m(m, rate); return true;
        case 0x705: *out = cycles(m.htotal, 4) << 16; return true;                                     // high watermark: four lines
        case 0x71f: *out = vblank << 16 | cycles(hblank, 1); return true;
        case 0x720: *out = (vstart + 1) * 4; return true;
        case 0x721: *out = cycles(m.htotal, 256); return true;
        case 0x722: return after_scaler(m, out);
        case 0x736: *out = cycles(m.hactive, 1); return true;
        case 0x738: *out = cycles(1, 1u << 19); return true;
        default: return false;
    }
}

// What a capture gave for one timing. 60 Hz needs none: dual_pipe.h is that capture.
struct Capture { uint32_t pclk_khz; uint16_t htotal, vtotal; const RegValue *regs; uint32_t count; };
constexpr bool same_timing(const rn_mode &a, const rn_mode &b) {
    return a.pclk_khz == b.pclk_khz && a.hactive == b.hactive && a.hfp == b.hfp && a.hsync == b.hsync && a.hbp == b.hbp && a.htotal == b.htotal &&
           a.vactive == b.vactive && a.vfp == b.vfp && a.vsync == b.vsync && a.vbp == b.vbp && a.vtotal == b.vtotal &&
           a.hsync_pos == b.hsync_pos && a.vsync_pos == b.vsync_pos;
}
inline bool find(const RegValue *r, uint32_t count, uint8_t base, uint16_t dword, uint32_t *out) {
    for (uint32_t i = 0; i < count; i++) if (r[i].base == base && r[i].dword == dword) { *out = r[i].value; return true; }
    return false;
}
// What the driver writes at 60 Hz. Without DP_VID_M, which follows the link rate.
inline bool at_60(uint8_t base, uint16_t dword, uint32_t *out) {
    if (base == 2 && dword >= two_head_first && dword < two_head_first + two_head_count) { *out = two_head_watermarks[dword - two_head_first]; return true; }
    return find(pipe_regs, sizeof pipe_regs / sizeof *pipe_regs, base, dword, out) || find(stream_regs, sizeof stream_regs / sizeof *stream_regs, base, dword, out) ||
           find(plane_regs, sizeof plane_regs / sizeof *plane_regs, base, dword, out);
}

enum Source : uint32_t { from_none, from_formula, from_linux, from_60 };                               // from_60: does not depend on the mode
// The value for a register of dual_pipe.h's tables, the watermarks or DP_VID_M. from_none: nobody knows it for this mode.
inline Source value(const rn_mode &m, const Capture *c, uint8_t base, uint16_t dword, uint32_t rate, uint32_t *out) {
    if (formula(m, base, dword, rate, out)) return from_formula;
    if (same_timing(m, mode_60)) return at_60(base, dword, out) ? from_60 : from_none;
    for (const Range &r : from_capture) if (r.base == base && dword >= r.first && dword <= r.last)
        return c && find(c->regs, c->count, base, dword, out) ? from_linux : from_none;
    return at_60(base, dword, out) ? from_60 : from_none;
}

// Calls missing(range, dword) for each value a mode still lacks and returns how many there are.
template <typename F> inline uint32_t each_missing(const rn_mode &m, const Capture *c, F missing) {
    uint32_t n = 0, v;
    for (const Range &r : from_capture) for (uint32_t d = r.first; d <= r.last; d++)
        if (value(m, c, r.base, static_cast<uint16_t>(d), hbr2, &v) == from_none) { missing(r, static_cast<uint16_t>(d)); n++; }
    return n;
}

// Values that contradict each other or the timing. Nothing may be missing.
inline bool plausible(const rn_mode &m, const Capture *c, uint32_t rate = hbr2) {
    uint32_t ttu = 0, prefetch = 0, update = 0;
    value(m, c, 2, 0x706, rate, &ttu); value(m, c, 2, 0x723, rate, &prefetch); value(m, c, 2, 0x1c07, rate, &update);
    const uint64_t blank = (m.vtotal - m.vactive) * m.htotal * 50000ull / m.pclk_khz;                  // in cycles of 50 MHz
    return (ttu & 0xffffff) <= blank && prefetch >> 24 <= vstartup(m) * 4 && (update & 0xffff) == vupdate_offset(m);
}

enum Ready : uint32_t { ready, not_timing, not_link, not_captured, not_this_mode, not_plausible };
// Whether the second head can be set to m over the trained link. The only way to a mode: a hole in the capture, or one of another mode, refuses it.
inline Ready mode_ready(const rn_mode &m, const Capture *c, uint32_t rate, uint32_t lanes) {
    if (!rn_dp::timingOk(m) || m.hactive != image_width || m.vactive != image_height || m.vfp < 2) return not_timing;
    if (!rn_dp::fits(m, rate, 8, lanes)) return not_link;
    if (same_timing(m, mode_60)) return ready;
    if (c && (c->pclk_khz != m.pclk_khz || c->htotal != m.htotal || c->vtotal != m.vtotal)) return not_this_mode;
    if (each_missing(m, c, [](const Range &, uint16_t) {})) return not_captured;
    // 60 Hz's prefetch in a capture of another mode is a copying error: it is a number of lines, and the lines are shorter.
    uint32_t prefetch = 0, old = 0;
    if (value(m, c, 2, 0x723, rate, &prefetch) && at_60(2, 0x723, &old) && prefetch == old) return not_plausible;
    return plausible(m, c, rate) ? ready : not_plausible;
}

// How long the plane runs from DET alone, in ns: whole swaths, less half of one for two planes and a line for the scaler. The line buffer is not counted.
inline uint32_t buffer_ns(const rn_mode &m, uint32_t segments, uint32_t swath_lines) {
    const uint32_t lines = segments * 65536 / (m.hactive * 4u) / swath_lines * swath_lines, off = swath_lines + 2;      // off in half lines
    return lines * 2 <= off ? 0 : static_cast<uint32_t>((lines * 2 - off) * 500000ull * m.htotal / m.pclk_khz);
}
} // namespace rn_dual
