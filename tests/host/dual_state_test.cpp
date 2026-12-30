// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
#include "rn_dual_state.h"
#include "dual_read.h"
#include <cassert>
#include <fstream>
#include <iterator>
#include <string>
int main() {
    using namespace rn_dual;
    // Losing HDMI while the second screen has DP-1: the primary must not see DP-1 as a place to go.
    const uint32_t a4 = 1u << 0, a3 = 1u << 2, p2 = 1u << 3, p1 = 1u << 4;
    State s;
    assert(primary_levels(s, p1) == p1 && primary_levels(s, 0x1f) == 0x1f);      // one screen: moving to DP-1 stays allowed
    s.second = dp1;
    assert(primary_levels(s, a4 | p1) == a4 && primary_levels(s, p1) == 0);
    assert(primary_levels(s, p1 | p2 | a3) == (p2 | a3));                       // free connectors stay available
    for (uint32_t c = 0; c < connector_count; ++c) { s.second = c; assert(primary_levels(s, 0x1f) == (0x1fu & ~(1u << hpd_pin[c]))); }
    s.second = no_connector; assert(primary_levels(s, p1) == p1);

    // The one-time read: every register once, traced before it is read, and nothing after the first dead answer.
    for (uint32_t dead = 0; dead <= read_count; ++dead) {
        uint32_t out[read_count] = {}, traced = 0, reads = 0;
        const uint32_t n = read_once(out, [&](const ReadReg &r) { assert(r.dword == read_regs[traced].dword); ++traced; },
            [&](uint32_t dword) { assert(traced == reads + 1 && dword == read_regs[reads].dword); return reads++ == dead ? 0xffffffffu : dword; });
        assert(n == dead && traced == reads && reads == (dead < read_count ? dead + 1 : read_count));
        for (uint32_t i = 0; i < n; ++i) assert(out[i] == read_regs[i].dword);
    }

    // The second head runs on what the firmware left, judged on the readback of 2026-12-25.
    {
        std::ifstream saved("tests/fixtures/dual_read_747e_hdmi.txt");
        const std::string text((std::istreambuf_iterator<char>(saved)), {});
        uint32_t real[read_count];
        for (uint32_t i = 0; i < read_count; ++i) {
            const std::string key = std::string("\"") + read_regs[i].name + "\"=";
            assert(text.find(key) != std::string::npos);
            real[i] = static_cast<uint32_t>(std::stoul(text.substr(text.find(key) + key.size())));
        }
        assert(real[1] == 0x303 && admit_second(real) == admit_ok);
        const auto with = [&real](uint32_t index, uint32_t value) {
            uint32_t r[read_count];
            for (uint32_t i = 0; i < read_count; ++i) r[i] = i == index ? value : real[i];
            return admit_second(r);
        };
        for (uint32_t i = 0; i < read_count; ++i) assert(with(i, 0xffffffffu) == admit_dead_read);
        for (uint32_t v : {0u, 0x80000000u, 0xc0000000u, 0x50000000u}) assert(with(5, v) == admit_hubp0_not_on && with(6, v) == admit_hubp1_not_on);
        assert(with(1, 0) == admit_primary_unsettled && with(1, 0x309) == admit_primary_unsettled);
        assert(with(0, 0x80040202) == admit_compbuf_unsettled && with(0, 0x40203) == admit_compbuf_unsettled);
        assert(with(2, 0) == admit_det1_too_small && with(2, 2) == admit_det1_too_small && with(1, 0x404) == admit_det1_too_small);
        assert(with(2, 0x303) == admit_ok && with(2, 0x203) == admit_det1_unsettled);
        assert(with(3, 9) == admit_ok && with(3, 10) == admit_no_room);     // 20 and 21 if the idle request takes effect
        assert(with(4, 0x0900) == admit_ok && with(4, 0x0a00) == admit_no_room);
    }

    // Which DisplayPort connector goes with HDMI: every input.
    for (uint32_t levels = 0; levels < 32; levels++) for (int bits = 0; bits < 16; bits++) {
        const bool now = bits & 1, held = bits & 2, first = bits & 4, firstIsDp2 = bits & 8, one = levels & 0x10, two = levels & 0x08;
        assert(rn_dual::second_is_dp2(now, held, first, firstIsDp2, levels) == (held ? now : first ? firstIsDp2 : one ? false : two ? true : now));
    }

    // The driver's decision itself needs the kernel. Check that it filters the levels before it reads them.
    std::ifstream file("RedNavi/kern_probe.cpp");
    const std::string source((std::istreambuf_iterator<char>(file)), {});
    const size_t start = source.find("void RedNaviProbe::hdmiHotplug(uint32_t levels) {");
    assert(start != std::string::npos);
    const size_t filter = source.find("levels = rn_dual::primary_levels(dual, levels);", start);
    assert(filter != std::string::npos && filter < source.find("levels &", start));
}
