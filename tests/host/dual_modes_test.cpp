// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// RedNavi/dual_modes.h against what Linux wrote for the second pipe at 60 Hz and its single-screen records of other modes. Run from the repository.
#include "dual_rates.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>
using namespace rn_dual;

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static void same(const char *what, uint32_t dword, uint32_t got, uint32_t want) {
    if (got != want) { printf("FAIL %s 0x%x: 0x%x, Linux 0x%x\n", what, dword, got, want); failures++; }
}
using Regs = std::map<std::pair<unsigned, unsigned>, uint32_t>;

static Regs fixture() {                         // base, dword, value, name
    Regs r; std::ifstream f("tests/fixtures/pipe1_747e.tsv"); std::string line;
    while (std::getline(f, line)) {
        unsigned b, d, v;
        if (line[0] != '#' && sscanf(line.c_str(), "%u %x %x", &b, &d, &v) == 3) r[{b, d}] = v;
    }
    CHECK(r.size() > 180);
    return r;
}
static std::map<std::string, uint32_t> record(const char *name) {                                    // name, base, dword, value
    std::map<std::string, uint32_t> r; std::ifstream f(std::string("docs/logs/linux-reference/modes/pipe_") + name + ".txt"); std::string line;
    while (std::getline(f, line)) {
        char n[96]; unsigned b, d, v;
        if (sscanf(line.c_str(), "%95s %u %x %x", n, &b, &d, &v) == 4) r[n] = v;
    }
    CHECK(r.size() > 100);
    return r;
}
static bool listed(uint8_t base, uint16_t dword) {
    for (const Range &r : from_capture) if (r.base == base && dword >= r.first && dword <= r.last) return true;
    return false;
}

static void at60(const Regs &linux_) {
    // Registers whose last value in the trace is a later state: enables, locks and the pattern generator, which the driver writes in its own order.
    const std::map<unsigned, uint32_t> state = {{0x52f, 1u << 31}, {0x1bc1, 0x10001}, {0x18ae, 0x661001}, {0x252b, 0x1111}};
    uint32_t v = 0;
    unsigned formulas = 0;
    for (const auto &[at, want] : linux_) {
        const uint8_t base = static_cast<uint8_t>(at.first); const uint16_t dword = static_cast<uint16_t>(at.second);
        const Source s = value(mode_60, nullptr, base, dword, 6, &v);                               // that capture ran at 1.62 Gbit/s
        formulas += s == from_formula;
        if (s == from_none) continue;                                                              // the driver writes it itself, or not at all
        const auto bits = state.find(base == 2 ? dword : 0);
        const uint32_t ignore = bits == state.end() ? 0 : bits->second;
        same("60 Hz", dword, v & ~ignore, want & ~ignore);
    }
    CHECK(formulas == 23);
    // All of the driver's values, and no formula that disagrees with them.
    auto table = [&](const RegValue *r, size_t n) { for (size_t i = 0; i < n; i++) {
        CHECK(value(mode_60, nullptr, r[i].base, r[i].dword, hbr2, &v) != from_none); same("dual_pipe.h", r[i].dword, v, r[i].value); } };
    table(pipe_regs, sizeof pipe_regs / sizeof *pipe_regs);
    table(stream_regs, sizeof stream_regs / sizeof *stream_regs);
    table(plane_regs, sizeof plane_regs / sizeof *plane_regs);
    same("VUPDATE offset", 0x1c07, vupdate_offset(mode_60), linux_.at({2, 0x1c07}) & 0xffff);
    std::ifstream marks("tests/fixtures/watermarks_747e.tsv"); std::string line; unsigned n = 0;
    while (std::getline(marks, line)) {
        unsigned d, one, two; char name[64];
        if (sscanf(line.c_str(), "%x %63s %x %x", &d, name, &one, &two) != 4) continue;
        CHECK(value(mode_60, nullptr, 2, static_cast<uint16_t>(d), hbr2, &v) == from_60); same(name, d, v, two); n++;
    }
    CHECK(n == two_head_count);
    // The strict trace of the same capture: its last writes.
    std::ifstream trace("tests/fixtures/dual_747e_phy4.tsv"); std::map<std::string, uint32_t> last;
    while (std::getline(trace, line)) {
        std::istringstream s(line); std::vector<std::string> f; std::string x;
        while (std::getline(s, x, '\t')) f.push_back(x);
        if (f.size() == 7 && f[4] == "write" && f[2] == "add") last[f[5]] = static_cast<uint32_t>(strtoul(f[6].c_str(), nullptr, 16));
    }
    const struct { const char *name; uint8_t base; uint16_t dword; } both[] = {{"DP_DTO1_PHASE", 1, 0x85}, {"DP_DTO1_MODULO", 1, 0x86},
        {"OTG1_OTG_H_TOTAL", 2, 0x1baa}, {"OTG1_OTG_V_TOTAL", 2, 0x1baf}, {"DP4_DP_MSA_TIMING_PARAM1", 2, 0x254c}, {"DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A", 2, 0x4fe}};
    for (const auto &b : both) { CHECK(last.count(b.name)); value(mode_60, nullptr, b.base, b.dword, 6, &v); same(b.name, b.dword, v, last[b.name]); }
}

// One screen on pipe 0 and DP4: the same formulas under pipe 0's names.
static void single(const char *name, const rn_mode &m) {
    const auto r = record(name);
    const struct { const char *name; uint16_t dword; } names[] = {
        {"OTG0_OTG_H_TOTAL", 0x1baa}, {"OTG0_OTG_H_BLANK_START_END", 0x1bab}, {"OTG0_OTG_H_SYNC_A", 0x1bac}, {"OTG0_OTG_H_SYNC_A_CNTL", 0x1bad},
        {"OTG0_OTG_V_TOTAL", 0x1baf}, {"OTG0_OTG_V_BLANK_START_END", 0x1bb6}, {"OTG0_OTG_V_SYNC_A", 0x1bb7}, {"OTG0_OTG_V_SYNC_A_CNTL", 0x1bb8},
        {"OTG0_OTG_VSTARTUP_PARAM", 0x1c06}, {"DP4_DP_MSA_TIMING_PARAM1", 0x254c}, {"DP4_DP_MSA_TIMING_PARAM2", 0x254d}, {"DP4_DP_MSA_TIMING_PARAM3", 0x254e},
        {"DP4_DP_MSA_TIMING_PARAM4", 0x254f}, {"HUBPREQ0_DCN_TTU_QOS_WM", 0x705}, {"HUBPREQ0_BLANK_OFFSET_0", 0x71f}, {"HUBPREQ0_BLANK_OFFSET_1", 0x720},
        {"HUBPREQ0_DST_DIMENSIONS", 0x721}, {"HUBPREQ0_DST_AFTER_SCALER", 0x722}, {"HUBPREQ0_PER_LINE_DELIVERY", 0x736}, {"HUBPREQ0_REF_FREQ_TO_PIX_FREQ", 0x738}};
    uint32_t v = 0;
    for (const auto &n : names) { CHECK(r.count(n.name)); CHECK(formula(m, 2, n.dword, hbr2, &v)); same(n.name, n.dword, v, r.at(n.name)); }
    CHECK(formula(m, 1, 0x85, hbr2, &v)); same(name, 0x85, v, r.at("DP_DTO0_PHASE"));
    CHECK(formula(m, 2, 0x52f, hbr2, &v)); same(name, 0x52f, v, r.at("VTG0_CONTROL") & 0x7fffffff);
    same(name, 0x1c07, vupdate_offset(m), r.at("OTG0_OTG_VUPDATE_PARAM") & 0xffff);
    // Read back, M is what the hardware measures, not what was written: near is all it can be.
    const uint32_t mv = r.at("DP4_DP_VID_M");
    if (m.pclk_khz == 325070) CHECK(dp_m(m, hbr2) <= mv && (mv - dp_m(m, hbr2)) * 1000 < mv * 3);
}

static void at144(const Regs &linux_) {
    uint32_t v = 0;
    const struct { uint8_t base; uint16_t dword; uint32_t value; } want[] = {      // by hand from the timing; DTO, M and VTG as in the plan
        {1, 0x85, 0x09b4aa38}, {2, 0x2512, 0x4d32}, {2, 0x1c06, 19}, {2, 0x52f, 0x04490001}, {2, 0x1baa, 0x807}, {2, 0x1baf, 0x44b}, {2, 0x1bab, 0x7007f0},
        {2, 0x1bb6, 0x110449}, {2, 0x254c, 0x808044c}, {2, 0x254d, 0x700011}, {2, 0x254e, 0x200005}, {2, 0x705, 0x4ee0000}, {2, 0x720, 0x1128}, {2, 0x722, 33}};
    for (const auto &w : want) { CHECK(value(mode_144, nullptr, w.base, w.dword, hbr2, &v) == from_formula); same("144 Hz", w.dword, v, w.value); }
    CHECK(vupdate_offset(mode_144) == 514);
    // Display clock: Linux's divider for its own 144 Hz, the plan's for this monitor and for 165 Hz (the clock is all it takes), and never lowered.
    rn_mode l = mode_144; l.pclk_khz = 325070;
    CHECK(dispclk(l, 0x68000000) >> 24 == 0x34 && dispclk(mode_144, 0x68000000) >> 24 == 0x33);
    CHECK(rn_dispclk_khz(dispclk(mode_144, 0x68000000)) >= mode_144.pclk_khz && dispclk(mode_60, 0x337f3333) == 0x337f3333);
    l.pclk_khz = 380960; CHECK(dispclk(l, 0x68000000) >> 24 == 0x2c && dp_m(l, hbr2) == 0x5a4d);
    CHECK(!after_scaler(l, &v));                                                                   // 28 or 29: ask the capture

    // Refused, with each hole named. Then with a full set, and with each single value taken out again.
    std::vector<RegValue> regs;
    const uint32_t holes = each_missing(mode_144, nullptr, [&](const Range &r, uint16_t d) {
        if (d == r.first) printf("  144 Hz needs %u:0x%x to 0x%x  %s\n", r.base, r.first, r.last, r.why);
        uint32_t x = 0; at_60(r.base, d, &x); regs.push_back({r.base, d, x});
    });
    CHECK(holes == 9 + two_head_count && mode_ready(mode_144, nullptr, hbr2, 4) == not_captured);
    Capture c {mode_144.pclk_khz, mode_144.htotal, mode_144.vtotal, regs.data(), static_cast<uint32_t>(regs.size())};
    auto set = [&](uint16_t d, uint32_t x) { for (RegValue &r : regs) if (r.base == 2 && r.dword == d) r.value = x; };
    CHECK(mode_ready(mode_144, &c, hbr2, 4) == not_plausible);                                     // 60 Hz's values in 144 Hz's row
    set(0x706, 0xe0000000 | 5000); set(0x723, 0x28000000); set(0x1c07, 0xa40000 | 514);            // made up, to pass: not values for a card
    CHECK(mode_ready(mode_144, &c, hbr2, 4) == ready);
    set(0x706, 0xe0007185); CHECK(mode_ready(mode_144, &c, hbr2, 4) == not_plausible); set(0x706, 0xe0000000 | 5000);      // 581 us in a blank of 126
    set(0x723, 0x11092492); CHECK(mode_ready(mode_144, &c, hbr2, 4) == not_plausible); set(0x723, 0x28000000);             // 60 Hz's prefetch
    set(0x1c07, 0xa40226); CHECK(mode_ready(mode_144, &c, hbr2, 4) == not_plausible); set(0x1c07, 0xa40000 | 514);
    for (RegValue &r : regs) { const uint8_t b = r.base; r.base = 9; CHECK(mode_ready(mode_144, &c, hbr2, 4) == not_captured); r.base = b; }
    c.pclk_khz = 380960; CHECK(mode_ready(mode_144, &c, hbr2, 4) == not_this_mode); c.pclk_khz = mode_144.pclk_khz;        // rows swapped

    CHECK(mode_ready(mode_60, nullptr, hbr2, 4) == ready);
    rn_mode bad = mode_144; bad.vbp++; CHECK(mode_ready(bad, &c, hbr2, 4) == not_timing);
    bad = mode_60; bad.hfp += 8; bad.hbp -= 8; CHECK(mode_ready(bad, nullptr, hbr2, 4) == not_captured);                   // the same totals only
    CHECK(mode_ready(mode_144, &c, 0x0a, 2) == not_link);
    // Whatever differs between the records of 60 and 144 Hz, and is neither a formula nor listed, would be written with 60 Hz's value.
    const auto a = record("1080p60"), b = record("1080p144");
    const struct { const char *prefix; uint32_t first, last, delta; } blocks[] = {{"HUBP0_", 0x5e5, 0x5f9, 0xdc}, {"HUBPREQ0_", 0x607, 0x668, 0xdc}, {"OTG0_", 0x1b2a, 0x1b88, 0x80}};
    std::ifstream f("docs/logs/linux-reference/modes/pipe_1080p60.txt"); std::string line; unsigned differ = 0;
    while (std::getline(f, line)) {
        char n[96]; unsigned base, d, x;
        if (sscanf(line.c_str(), "%95s %u %x %x", n, &base, &d, &x) != 4 || base != 2 || !b.count(n) || a.at(n) == b.at(n)) continue;
        for (const auto &k : blocks) if (!strncmp(n, k.prefix, strlen(k.prefix)) && d >= k.first && d <= k.last) {
            const uint16_t mine = static_cast<uint16_t>(d + k.delta);
            if (!at_60(2, mine, &v) || mine == 0x6e3 || mine == 0x6f7) continue;                   // not written by the driver; pitch and flip of that desktop
            // Tiled and compressed there, linear here: only these two depend on it, and are 0 in the second pipe's capture.
            if ((mine == 0x732 || mine == 0x728) && linux_.at({2, mine}) == 0) continue;
            if (!formula(mode_144, 2, mine, hbr2, &v) && !listed(2, mine)) { printf("FAIL %s (0x%x) differs and is not covered\n", n, mine); failures++; }
            differ++;
        }
        if (d >= two_head_first && d < two_head_first + two_head_count) { CHECK(listed(2, static_cast<uint16_t>(d))); differ++; }
    }
    CHECK(differ >= 30);
}

// The driver's values for a rate against everything Linux wrote for it.
static void captured(const rn_mode &m, const char *file, uint32_t linux_rate) {
    const Rate *r = rate(m.refresh_hz);
    CHECK(r && same_timing(r->mode, m) && mode_ready(m, &r->capture, hbr2, 4) == ready && !each_missing(m, &r->capture, [](const Range &, uint16_t) {}));
    CHECK(mode_ready(m, &r->capture, hbr2, 1) == not_link);
    // States that the driver sets in its own order, the dither of a connector property, and pipe 0's own bits of the pixel rate control.
    const std::map<std::pair<unsigned, unsigned>, uint32_t> state = {{{2, 0x52f}, 1u << 31}, {{2, 0x1bc1}, 0x10001}, {{2, 0x18ae}, 0x661001}, {{2, 0x252b}, 0x1111}, {{2, 0x189b}, 0x600000}, {{1, 0x84}, 0xffff0080}};
    std::ifstream f(file); std::string line; unsigned same_ = 0, marks = 0;
    while (std::getline(f, line)) {
        unsigned b, d, want; uint32_t v = 0;
        if (line[0] == '#' || sscanf(line.c_str(), "%u %x %x", &b, &d, &want) != 3) continue;
        const Source s = value(m, &r->capture, static_cast<uint8_t>(b), static_cast<uint16_t>(d), linux_rate, &v);
        if (s == from_none) continue;
        const auto bits = state.find({b, d}); const uint32_t ignore = bits == state.end() ? 0 : bits->second;
        same(file, d, v & ~ignore, want & ~ignore); same_++; marks += b == 2 && d >= two_head_first && d < two_head_first + two_head_count;
    }
    CHECK(same_ > 180 && marks == two_head_count);
    printf("  %u Hz: %u values as in Linux\n", m.refresh_hz, same_);
}

static void buffer(const Regs &linux_) {
    const uint32_t field = linux_.at({2, 0x6cd}) & 7;                                              // swath height: 0 is one line
    CHECK(field == 0);
    const uint32_t swath = 1u << field;                                                            // three segments: the driver leaves the firmware's split
    auto us = [](uint32_t cycles) { return cycles / 50; };
    const uint32_t urgent = us(two_head_watermarks[0]), refresh = us(two_head_watermarks[3]), fabric = urgent + us(two_head_watermarks[6]),
                   memory = urgent + us(two_head_watermarks[5]);
    const uint32_t t60 = buffer_ns(mode_60, 3, swath) / 1000, t144 = buffer_ns(mode_144, 3, swath) / 1000;
    CHECK(t60 == 348 && t144 == 148);
    CHECK(t144 > fabric && t144 > refresh && t144 > urgent && t144 < memory && t60 < memory);      // so the memory clock stays held
    CHECK(buffer_ns(mode_144, 9, swath) / 1000 > memory);
    CHECK(buffer_ns(mode_144, 3, 16) / 1000 == 44);                                                // the old 16-line reading, which said 60 Hz only
    printf("  DP-1 at 144 Hz from 3 segments: %u us; urgent %u, self refresh %u, fabric %u, memory %u\n", t144, urgent, refresh, fabric, memory);
}

int main() {
    const Regs linux_ = fixture();
    at60(linux_);
    single("720p60", {74250, 1280, 110, 40, 220, 1650, 720, 5, 5, 20, 750, 1, 1, 0, 4, 60});
    single("1080p60", mode_60);
    single("1080p144", {325070, 1920, 24, 32, 58, 2034, 1080, 3, 5, 22, 1110, 1, 1, 0, 0, 144});
    at144(linux_);
    captured(mode_144, "tests/fixtures/pipe1_747e_144.tsv", 0x0a);
    captured(mode_165, "tests/fixtures/pipe1_747e_165.tsv", hbr2);
    CHECK(!rate(0) && !rate(60) && !rate(120) && !rate(143) && !memcmp(rn_base_mode(), &mode_60, sizeof mode_60));
    // At 165 Hz too the three segments outlast the self refresh and fabric waits; the memory clock stays held.
    uint32_t wait = 0; value(mode_165, &rate(165)->capture, 2, 0x501, hbr2, &wait);
    CHECK(buffer_ns(mode_165, 3, 1) > wait * 20 && buffer_ns(mode_165, 3, 1) < two_head_watermarks[5] * 20);
    buffer(linux_);
    printf(failures ? "dual_modes: %d failures\n" : "dual_modes: ok\n", failures);
    return failures != 0;
}
