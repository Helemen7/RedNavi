// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// RedNavi/hdmi_rates.h against every value Linux wrote for a second pipe above 60 Hz, over HDMI and DisplayPort, and over the whole range it accepts. Run from the repository.
#undef NDEBUG
#include "hdmi_rates.h"
#include <cassert>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>
using namespace rn_dual;

static std::map<uint32_t, uint32_t> load(const char *name) {
    std::map<uint32_t, uint32_t> r; std::ifstream f(std::string("tests/fixtures/") + name); std::string line;
    while (std::getline(f, line)) { unsigned b, d, v; if (line[0] != '#' && sscanf(line.c_str(), "%u %x %x", &b, &d, &v) == 3 && b == 2) r[d] = v; }
    assert(r.size() > 100);
    return r;
}
static uint32_t get(const rn_mode &m, const HdmiValues &h, uint16_t d) { uint32_t v = 0; assert(value(m, &h.capture, 2, d, hbr2, &v) != from_none); return v; }
constexpr rn_mode h120 = {297000, 1920, 88, 44, 148, 2200, 1080, 4, 5, 36, 1125, 1, 1, 0, 63, 120}, h144 = {321790, 1920, 44, 32, 30, 2026, 1080, 3, 5, 15, 1103, 1, 1, 0, 0, 144},
    h50 = {148500, 1920, 528, 44, 148, 2640, 1080, 4, 5, 36, 1125, 1, 1, 0, 31, 50};

int main() {
    const struct { rn_mode m; const char *file; } seen[] = {{h120, "pipe1_747e_hdmi120.tsv"}, {h144, "pipe1_747e_hdmi144.tsv"}, {mode_144, "pipe1_747e_144.tsv"}, {mode_165, "pipe1_747e_165.tsv"}};
    for (const auto &c : seen) {
        rn_mode m = c.m; const auto linux_ = load(c.file); HdmiValues h;
        if (m.pclk_khz > rn_hdmi::kMaxTmdsKhz) { assert(!hdmi_values(m, h) && !hdmi_rate(m, 0)); continue; }
        assert(hdmi_values(m, h) && h.capture.count == 46);
        // As Linux, bit for bit: what the plane and the timing generator run on.
        for (uint16_t d : {0x1baa, 0x1bab, 0x1bac, 0x1bad, 0x1baf, 0x1bb6, 0x1bb7, 0x1bb8, 0x1bae, 0x1c06, 0x705, 0x707, 0x708, 0x71f, 0x720, 0x721, 0x723, 0x725, 0x735, 0x736, 0x738})
            if (get(m, h, d) != linux_.at(d)) { printf("FAIL %s 0x%x: 0x%x, Linux 0x%x\n", c.file, d, get(m, h, d), linux_.at(d)); return 1; }
        // On the safe side of Linux, and near it.
        const uint32_t ttu = get(m, h, 0x706), was = linux_.at(0x706), line = m.htotal * 50000u / m.pclk_khz;
        assert(ttu >> 24 == was >> 24 && ttu <= was && was - ttu < line);
        assert(get(m, h, 0x1c08) >= linux_.at(0x1c08) && get(m, h, 0x1c08) < linux_.at(0x1c08) + 20);
        assert((get(m, h, 0x1c07) & 0xffff) == (linux_.at(0x1c07) & 0xffff) && get(m, h, 0x1c07) >= linux_.at(0x1c07) && (get(m, h, 0x1c07) >> 16) < (linux_.at(0x1c07) >> 16) + 20);
        assert(get(m, h, 0x722) - linux_.at(0x722) <= 1);
        for (uint32_t d = two_head_first; d < two_head_first + two_head_count; d++) assert(get(m, h, static_cast<uint16_t>(d)) >= linux_.at(d));
    }
    {   // Every clock in the range, with the timings of 120 and 144 Hz and short and long blanks: no value may overflow its field or point outside the frame.
        uint32_t taken = 0;
        for (uint32_t p = 148500; p <= 340000; p += 10) for (rn_mode m : {h120, h144, h50}) for (uint16_t vbp : {uint16_t(8), m.vbp, uint16_t(200)}) {
            m.pclk_khz = p; m.vtotal = static_cast<uint16_t>(m.vtotal - m.vbp + vbp); m.vbp = vbp;
            HdmiValues h; if (!hdmi_values(m, h)) { assert(mode_ok(m) || vstartup(m) * 4 < prefetch_quarters(m) + 8); continue; }
            taken++;
            const uint32_t q = get(m, h, 0x723) >> 24, ttu = get(m, h, 0x706) & 0xffffff;
            assert(q >= 11 && q <= 60 && q * m.htotal / 4 <= 63u * p / 1000 && (q + 1) * m.htotal / 4 >= 62u * p / 1000);
            assert(ttu && static_cast<uint64_t>(ttu) * p < static_cast<uint64_t>(vstartup(m)) * m.htotal * 50000 && ttu < 1u << 24);
            assert(get(m, h, 0x1c08) + (get(m, h, 0x1c07) >> 16) + (get(m, h, 0x1c07) & 0xffff) < m.htotal && get(m, h, 0x735) <= get(m, h, 0x736) && get(m, h, 0x708) >= 4u << 10);
        }
        assert(taken > 100000);
    }
    // The limits of the link and of the monitor.
    rn_mode over = h144; over.pclk_khz = 340010; assert(!hdmi_rate(over, 0)); over.pclk_khz = 340000; assert(hdmi_rate(over, 0));
    assert(hdmi_rate(h120, 0) && hdmi_rate(h120, 300000) && !hdmi_rate(h120, 225000) && hdmi_rate(h144, 225000) && hdmi_rate(mode_60, 100000));
    rn_mode odd = h120; odd.hactive = 1280; assert(!hdmi_rate(odd, 0)); odd = h120; odd.htotal++; assert(!hdmi_rate(odd, 0)); odd = mode_60; odd.pclk_khz = 138500; assert(!hdmi_rate(odd, 0));
    {   // The lists: from the monitor alone, 60 Hz first, no more than fit.
        static rn_edid_info info {}; HdmiRates r; ListMode l[48];
        const auto with = [&](std::initializer_list<rn_mode> ms) { info.mode_count = 0; for (const rn_mode &m : ms) info.modes[info.mode_count++] = m; hdmi_rates(info, true, r); };
        rn_mode small = mode_60; small.hactive = 1280;
        with({h144, small, h50, mode_60, h120}); assert(r.count == 4 && r.mode[0].refresh_hz == 60 && r.mode[1].refresh_hz == 50 && r.mode[2].refresh_hz == 120 && r.mode[3].refresh_hz == 144 && r.find(144)->htotal == 2026 && !r.find(165));
        uint32_t n = hdmi_list(r, first_tag, l); assert(n == 4 && l[0].w == 1920 && l[0].h == 1080 && l[0].refresh == 60 && l[0].index == (0x1000 | 60) && l[3].refresh == 144 && l[3].index == (0x1000 | 144));
        n = hdmi_list(r, 0, l); assert(n == 4 && l[3].index == 144);
        info.max_tmds_mhz = 225; with({mode_60, h120}); assert(r.count == 1 && hdmi_list(r, 0, l) == 1); info.max_tmds_mhz = 0;
        with({h144, h120}); assert(!r.count && !hdmi_list(r, 0, l));
        info.mode_count = 0; info.modes[info.mode_count++] = mode_60;
        for (uint16_t hz : {100, 75, 120, 90, 110, 85, 130}) { rn_mode m = h120; m.refresh_hz = hz; m.vic = 0; m.pclk_khz = hz * 2475u; info.modes[info.mode_count++] = m; }
        hdmi_rates(info, true, r); assert(r.count == hdmi_rates_max && r.mode[0].refresh_hz == 60 && r.mode[1].refresh_hz == 100 && r.mode[4].refresh_hz == 130 && hdmi_list(r, 0, l) == hdmi_list_max);
        hdmi_rates(info, false, r); assert(r.count == 1);
    }
    puts("hdmi rates: all five Linux captures, the whole clock range and the lists ok");
}
