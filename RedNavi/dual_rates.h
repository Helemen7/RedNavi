// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// The rates above 60 Hz that the second head can run at (boot-arg rednavi_dual_hz), with what Linux wrote on 2026-12-26 to the registers that dual_modes.h has
// no formula for: DP-1 started directly at that rate beside HDMI at 1080p60 (tests/fixtures/pipe1_747e_144.tsv and _165.tsv).
// 144 Hz ran on the RX 7800 XT on 2026-12-26; 165 Hz ran for 16 seconds the same day.
#pragma once
#include "dual_modes.h"

namespace rn_dual {
constexpr RegValue linux_144[] = {
    {2, 0x1bae, 0x30000}, {2, 0x1c08, 0x103}, {2, 0x1c07, 0xc60202}, {2, 0x706, 0xe0000add}, {2, 0x707, 0x8002400}, {2, 0x708, 0x2400},
    {2, 0x722, 0x21}, {2, 0x723, 0x27080000}, {2, 0x725, 0x201}, {2, 0x735, 0x126}, {2, 0x4fe, 0x350}, {2, 0x4ff, 0x418}, {2, 0x500, 0x18f},
    {2, 0x501, 0xb92}, {2, 0x502, 0xa35}, {2, 0x503, 0x5170}, {2, 0x504, 0x832}, {2, 0x505, 0xf5}, {2, 0x506, 0x0}, {2, 0x507, 0x257},
    {2, 0x508, 0x31f}, {2, 0x509, 0x18f}, {2, 0x50a, 0xa98}, {2, 0x50b, 0x93c}, {2, 0x50c, 0x5077}, {2, 0x50d, 0x739}, {2, 0x50e, 0x6a},
    {2, 0x50f, 0x0}, {2, 0x510, 0x350}, {2, 0x511, 0x418}, {2, 0x512, 0x18f}, {2, 0x513, 0xb92}, {2, 0x514, 0xa35}, {2, 0x515, 0xd14},
    {2, 0x516, 0xd14}, {2, 0x517, 0xf5}, {2, 0x518, 0x0}, {2, 0x519, 0x350}, {2, 0x51a, 0x418}, {2, 0x51b, 0x18f}, {2, 0x51c, 0xb92}, {2, 0x51d, 0xa35},
    {2, 0x51e, 0x5170}, {2, 0x51f, 0x832}, {2, 0x520, 0xf5}, {2, 0x521, 0x0},
};
constexpr RegValue linux_165[] = {
    {2, 0x1bae, 0x30000}, {2, 0x1c08, 0x10e}, {2, 0x1c07, 0xce0208}, {2, 0x706, 0xe0001219}, {2, 0x707, 0x8002000}, {2, 0x708, 0x2000},
    {2, 0x722, 0x1c}, {2, 0x723, 0x2e080000}, {2, 0x725, 0x201}, {2, 0x735, 0xfb}, {2, 0x4fe, 0x350}, {2, 0x4ff, 0x418}, {2, 0x500, 0x18f},
    {2, 0x501, 0xb90}, {2, 0x502, 0xa34}, {2, 0x503, 0x5170}, {2, 0x504, 0x832}, {2, 0x505, 0xc5}, {2, 0x506, 0x0}, {2, 0x507, 0x257},
    {2, 0x508, 0x31f}, {2, 0x509, 0x18f}, {2, 0x50a, 0xa97}, {2, 0x50b, 0x93a}, {2, 0x50c, 0x5077}, {2, 0x50d, 0x739}, {2, 0x50e, 0x57},
    {2, 0x50f, 0x0}, {2, 0x510, 0x350}, {2, 0x511, 0x418}, {2, 0x512, 0x18f}, {2, 0x513, 0xb90}, {2, 0x514, 0xa34}, {2, 0x515, 0xd14},
    {2, 0x516, 0xd14}, {2, 0x517, 0xc5}, {2, 0x518, 0x0}, {2, 0x519, 0x350}, {2, 0x51a, 0x418}, {2, 0x51b, 0x18f}, {2, 0x51c, 0xb90}, {2, 0x51d, 0xa34},
    {2, 0x51e, 0x5170}, {2, 0x51f, 0x832}, {2, 0x520, 0xc5}, {2, 0x521, 0x0},
};
struct Rate { rn_mode mode; Capture capture; };
constexpr Rate rates[] = {
    {mode_144, {mode_144.pclk_khz, mode_144.htotal, mode_144.vtotal, linux_144, sizeof linux_144 / sizeof *linux_144}},
    {mode_165, {mode_165.pclk_khz, mode_165.htotal, mode_165.vtotal, linux_165, sizeof linux_165 / sizeof *linux_165}},
};
// nullptr: 60 Hz, also for a number that is not offered.
inline const Rate *rate(uint32_t hz) {
    for (const Rate &r : rates) if (r.mode.refresh_hz == hz) return &r;
    return nullptr;
}
constexpr uint32_t menu_hz[] = {60, 144, 165}, menu_count = 3;      // what System Settings offers for the second desktop
// A mode DisplayPort may have on the first pipe with HDMI on the second.
inline bool first_rate(const rn_mode &m) {
    for (const Rate &r : rates) if (same_timing(m, r.mode)) return true;
    return mode_ok(m);
}
// The rates of menu_hz that the monitor has with exactly our timing, a bit each.
inline uint32_t monitor_rates(const rn_edid_info &info) {
    uint32_t bits = 0;
    for (uint32_t k = 0; k < sizeof menu_hz / sizeof *menu_hz; k++) {
        const Rate *const r = rate(menu_hz[k]);
        for (unsigned i = 0; i < info.mode_count; i++) if (r ? same_timing(info.modes[i], r->mode) : mode_ok(info.modes[i])) bits |= 1u << k;
    }
    return bits;
}
inline bool has_rate(uint32_t bits, uint32_t hz) {
    for (uint32_t k = 0; k < sizeof menu_hz / sizeof *menu_hz; k++) if (menu_hz[k] == hz) return bits & (1u << k);
    return false;
}
} // namespace rn_dual
