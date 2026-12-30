// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// HDMI above 60 Hz with two HDMI monitors: which rates a monitor gets, from its EDID and the limits of the link, and what the second display pipe needs for them. No table of rates: the
// values Linux wrote on an RX 7800 XT at 1080p60, 120 and 144 over HDMI (2026-12-30) and at 144 and 165 over DisplayPort (2026-12-26) follow from the timing, and
// tests/host/hdmi_rates_test.cpp holds these formulas against all five. Only clocks between the slowest and the fastest of those captures are taken.
// Not here: another size than 1920x1080 beside a second screen, and clocks above 340 MHz, which need HDMI 2.0 scrambling or FRL.
#pragma once
#include "dual_rates.h"
#include "hdmi_mode.h"

namespace rn_dual {
constexpr uint32_t hdmi_khz_min = 148500, hdmi_rates_max = 5;

// The prefetch of the plane is 63 us long in every capture, counted in quarter lines.
inline uint32_t prefetch_quarters(const rn_mode &m) { return static_cast<uint32_t>(63000ull * 4 * m.pclk_khz / (m.htotal * 1000000ull)); }

// limit: the highest TMDS clock the monitor names in its EDID, 0 when it names none. A timing it describes itself in full is its own word; the numbered ones of CTA-861 are held to the limit.
inline bool hdmi_rate(const rn_mode &m, uint32_t limit) {
    if (mode_ok(m)) return true;
    if (m.hactive != image_width || m.vactive != image_height || !rn_hdmi::modeSupported(m) || m.pclk_khz < hdmi_khz_min) return false;
    if (limit && m.vic && m.pclk_khz > limit) return false;
    return m.vfp >= 2 && m.vtotal > m.vactive + 1u && vstartup(m) > static_cast<uint32_t>(m.vsync) + m.vbp && vstartup(m) * 4 >= prefetch_quarters(m) + 8;
}

struct HdmiRates {
    rn_mode mode[hdmi_rates_max];                                           // 60 Hz first, then upwards
    uint32_t count;
    const rn_mode *find(uint32_t hz) const {
        for (uint32_t i = 0; i < count; i++) if (mode[i].refresh_hz == hz) return &mode[i];
        return nullptr;
    }
};
// Without 1080p60 there is no second screen, so no rates either. More rates than fit: the slow ones go.
inline void hdmi_rates(const rn_edid_info &info, bool fast, HdmiRates &out) {
    out = {};
    for (unsigned i = 0; i < info.mode_count && !out.count; i++) if (mode_ok(info.modes[i])) out.mode[out.count++] = info.modes[i];
    if (!out.count || !fast) return;
    for (unsigned i = 0; i < info.mode_count; i++) {
        const rn_mode &m = info.modes[i];
        if (!hdmi_rate(m, info.max_tmds_mhz * 1000u) || out.find(m.refresh_hz)) continue;
        if (out.count == hdmi_rates_max) {
            if (m.refresh_hz < out.mode[1].refresh_hz) continue;
            for (uint32_t k = 1; k + 1 < out.count; k++) out.mode[k] = out.mode[k + 1];
            out.count--;
        }
        uint32_t at = out.count++;
        for (; at > 1 && out.mode[at - 1].refresh_hz > m.refresh_hz; at--) out.mode[at] = out.mode[at - 1];
        out.mode[at] = m;
    }
}

// The values of from_capture (dual_modes.h) for an HDMI timing, in the form of a capture. Where Linux's value depends on clocks it chose for itself, this one is on the safe side of it.
struct HdmiValues { RegValue regs[10 + two_head_count]; Capture capture; };
inline bool hdmi_values(const rn_mode &m, HdmiValues &out) {
    if (mode_ok(m) || !hdmi_rate(m, 0)) return false;
    const uint32_t p = m.pclk_khz, lines4 = prefetch_quarters(m), active = static_cast<uint32_t>(m.hactive * 50000ull / p);
    // Up to 297 MHz Linux fetched the first lines 8/7 as fast as they are shown and delivered them at twice the pixel clock and 1%, from 321.79 MHz on at the plain rate.
    const bool quick = p < 321790;
    const uint32_t first = quick ? static_cast<uint32_t>(m.hactive * 50000000ull / (2020ull * p)) : active;
    // VREADY and the width of VUPDATE stand for times that get shorter as Linux raises its clocks with the load: a straight line that is never below what it wrote.
    const uint32_t ready = 157 + p / 2801, width = 128 + p / 4013;
    // The earliest deadline in the blank: the start-up line, less the prefetch and one line (Linux: about half a line). Earlier is more urgent.
    const uint32_t ttu = static_cast<uint32_t>((vstartup(m) * 4ull - lines4 - 4) * m.htotal * 50000 / (4ull * p));
    uint32_t after = 0, n = 0;
    after_scaler(m, &after);                                                // to one cycle of 20 ns
    const auto put = [&](uint32_t dword, uint32_t v) { out.regs[n++] = {2, static_cast<uint16_t>(dword), v}; };
    put(0x1bae, (m.htotal | (m.hsync + m.hbp) | (m.htotal - m.hfp)) & 3u ? 0x10000 : 0x30000);
    put(0x1c08, ready);
    put(0x1c07, width << 16 | vupdate_offset(m));
    put(0x706, 0xe0000000u | ttu);
    put(0x707, 0x8000000u | (active / 30) << 10);                          // 30 requests of 256 bytes a line
    put(0x708, (first / 30) << 10);
    put(0x722, after);
    put(0x723, lines4 << 24 | (quick ? 0x92492u : 0x80000u));
    put(0x725, 0x201);
    put(0x735, first);
    // Watermarks: those of two heads at 60 Hz, the largest of all captures. The four bandwidth fractions grow with the rate: the largest seen.
    for (uint32_t i = 0; i < two_head_count; i++) put(two_head_first + i, i == 7 || i == 25 || i == 34 ? 0xf5u : i == 16 ? 0x6au : two_head_watermarks[i]);
    out.capture = {p, m.htotal, m.vtotal, out.regs, n};
    return !each_missing(m, &out.capture, [](const Range &, uint16_t) {}) && plausible(m, &out.capture);
}

// The mode list of a framebuffer on HDMI: 60 Hz first. tag | the rate in Hz is what RedNaviFB asks for.
struct ListMode { uint32_t w, h, refresh, index; };
constexpr uint32_t hdmi_list_max = hdmi_rates_max, first_tag = 0x1000;
inline uint32_t hdmi_list(const HdmiRates &r, uint32_t tag, ListMode *out) {
    for (uint32_t i = 0; i < r.count; i++) {
        const uint32_t hz = i ? static_cast<uint32_t>(r.mode[i].refresh_hz) : 60;
        out[i] = {image_width, image_height, hz, tag | hz};
    }
    return r.count;
}
} // namespace rn_dual
