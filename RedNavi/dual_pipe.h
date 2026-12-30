// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// The second head of the RX 7800 XT: display pipe 1 (HUBP1, DPP1, MPCC1, OPP1, OTG1) and the stream on DIG4, for 1920x1080 at 60 Hz with a
// 148.5 MHz pixel clock; dual_modes.h has what changes at a higher rate. The values are what Linux wrote to these registers with HDMI on pipe 0 (tests/fixtures/pipe1_747e.tsv).
// Plain data for RedNaviProbe::dualPicture() and tests/host/dual_train_test.cpp.
// shortcut: 1920x1080 only, and rates with a Linux capture; the display mode math of Linux when another size is wanted.
#pragma once
#include <stdint.h>
#include "edid.h"

namespace rn_dual {
struct RegValue { uint8_t base; uint16_t dword; uint32_t value; };                  // from DMU base 1, 2 or 3

// Clocks of the timing generator first: nothing of OTG1 answers before.
constexpr RegValue pipe_regs[] = {
    {2, 0x1adf, 3}, {2, 0x1c05, 3},                                                 // ODM1 and OTG1 clocks
    {1, 0x85, 0x046cf710}, {1, 0x86, 0x2ab77490}, {1, 0x84, 0xd010},                // DP_DTO1: 74.25 MHz, two pixels a cycle, of 716.67 MHz
    {2, 0x1baa, 0x897}, {2, 0x1bac, 0x2c0000}, {2, 0x1bab, 0xc00840}, {2, 0x1bad, 0}, {2, 0x1baf, 0x464},
    {2, 0x1bb7, 0x50000}, {2, 0x1bb6, 0x290461}, {2, 0x1bb8, 0},
    {2, 0x52f, 0x04610002}, {2, 0x1bc1, 0x1200}, {2, 0x1c06, 0x2c}, {2, 0x1c07, 0xa40226}, {2, 0x1c08, 0xd1},
    {2, 0x1adc, 0}, {2, 0x1bae, 0x30000}, {2, 0x1c01, 0x20000}, {2, 0x1bd4, 0}, {2, 0x1c02, 0},
    {2, 0x18e6, 3}, {2, 0x189b, 0x60c900}, {2, 0x189c, 0}, {2, 0x189d, 0}, {2, 0x189e, 0}, {2, 0x189f, 1}, {2, 0x189a, 0x1000000}, {2, 0x1899, 0x11},
    {2, 0x18a3, 0}, {2, 0x18de, 0x10000000}, {2, 0x18df, 0},
    // The pattern generator of OPP1 makes the picture, so no memory is read yet. Its control value is the colour pattern of the replay table.
    {2, 0x18b0, 0x7800438}, {2, 0x18b4, 0}, {2, 0x18b3, 0}, {2, 0x18b2, 0}, {2, 0x18b1, 0}, {2, 0x18af, 0}, {2, 0x18ae, 0x661001},
    {2, 0x1adb, 0xfff10000}, {2, 0x1ae0, 0},
};
// DIG4 and DP4. Only with the symbol clock of PHY 4 on. DP_VID_M follows the link rate and is not here.
constexpr RegValue stream_regs[] = {
    {2, 0x248b, 0x111}, {2, 0x24b1, 0x40001000},                                    // from OTG1; hot plug pin 4, stream encoder 4
    {2, 0x2509, 0x41000000}, {2, 0x250a, 0x20000000}, {2, 0x250e, 0},               // 8 bits a colour, RGB
    {2, 0x254c, 0x8980465}, {2, 0x254d, 0xc00029}, {2, 0x254e, 0x2c0005}, {2, 0x254f, 0x7800438},
    {2, 0x2530, 0x20000000}, {2, 0x252b, 0}, {2, 0x2511, 0x8000}, {2, 0x2510, 0x500}, {2, 0x2513, 0x10102000},      // no audio
};
// stream_regs are those of DIG4 and hot plug pin 4 (DP-1). For another connector the registers move with rn_dig_off() (asic.h) and DIG_BE_CNTL names its
// pin and stream encoder. Linux wrote these values for DP-2 too: DIG0, pin 3, 0x30000100.
inline uint32_t stream_value(uint32_t dig, uint32_t pin, uint16_t dword, uint32_t value) { return dword == 0x24b1 ? pin << 28 | 1u << (8 + dig) : value; }
// HDMI on pipe 1 beside DisplayPort on pipe 0, the other way round (tests/fixtures of it are private; taken from a Linux run of 2026-12-26). The pipe and the
// plane are the ones above, but OTG1 takes its pixels from the PHY: no DP DTO, another control value and pixel rate divider. The stream encoder registers are
// those of rn_hdmi::kStreamEncoderRegs with the values Linux wrote for OTG1 (the clock pattern, which it left alone, as in kStreamEncoderValues).
constexpr uint32_t hdmi_otg1_rate = 0xc000, hdmi_otg1_cntl = 0x200, hdmi_rate_div = 6u << 3, hdmi_pll_resync = 0x103;
constexpr uint32_t hdmi_stream_values[] = {0x111, 0x1f, 0x10019, 0x31, 0x10, 0x200, 4};
inline uint32_t hdmi_pipe_value(uint16_t dword, uint8_t base, uint32_t value) {
    return base == 1 && dword == 0x84 ? hdmi_otg1_rate : base == 2 && dword == 0x1bc1 ? hdmi_otg1_cntl : value;
}
// HUBP1, DPP1 and MPCC1 on the linear image at image_offset. DET1 keeps the segments the firmware asked for it.
constexpr RegValue plane_regs[] = {
    {2, 0x6d5, 0x4000000}, {2, 0x6d4, 0x100}, {2, 0x704, 0x56}, {2, 0x6cd, 0x33d1b40}, {2, 0x6ce, 0x3d1b01}, {2, 0x71f, 0x290040},
    {2, 0x720, 0x1188}, {2, 0x721, 0x2e4bd}, {2, 0x722, 0x4a}, {2, 0x738, 0x2b18f}, {2, 0x726, 0x0}, {2, 0x72d, 0x200}, {2, 0x72e, 0x0},
    {2, 0x731, 0x80}, {2, 0x732, 0x0}, {2, 0x736, 0x286}, {2, 0x727, 0x0}, {2, 0x72f, 0x0}, {2, 0x730, 0x0}, {2, 0x733, 0x0}, {2, 0x734, 0x0},
    {2, 0x705, 0xb920000}, {2, 0x707, 0x8005400}, {2, 0x709, 0x8000000}, {2, 0x70b, 0x8000000}, {2, 0x72b, 0x0}, {2, 0x70f, 0x80000000},
    {2, 0x754, 0x1000004}, {2, 0x723, 0x11092492}, {2, 0x724, 0x80000}, {2, 0x725, 0x201}, {2, 0x72a, 0x0}, {2, 0x728, 0x0}, {2, 0x729, 0x0},
    {2, 0x72c, 0x0}, {2, 0x735, 0x140}, {2, 0x708, 0x2800}, {2, 0x70a, 0x0}, {2, 0x70c, 0x0}, {2, 0x70e, 0x0}, {2, 0x706, 0xe0007185},
    {2, 0xe3a, 0x8}, {2, 0xe3b, 0x24100101}, {2, 0xe49, 0x0}, {2, 0xe59, 0x0}, {2, 0xe8c, 0x0}, {3, 0x16, 0xf}, {3, 0x15, 0x1}, {3, 0x17, 0x1},
    {3, 0x1a, 0x1}, {3, 0x3dc, 0x101}, {3, 0x18, 0xffff0422}, {3, 0x1b, 0x1f000}, {3, 0x1c, 0x1f000}, {3, 0x1d, 0x1f000}, {3, 0x1f, 0x0},
    {3, 0x20, 0x0}, {3, 0x21, 0x0}, {2, 0xe77, 0x0}, {2, 0xe68, 0x0}, {2, 0xe7c, 0x0}, {2, 0xe7d, 0x4380780}, {2, 0xe7e, 0x4380780}, {2, 0xe66, 0x0},
    {2, 0xe7f, 0x0}, {2, 0xe80, 0x1f00}, {2, 0x6c6, 0x4380780}, {2, 0x6c5, 0x0}, {2, 0x6ca, 0x4380780}, {2, 0x6c9, 0x0}, {2, 0x6c8, 0x4380780},
    {2, 0x6c7, 0x0}, {2, 0x6cc, 0x4380780}, {2, 0x6cb, 0x0}, {2, 0xe99, 0x0}, {3, 0x151, 0x0}, {3, 0x22, 0x14}, {3, 0x3fe, 0x1}, {3, 0x3ff, 0x2000},
    {3, 0x400, 0x0}, {3, 0x401, 0x20000000}, {3, 0x402, 0x0}, {3, 0x403, 0x0}, {3, 0x404, 0x2000}, {2, 0x6c2, 0x41004}, {2, 0x6c3, 0x80},
    {2, 0x6e3, 0x77f}, {2, 0x748, 0xe40000}, {2, 0x6c1, 0x8}, {2, 0x6e5, 0x0}, {2, 0x6f7, 0x4100000}, {2, 0x6f6, 0x0}, {2, 0xef2, 0x1f000},
    {2, 0xe58, 0x0}, {2, 0xe8b, 0x100}, {2, 0xea8, 0x0}, {3, 0x523, 0x0}, {3, 0x4e3, 0x0}, {3, 0x1e, 0x0}, {3, 0x51a, 0x10}, {3, 0x106, 0x0},
    {2, 0x6d2, 0x2}, {2, 0x744, 0},
};
constexpr RegValue plane_off_regs[] = {{3, 0x3dc, 0x10f}, {3, 0x15, 0xf}, {3, 0x16, 0xf}, {3, 0x17, 0xf}, {3, 0x1a, 0xf}};

// 0x4fe to 0x521: what Linux had with two heads. Only ever raised over what runs, and put back when the second head is gone.
constexpr uint32_t two_head_first = 0x4fe, two_head_count = 36;
constexpr uint32_t two_head_watermarks[two_head_count] = {
    0x350, 0x418, 0x18f, 0xb9c, 0xa40, 0x5170, 0x832, 0xda, 0, 0x257, 0x31f, 0x18f, 0xaa3, 0x947, 0x5077, 0x739, 0x5d, 0,
    0x350, 0x418, 0x18f, 0xb9c, 0xa40, 0xd14, 0xd14, 0xef, 0, 0x350, 0x418, 0x18f, 0xb9c, 0xa40, 0x5170, 0x832, 0xda, 0,
};
constexpr uint32_t rate_div_mask = 7u << 3, rate_div_value = 2u << 3;               // OTG1 in OTG_PIXEL_RATE_DIV (base 1, 0x6f), shared with pipe 0
constexpr uint32_t dpp_dto1 = 1u << 4;                                              // DPPCLK1 in DPPCLK_DTO_CTRL (base 1, 0xb6), shared with pipe 0
constexpr uint32_t image_width = 1920, image_height = 1080;

inline bool mode_ok(const struct rn_mode &m) {
    return m.hactive == image_width && m.vactive == image_height && m.pclk_khz == 148500 && m.htotal == 2200 && m.vtotal == 1125;
}
// White border, red to the right, green downwards, blue squares: a wrong pitch, address or colour order shows at once.
inline uint32_t image_pixel(uint32_t x, uint32_t y) {
    if (x < 8 || y < 8 || x >= image_width - 8 || y >= image_height - 8) return 0x00ffffff;
    return (x * 255 / image_width) << 16 | (y * 255 / image_height) << 8 | (((x / 120 + y / 120) & 1) ? 0xc0 : 0);
}

enum Head2 : uint32_t { head2_off, head2_link, head2_pipe, head2_plane };           // how far the second head is up
enum Desktop : uint32_t { desktop_ok, desktop_no_plugin, desktop_busy, desktop_no_picture, desktop_gone, desktop_no_edid, desktop_no_mode };
// When the second desktop comes back by itself: DP-1's monitor was away and is here again, or HDMI was programmed anew. Stepped by the HPD poll, every 500 ms.
struct Auto {
    bool want, arrived;                                                             // the desktop is wanted; its monitor has come since boot, or root asked for it
    uint32_t away, ready, on, tries;                                                // polls without the monitor, ready to start and with the desktop on; starts since it last ran well
    bool soon;                                                                      // the driver took the picture down itself: no plug to wait for
};
constexpr uint32_t auto_away = 2, auto_wait = 6, auto_wait_soon = 2, auto_settled = 60, auto_tries = 3, auto_long = 20, primary_away = 4, early_wait = 120;
// clear: nothing else stands in the way. True: start it now.
inline bool auto_step(Auto &a, bool monitor, bool on, bool clear) {
    if (!monitor) {
        a.ready = a.on = 0;
        a.soon = false;
        if (a.away < auto_long && ++a.away == auto_away) a.arrived = true;
        if (a.away == auto_long) a.tries = 0;                                       // ten seconds: a cable, and not a monitor that lets go for a moment at each start
        return false;
    }
    a.away = 0;
    if (on) {
        a.ready = 0;
        if (a.on < auto_settled && ++a.on == auto_settled) a.tries = 0;
        return false;
    }
    a.on = 0;
    if (!a.want || !a.arrived || !clear || a.tries >= auto_tries) { a.ready = 0; return false; }
    if (++a.ready < (a.soon ? auto_wait_soon : auto_wait)) return false;
    a.ready = 0;
    a.soon = false;                                                                 // a second try waits the full time
    a.tries++;
    return true;
}

constexpr uint32_t pair_away = 4;                                                       // polls an HDMI monitor of a pair may be away: two seconds

// Each time a screen appears macOS sets every screen to the 60 Hz its monitor prefers, and to the saved rate 1.5 to 5.4 seconds later (2026-12-28): two changes of the rate for nothing.
// While DisplayPort is still the only screen after a plug it also asks for the rate saved for that arrangement: 144 Hz between two times 165.
// So a rate below the running one, asked for within a short time, is answered with yes and only kept. The saved rate then finds the picture as it is; if it does not come, the
// last one asked for is done late.
struct RateHold { bool open, boot; uint32_t until, hz; };                               // boot: the time runs from the first question; hz: what is kept, 0 for nothing
constexpr uint32_t hold_plug_ms = 8000, hold_boot_ms = 20000;
inline bool hold_running(const RateHold &h, uint32_t now) { return h.open && static_cast<int32_t>(h.until - now) > 0; }
inline void hold_open(RateHold &h, uint32_t now, uint32_t ms) {
    if (!hold_running(h, now) || h.until - now < ms) h.until = now + ms;
    h.open = true;
}
inline void hold_boot(RateHold &h) { h.boot = true; }
inline bool hold_ask(RateHold &h, uint32_t now, uint32_t running, uint32_t hz) {
    const bool down = hz < running;
    if (h.boot && down) hold_open(h, now, hold_boot_ms);
    h.boot = false;
    h.hz = down && hold_running(h, now) ? hz : 0;
    return h.hz != 0;
}
inline bool hold_over(const RateHold &h, uint32_t now) { return h.hz && !hold_running(h, now); }
inline uint32_t hold_take(RateHold &h, uint32_t now) {
    if (!hold_over(h, now)) return 0;
    const uint32_t hz = h.hz;
    h = {};
    return hz;
}

enum Picture : uint32_t {
    picture_ok, picture_no_link, picture_mode, picture_memory_clock, picture_not_admitted, picture_no_image, picture_no_timing, picture_no_video,
    picture_primary_changed, picture_primary_stopped, picture_underflow, picture_no_frames, picture_gone,
    picture_no_sync,                                                                // it runs, but the monitor reports no valid stream. Left on
    picture_smu_silent,                                                             // the SMU owes an answer already
    picture_rate                                                                    // the link that came up does not carry the rate, or a value for it is not known
};
} // namespace rn_dual
