// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// The kext's own DisplayPort training code (cut out by dual_train_extract.py) against a simulated card with HDMI on PHY 3 running.
// The card stops the test on a DIG4 or DP4 access while the symbol clock of PHY 4 is off, which hung the real machine, and on any
// write outside the DisplayPort side.
#include <algorithm>
#include <rn/wait.h>
#include "asic.h"
#include "hdmi_rates.h"
#include "rn_dsc.h"
#include "rn_stage.h"
#include "dual_read.h"
#include "dual_train.h"
#include "edid.h"
#include "hdmi_mode.h"
#include "rn_dual_state.h"
#include "rn_scanout_layout.h"
#include "rn_dp_stream.h"
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifndef __APPLE__                                   // core.h has only the ones it uses itself
enum : IOReturn {
    kIOReturnError = static_cast<IOReturn>(0xe00002bcu),
    kIOReturnBusy = static_cast<IOReturn>(0xe00002d5u),
    kIOReturnIOError = static_cast<IOReturn>(0xe00002cau),
    kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7u),
    kIOReturnNotReady = static_cast<IOReturn>(0xe00002d8u),
    kIOReturnNotResponding = static_cast<IOReturn>(0xe00002edu),
    kIOReturnUnsupportedMode = static_cast<IOReturn>(0xe00002e6u),
};
#endif
enum { kIOPCIConfigDeviceID = 3 };
using thread_call_t = int *;
using UInt32 = uint32_t;
using vm_size_t = size_t;
#define OSSafeReleaseNULL(x) do { if (x) (x)->release(); (x) = nullptr; } while (0)
struct IOService {};
enum : uint32_t { kIOMessageSystemWillPowerOff = 0x250, kIOMessageSystemWillRestart = 0x310 };
constexpr uint32_t kHdmiFailRoundsMax = 3;
constexpr uint64_t kRNVramMcBase = 0x8000000000ull;
struct Lock { bool held {false}; };
constexpr uint32_t kRNHwIdDmu = 1, kRNDmubRbSize = 8192, B1 = 0xc0, B2 = 0x34c0, B3 = 0x9000;
#define IOLog(...) do { } while (0)

struct Card {
    std::map<uint32_t, uint32_t> r;                 // by dword
    rn_dp_path port {4, 4, 5, 19, 4, 4};            // the connector of the second head
    uint32_t S(uint32_t dig4) const { return B2 + rn_dig_off(dig4, port.dig); }
    uint32_t A(uint32_t aux4) const { return B2 + aux4 - (4u - port.aux) * 0x1c; }
    uint32_t clk() const { return B1 + 0xa0 + port.phy_id; }
    std::map<uint64_t, uint32_t> vram;
    std::set<uint32_t> written;
    std::vector<int> actions;                       // transmitter actions in order
    std::vector<uint8_t> aux, reply;
    uint8_t dpcd[0x700] {};
    // The iiyama on 2026-12-28 answered the first lane status after each drive of the equalisation with AUX DEFER. defer: how many such answers each time.
    int defer {0}, deferring {0}, deferred {0}, reads_202 {0};
    size_t at {0};
    uint64_t us {0}, held_since {0};
    bool cancelled {false}, no_symclk {false};      // no step of a start may follow; the DMCUB takes ENABLE and the clock stays off
    // What goes wrong
    uint64_t edid_ms {0};
    // HDMI as the second head (DP-1 first): PHY 3, stream encoder 3. Commands as "sub type, first parameter".
    bool tmds {false}, no_pll {false}, fast {false}, dead_pll {false};
    std::vector<std::pair<int, int>> sent;
    bool tx_on[4] {};
    uint32_t clock_phy {3};                          // of the last pixel clock command
    uint32_t first_port {0};                         // HDMI on the first pipe too: nothing of this connector may be written
    // The two HDMI connectors: PHY 1 and 3, each with the stream encoder of its number.
    static bool hdmiPort(uint32_t d, uint32_t p) { return d == B2 + 0x20b1 + p * 0x100 || (d >= B2 + 0x208b + p * 0x100 && d <= B2 + 0x209e + p * 0x100) || d == B1 + rn_hdmi::kPllResyncRegs[p] || d == B1 + 0xa0 + p; }
    bool tmds_side(uint32_t d) const { return tmds && (hdmiPort(d, 1) || hdmiPort(d, 3)); }
    bool clock_on() const { for (auto it = sent.rbegin(); it != sent.rend(); ++it) if (it->first == 2) return it->second; return false; }
    int fail_tries {0}, stop_at_action {-1}, trains {0};
    bool no_sink {false}, stuck_on {false}, disturbs_hdmi {false}, hdmi_stops {false}, hdmi_unplugged_after_try {false}, dead_mailbox {false}, filling {false};

    // The second pipe: writes to it are allowed only in the picture tests
    bool picture {false}, no_timing {false}, no_video {false}, frozen {false}, underflow {false}, occurred {false}, plane_changes_hdmi {false}, no_sync {false}, plane_seen {false};
    uint64_t otg_since {0};
    rn_mode mode = rn_dual::mode_60;                 // what the second pipe is meant to run at
    const rn_dual::Capture *capture {nullptr};
    uint32_t of(uint32_t base, uint32_t dword) const { uint32_t v = 0; assert(rn_dual::value(mode, capture, static_cast<uint8_t>(base), static_cast<uint16_t>(dword), 0x14, &v)); return v; }
    std::map<uint32_t, uint32_t> shared;            // the shared registers as the firmware left them
    static bool in(uint32_t d, uint32_t lo, uint32_t hi) { return d >= B2 + lo && d < B2 + hi; }
    static bool watermark(uint32_t d) { return in(d, 0x4fe, 0x522); }
    static bool pipe1(uint32_t d) {
        if (in(d, 0x6b0, 0x78c) || in(d, 0xe30, 0xf9b) || in(d, 0x1896, 0x18f0) || in(d, 0x1ada, 0x1aea) || in(d, 0x1baa, 0x1c20) || d == B2 + 0x52f) return true;
        if (d == B1 + 0x84 || d == B1 + 0x85 || d == B1 + 0x86 || d == B1 + 0x9a) return true;
        const uint32_t m = d - B3;                                                         // MPCC1, its colour blocks, MPC_OUT1
        return d >= B3 && ((m >= 0x15 && m < 0x2a) || (m >= 0x3dc && m < 0x3e0) || (m >= 0x3fe && m < 0x405) || m == 0x151 || m == 0x106 || m == 0x523 || m == 0x4e3 || m == 0x51a);
    }
    bool otg1() { return (r[B2 + 0x1bc1] & 1) && (r[B2 + 0x52f] >> 31) && (r[B2 + 0x1c05] & 1) && (tmds ? r[B1 + 0x84] == 0xc000 && r[B1 + rn_hdmi::kPllResyncRegs[clock_phy]] == 0x103 && clock_on() && !no_pll : (r[B1 + 0x84] & 0x10) != 0) && !no_timing; }
    bool hdmi1() {
        for (const uint32_t p : {1u, 3u})
            if (otg1() && !(r[B2 + 0x1bc1] & 0x1000) && (r[B2 + 0x208b + p * 0x100] & 7) == 1 && (r[B2 + 0x20b1 + p * 0x100] & (1u << (8 + p))) && ((r[B2 + 0x20b1 + p * 0x100] >> 16) & 7) == 3 && (r[B2 + 0x2091 + p * 0x100] & 1) && (r[B1 + 0xa0 + p] & 1)) return true;
        return false;
    }
    bool video1() { return otg1() && (r[S(0x250c)] & 1) && (r[S(0x2491)] & 1) && (r[S(0x248b)] & 7) == 1 && (r[S(0x24b1)] & (1u << (8 + port.dig))) && !no_video; }
    bool plane1() { return r.count(B2 + 0x6cf) && !(r[B2 + 0x6cf] & 1); }
    void pipe1_clocks(uint32_t d) {
        if (in(d, 0x1baa, 0x1c20) && d != B2 + 0x1c05) assert((r[B2 + 0x1c05] & 1) && "OTG1 without its clock");
        if (in(d, 0x1ada, 0x1aea) && d != B2 + 0x1adf) assert((r[B2 + 0x1adf] & 1) && "ODM1 without its clock");
        if (in(d, 0x1896, 0x18f0) && d != B2 + 0x18e6) assert((r[B2 + 0x18e6] & 1) && "OPP1 without its clock");
        if (in(d, 0x6b0, 0x78c) && d != B2 + 0x6d0) assert((r[B2 + 0x6d0] & 1) && "HUBP1 without its clock");
        if (in(d, 0xe30, 0xf9b) && d != B2 + 0xe30) assert((r[B2 + 0xe30] & 0x10) && "DPP1 without its clock");
    }
    void allow_picture() {
        picture = true;
        // As read on macOS: tests/fixtures/dual_read_747e_hdmi.txt and dual_watermarks_747e_hdmi.txt
        const uint32_t reads[] = {0x40202, 0x303, 3, 3, 3, 0x10000000, 0x10000000, 0x10000000, 0x10000000}, marks[] = {0x1fe, 0, 0, 0x4ba, 0x424, 0x4ee8, 0, 0, 0};
        for (uint32_t i = 0; i < rn_dual::read_count; i++) r[B2 + rn_dual::read_regs[i].dword] = reads[i];
        for (uint32_t i = 0; i < 36; i++) shared[B2 + 0x4fe + i] = r[B2 + 0x4fe + i] = marks[i % 9];
        shared[B2 + 0x4fc] = r[B2 + 0x4fc] = 0x1002; shared[B1 + 0x6f] = r[B1 + 0x6f]; shared[B1 + 0xb6] = r[B1 + 0xb6] = 1;
    }
    uint32_t scans {static_cast<uint32_t>(kRNHighVramOff)};
    std::function<void()> dark;                     // once, when the plane goes off: from there on the card expects another rate
    void check_plane() {                                                                    // whenever the plane of pipe 1 may read memory
        if (!plane1()) return;
        plane_seen = true;
        for (uint32_t i = 0; i < 36; i++) assert(r[B2 + 0x4fe + i] >= of(2, 0x4fe + i) && r[B2 + 0x4fe + i] >= shared[B2 + 0x4fe + i] && "a plane without the watermarks for two heads");
        assert((r[B2 + 0x4fc] & 0x30) == 0x30 && "a second plane without the memory clock change allowed: the SMU stalls");
        assert(otg1() && (r[B1 + 0xb6] & 0x10) && r[B2 + 0x6e7] == 0x80 && r[B2 + 0x6e6] == scans);
    }
    // Nothing of the second head left, and every shared register as the firmware had it.
    void assert_off() {
        assert(!plane1() && !(r[B2 + 0x1bc1] & 1) && !(r[B2 + 0x52f] >> 31));
        for (const auto &x : shared) assert(r[x.first] == x.second && "a shared register was not put back");
    }
    Card() {
        r = {{B1 + 0x64, 0x54195454}, {B1 + 0x6f, 0xdb6}, {B1 + 0x80, 0}, {B1 + 0x83, 3}, {B1 + 0xa3, 0x301}, {B1 + 0xa4, 0x400},
             {B2 + 0x1b41, 0x10201}, {B2 + 0x1b2a, 0x897}, {B2 + 0x1b2f, 0x464}, {B2 + 0x1aca, 0x400}, {B2 + 0x5e5, 8}, {B2 + 0x607, 0x77f},
             {B2 + 0x1f24, 0}, {B2 + 0x23b1, 0x30800}, {B2 + 0x23b2, 0x101}, {B2 + 0x1f14, 0x12}, {B2 + 0x1f34, 0x12}, {B2 + 0x1d6, 0x100}, {B2 + 0x1d7, 0x100},
             {B2 + 0x28e0, 0xcf400101}, {B2 + 0x291d, 0x1f000}};
        dpcd[0] = 0x12; dpcd[1] = 0x14; dpcd[2] = 0xc4;
    }
    bool dp4(uint32_t d) const { return d >= S(0x248b) && d < S(0x248b) + 0x100; }
    bool aux4(uint32_t d) const { return d >= A(0x1fc0) && d < A(0x1fdc); }
    void clocked(uint32_t d) const { if (dp4(d)) assert((r.at(clk()) & 1) && "DIG4 without its symbol clock: the machine hangs"); }
    uint32_t rd(uint32_t d) {
        clocked(d);
        if (picture) pipe1_clocks(d);
        if (picture && d == B2 + 0x1bcc) return otg1() && !frozen ? static_cast<uint32_t>((us - otg_since) / 16667) : 5;
        if (picture && d == B2 + 0x1bc1) return (r[d] & 0xffff) | (otg1() ? 1u << 16 : 0);
        if (picture && d == B2 + 0x1c05) return (r[d] & 0xffff) | (otg1() ? 1u << 16 : 0);
        if (picture && d == B2 + 0x1ada) return (r[d] & 0x300) | (underflow && plane1() ? 1u << 13 : 0) | (occurred ? 1u << 10 : 0);
        if (picture && d == B2 + 0x6cf) return (r[d] & 0xff0ffff5) | (r[d] & 1 ? 0xf000a : 0);
        if (picture && d == S(0x250c)) return (r[d] & 0xffff) | (video1() ? 1u << 16 : 0);
        if (picture && d == S(0x2491)) return (r[d] & 0xffff) | (r[d] & 2 ? 1u << 20 : 0);
        if (tmds && (d == B2 + 0x218b || d == B2 + 0x238b)) return (r[d] & ~(1u << 24)) | (tx_on[d == B2 + 0x238b ? 3 : 1] ? 1u << 24 : 0);       // DIG_SYMCLK_FE_ON, as Linux read it
        if (tmds && (d == B2 + 0x2191 || d == B2 + 0x2391)) return (r[d] & 0xffff) | (r[d] & 2 && tx_on[d == B2 + 0x2391 ? 3 : 1] ? 1u << 20 : 0) | (no_video ? 1u << 28 : 0);
        if (d == B2 + 0x1b4c) return hdmi_stops && trains ? 77 : static_cast<uint32_t>(us / 16667);
        if (d == A(0x1fc2)) return r[d] | (1u << 2);                                     // the AUX engine is ours to use
        if (d == A(0x1fc6) && (r[d] & 1)) return at < reply.size() ? static_cast<uint32_t>(reply[at++]) << 8 : 0;
        if (d == A(0x1fc0)) return (r[d] & ~(1u << 5)) | (r[d] & (1u << 4) ? 1u << 5 : 0);
        if (!(dp4(d) || aux4(d) || (picture && pipe1(d)) || tmds_side(d) || r.count(d))) fprintf(stderr, "read of base 1 + 0x%x, base 2 + 0x%x\n", d - B1, d - B2);
        assert((dp4(d) || aux4(d) || (picture && pipe1(d)) || tmds_side(d) || r.count(d)) && "a register nobody expects to be read");
        return r[d];
    }
    void wr(uint32_t d, uint32_t v) {
        clocked(d);
        if (picture && (pipe1(d) || watermark(d) || d == B2 + 0x4fc || d == B1 + 0x6f || d == B1 + 0xb6)) {
            pipe1_clocks(d);
            if (d == B1 + 0x6f) assert(!((v ^ r[d]) & ~(7u << 3)) && "the pixel rate divider of HDMI changed");
            if (d == B1 + 0xb6) assert(!((v ^ r[d]) & ~(1u << 4)) && "the pixel pipe clock of HDMI changed");
            if (d == B2 + 0x4fc) assert(!((v ^ r[d]) & ~0x30u) && "another bit of DRAM_STATE_CNTL changed");
            if (watermark(d)) assert(v >= shared[d] && "a watermark below what HDMI ran with");
            if (plane1() && d >= B2 + 0x6b0 && d < B2 + 0x78c && d != B2 + 0x6cf && d != B2 + 0x754) assert(false && "HUBP1 changed under a running plane");
            const bool ran = otg1(), had = plane1();
            if (d == B2 + 0x1ada && plane1()) assert(((v ^ r[d]) & 0x300) == 0 && (v & 0x1000));
            if (d == B2 + 0x1ada && (v & 0x1000)) occurred = false;
            r[d] = v;
            written.insert(d);
            if (!ran && otg1()) { assert(!cancelled && (r[B1 + 0x64] == 0x33193333 || (!capture && !(tmds && fast) && r[B1 + 0x64] == 0x54195454)) && "the display clock is not what the rate needs"); otg_since = us; }
            if (!had && plane1()) { assert(!cancelled); assert((r[B2 + 0x1c0a] & 1) && "the plane starts outside the update lock"); if (plane_changes_hdmi) r[B2 + 0x5e5] = 9; }
            if (had && !plane1() && dark) { dark(); dark = nullptr; }
            check_plane();
            return;
        }
        if (first_port) assert(!hdmiPort(d, first_port) && "the first HDMI screen is written");
        if (tmds_side(d)) { r[d] = v; written.insert(d); return; }
        if (tmds && d == B2 + 0x1d6) { written.insert(d); r[d] = v; command((v + kRNDmubRbSize - 64) % kRNDmubRbSize, v); return; }
        assert(!(tmds && dp4(d)) && "the first screen's stream is written");
        assert((dp4(d) || aux4(d) || d == B2 + 0x28e0 - (4u - port.aux) * 4 || d == B2 + 0x291d || d == B2 + 0x1d6) && "a write outside the DisplayPort side");
        if (d == B2 + 0x291d) assert(((v ^ r[d]) & ~(1u << (12 + port.aux))) == 0 && "the pads of the other connectors changed");
        written.insert(d);
        if (d == A(0x1fc6)) {                                                            // AUX_SW_DATA
            if ((v >> 31) && !(v & 1) && (v & 0xff00)) { aux.clear(); filling = true; }     // the first byte of a request is never 0
            if (filling) aux.push_back(static_cast<uint8_t>(v >> 8)); else at = 0;
            r[d] = v; return;
        }
        r[d] = v;
        if (d == A(0x1fc3) && (v & 2)) r[A(0x1fc4)] &= ~1u;                             // AUX_SW_DONE_ACK
        if (d == A(0x1fc1) && (v & 1)) transfer();
        if (d == B2 + 0x1d6) command((v + kRNDmubRbSize - 64) % kRNDmubRbSize, v);
    }
    void transfer() {
        us += 500; filling = false; at = 0;
        r[A(0x1fc1)] &= ~1u;
        assert(aux.size() >= 4);
        assert((r[B2 + 0x28e0 - (4u - port.aux) * 4] & (1u << 16)) && ((r[A(0x1fc0)] >> 20) & 7) == port.hpd_sel - 1u && "the pad is not in AUX mode or watches another monitor");
        const uint32_t addr = (aux[0] & 0xfu) << 16 | static_cast<uint32_t>(aux[1]) << 8 | aux[2], len = aux[3] + 1u;
        assert(addr + len <= sizeof(dpcd));
        reply = {0};
        if (aux[0] >> 4 == 9 && addr == 0x202 && !no_sink) reads_202++;
        if (aux[0] >> 4 == 9 && addr == 0x202 && deferring > 0) {
            deferring--; deferred++; reply = {0x20};
        } else if (aux[0] >> 4 == 8) {
            assert(aux.size() == 4 + len);
            for (uint32_t i = 0; i < len; i++) dpcd[addr + i] = aux[4 + i];
            if (addr == 0x102) { pattern(); if ((dpcd[0x102] & 0xf) > 1) deferring = defer; }
        } else {
            assert(aux[0] >> 4 == 9);
            if (picture) dpcd[0x205] = video1() && r[S(0x2512)] == mode.pclk_khz * 0x8000ull / 540000 && !no_sync;
            for (uint32_t i = 0; i < len; i++) reply.push_back(dpcd[addr + i]);
        }
        r[A(0x1fc4)] = no_sink ? 1u | 1u << 7 : 1u | static_cast<uint32_t>(reply.size()) << 24;
    }
    void pattern() {                                                                        // the monitor's answer to a training pattern
        const uint32_t want = dpcd[0x102] & 0xf, sent = r[S(0x2518)] & 3;
        if (!want) return;
        assert((r[clk()] & 1) && dpcd[0x600] == 1 && dpcd[0x100] == 0x14 && dpcd[0x101] == (0x80 | (dpcd[2] & 0x1f)) && !(r[S(0x250b)] >> 2) && (r[S(0x250b)] & 3) == (dpcd[2] & 0x1f) - 1u);
        const bool good = sent == want - 1 && trains > fail_tries;
        dpcd[0x202] = dpcd[0x203] = static_cast<uint8_t>(!good ? 0 : want == 1 ? 0x11 : 0x77);
        dpcd[0x204] = good && want > 1;
    }
    void command(uint32_t slot, uint32_t wp) {
        uint8_t c[64];
        for (uint32_t i = 0; i < 64; i++) c[i] = static_cast<uint8_t>(vram[0x5000 + slot + i / 4 * 4] >> (8 * (i % 4)));
        if (tmds) {
            assert(c[0] == 128 && !dead_mailbox);
            const uint32_t p = c[1] == 2 ? c[8] - 20u : c[1] == 1 ? c[4] : c[4];
            assert((p == 1 || p == 3) && p != first_port);
            if (c[1] == 2) { assert((c[10] == 3 ? c[12] == 1 : c[10] == 0x0f && c[12] == 0xff)); sent.push_back({2, c[10] == 3}); clock_phy = p; if (dead_pll) { dead_mailbox = true; return; } if (c[10] != 3) assert(!otg1() && "the clock goes under a running timing generator"); }
            else if (c[1] == 0) { assert(c[5] == 0x0f && c[6] == 3 && clock_on() && (r[B1 + 0xa0 + p] & 1)); sent.push_back({0, 1}); }
            else {
                assert(c[1] == 1 && c[6] == 3 && c[13] == 1u << p);
                if (c[5] == 1) assert(c[12] == (p == 1 ? 3 : 1) && otg1() && (r[B2 + 0x20b1 + p * 0x100] & (1u << (8 + p))) && r[B2 + 0x2094 + p * 0x100] == 0x10019);
                else assert(!plane1() && (!(r[B1 + 0xa0 + p] & 1) || (!(r[B2 + 0x20b1 + p * 0x100] & (1u << (8 + p))) && !(r[B2 + 0x2091 + p * 0x100] & 1))));
                sent.push_back({1, c[5]}); tx_on[p] = c[5] == 1;
                if (static_cast<int>(c[5]) == stop_at_action) { dead_mailbox = true; return; }
            }
            us += 1000;
            r[B2 + 0x1d7] = wp;
            return;
        }
        assert(c[0] == 128 && c[1] == 1 && c[4] == port.phy_id && c[12] == port.hpd_sel && "a command for another transmitter");
        const int action = c[5];
        actions.push_back(action);
        if (dead_mailbox || action == stop_at_action) { dead_mailbox = true; return; }      // the DMCUB stands from here on
        us += 1000;
        if (action == 1) {
            trains++;
            assert(c[7] == (dpcd[2] & 0x1f) && (c[8] | c[9] << 8 | c[10] << 16) == 54000);
            if (!no_symclk) r[clk()] |= 1;
            dpcd[0x202] = dpcd[0x203] = dpcd[0x204] = 0;
            if (disturbs_hdmi) r[B2 + 0x1aca] |= 1u << 13;
        }
        if (action == 0 && picture) assert(!otg1() && !(r[S(0x250c)] & 1) && !plane1() && "the transmitter goes off under a running stream");
        if (action == 0 && !stuck_on) r[clk()] &= ~1u;
        r[B2 + 0x1d7] = wp;
    }
};

struct OSData {
    std::vector<uint8_t> v;
    static OSData *withBytes(const void *p, size_t n) { OSData *d = new OSData; d->v.assign(static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + n); return d; }
    void release() { delete this; }
    void retain() {}
};
struct RedNaviHead : IOService {
    std::map<std::string, uint64_t> n;
    std::vector<uint8_t> edid;
    void setProperty(const char *k, uint64_t v, int) { n[k] = v; }
    void setProperty(const char *, bool);
    std::vector<uint8_t> list;
    void setProperty(const char *k, OSData *d) { if (!strcmp(k, "fb-modes")) { list = d->v; return; } assert(!strcmp(k, "edid")); edid = d->v; }
};

struct RedNaviProbe {
    Card &card;
    const rn_asic_board theBoard = make(), *board = &theBoard;
    Lock lock, *modeLock = &lock;
    bool dmubUp {true}, hdmiPipe {true}, hdmiModeset {true}, dpActive {false}, hdmiRelink {false}, hdmiLost {false}, dpQuick {false}, fecSink {false};
    uint32_t dmubDmu {B2}, dmubTimeouts {0}, selRate {6}, dpLanes {2};
    uint64_t dmubMailbox {0x5000}, longest {0};
    const rn_dp_path *dpPath {nullptr}, *pathBefore {nullptr};
    rn_dp::Try dpTry {0x0a, 8, false};
    rn_hdmi::Link hdmiLink {3, 3, 0};
    std::map<std::string, std::map<std::string, uint32_t>> shown;
    std::set<std::string> props;

    explicit RedNaviProbe(Card &c) : card(c) {}
    static rn_asic_board make() { rn_asic_board b {}; b.dp = {4, 4, 5, 19, 4, 4}; b.dp_other = {3, 0, 4, 19, 4, 0}; b.hdmi[0] = {1, 1, 2}; b.hdmi[1] = {3, 3, 0}; return b; }
    const rn_dp_path &dpNow() const { return dpPath ? *dpPath : board->dp; }
    const rn_dp_path *head2Path {nullptr};
    const rn_dp_path &head2Dp() const { return head2Path ? *head2Path : board->dp; }
    bool dualDp2 {false}, dualHdmi {false}, pairMode {false}, headGo {false}, headAgain {false};
    bool dualPair(uint32_t) const;
    uint32_t hpdSensed(), headAgains {0}, headAgainMs {0};
    bool head2Pair() const { return head2Tmds && !dpActive; }
    rn_mode pairKept {}; const rn_dual::Capture *pairKeptCapture {nullptr};
    rn_dual::RateHold rateHold {};
    void headWork(), dualAgain();
    const char *dpSay(const char *a, const char *b) const { return &dpNow() == &board->dp_other ? b : a; }
    uint32_t dpDefers {0};
    void dualChoose(uint32_t);
    bool head2Tmds {false}, head2TxOn {false}, head2ClockOn {false}, dpFirst {false};
    void applyMode(const rn_mode &m) { assert(lock.held); selMode = m; }
    rn_hdmi::Link head2Link {};
    uint32_t head2Pin() const { return head2Tmds ? head2Link.hpd : head2Dp().hpd_sel - 1u; }
    bool dualHdmiAdmit();
    bool dualHdmiOn();
    bool hdmiCmd(const uint8_t *);
    bool readEdidI2c(uint32_t line, uint8_t *out, uint32_t max, uint32_t *len) {
        assert(lock.held && (line == 0 || line == 2) && monitor.size() <= max);
        memcpy(out, monitor.data(), monitor.size()); *len = static_cast<uint32_t>(monitor.size());
        return true;
    }
    bool ipBase(uint32_t, uint32_t *b, int i) const { *b = i == 1 ? B1 : i == 2 ? B2 : B3; return true; }
    bool dualBoard(uint32_t *b) const { *b = B2; return true; }
    // Only with the lock: the mailbox and the display registers belong to whoever holds it.
    uint32_t rd(uint32_t byte) { assert(lock.held); return card.rd(byte / 4); }
    void wr(uint32_t byte, uint32_t v) { assert(lock.held); card.wr(byte / 4, v); }
    uint32_t vramRead(uint64_t a) { return card.vram[a]; }
    void vramWrite(uint64_t a, uint32_t v) { card.vram[a] = v; }
    bool bootArg(const char *k, void *v, int) const { if (strcmp(k, "rednavi_dp_switch")) return false; *static_cast<int *>(v) = 3; return true; }
    void setProperty(const char *k, const char *) { props.insert(k); }
    std::map<std::string, uint64_t> numbers;
    void setProperty(const char *k, uint64_t v, int) { props.insert(k); numbers[k] = v; }
    bool getProperty(const char *k) const { return props.count(k) != 0; }
    void traceKey(const char *k, const char *) { assert(!strcmp(k, "rednavi-trace-dual")); }
    uint32_t waits_missed {0};
    std::vector<std::string> marks;
    void mark(const char *what, uint32_t = 0) { assert(lock.held); marks.push_back(what); }
    static constexpr uint32_t kStepLongMs = 150, kStepShortMs = 5;
    bool stepsShort {false}, stepsLong {false}, stepsRetried {false};
    int dpArriveIndex {-1};
    void missed(const char *, uint32_t) { assert(lock.held); waits_missed++; }
    bool settle(const char *, uint32_t, uint32_t, uint32_t, uint32_t);
    uint32_t waitsDone {0};

    bool auxTransfer(uint32_t, uint32_t, uint32_t, uint8_t *, uint32_t, uint32_t *, uint32_t *);
    bool dmubSend(const uint8_t *, uint32_t, uint32_t[16]);
    bool dpcdWrite(uint32_t, uint32_t, const uint8_t *, uint32_t);
    bool dpcdRead(uint32_t, uint32_t, uint8_t *, uint32_t);
    bool dpTx(uint8_t, uint8_t, uint8_t, uint32_t);
    void dpTrain(bool);
    void dpStep(const char *);
    void dpAuxPads(const struct rn_dp_path &, uint32_t[3]);
    rn_dual::Train dualTrainOnce(uint32_t (&)[8], bool);
    rn_dual::Train dualLink(bool);
    IOReturn dualTrain();
    bool dualTxOff();
    uint32_t dualGuard(uint32_t);
    rn_dual::Picture dualPrimary(const uint32_t (&)[rn_dual::guard_count]);
    rn_dual::Picture dualPipeOn();
    rn_dual::Picture dualPlaneOn();
    void dualStop(bool = false);
    IOReturn headSetHz(uint32_t);
    bool headMenu {false};
    uint32_t headRates {0}, headFails {0}, shownHz {0}, pointers {0};
    void headShowMode(RedNaviHead *) { assert(lock.held && (is_connected || headStarting) && head2 == rn_dual::head2_plane); shownHz = head2Mode.refresh_hz; }
    uint64_t scanoutOff(uint32_t s) const { return rn_scanout_offset(s, rn_scanout_stride(1920, 1080)); }
    IOReturn dualPicture(uint32_t, bool = false);
    bool image_ok {true}, image_black {false};
    bool dualImage(bool black) { assert(!lock.held); image_black = black; return image_ok; }
    // The second desktop
    IOReturn dualDesktop(bool), dualDesktopStart(bool = false);
    uint32_t headEarly {0}, headEarlyPolls {0};
    void dualAuto(uint32_t);
    bool dualCancelled() const { return headStarting && !headAuto.want; }
    static IOReturn powerChange(void *, void *, UInt32, IOService *, void *, vm_size_t);
    bool dscSink {false};
    bool dpClocked();
    void dscSinkOff() { assert(false); }
    rn_dual::Auto headAuto {};
    bool headStarting {false}, liveSwitch {false};
    int queued {0}, *headCall {&queued};
    int sleeps {0}, at_sleep {-1};                       // what another thread does each time a start leaves the lock free
    std::function<void()> meanwhile;
    RedNaviHead theHead, *headObj = &theHead;
    bool is_connected {false}, stagedQuarantine {false}, gpuDirect {true};
    int told {0}, edid_reads {0}, edid_fails {0}, edid_short {0};
    std::vector<uint8_t> monitor, dpMonitor;
    // What RedNaviFB reads. macOS never sees a moment without any screen.
    void headConnected(bool);
    void primaryConnected(bool);
    bool primaryTold {true}, hdmi_connected {true};
    uint32_t primaryGone {0};
    void setProperty(const char *k, bool yes) { assert(!strcmp(k, "fb-connected") && lock.held); hdmi_connected = yes; assert(is_connected || yes); }
    void headSaid(bool yes) {
        assert(lock.held && (yes || hdmi_connected));
        if (yes) assert(stage.heads[1].on && head2 == rn_dual::head2_plane && !theHead.edid.empty() && shownHz == head2Mode.refresh_hz);      // never the rate of the screen before
        is_connected = yes;
    }
    void headTellAccelerator() { assert(!lock.held && is_connected); told++; }
    bool readEdidAux(uint32_t eng, uint8_t *out, uint32_t max, uint32_t *len) {
        assert(lock.held && eng == card.port.aux && !head2Tmds && (head2 == rn_dual::head2_plane || ((dpFirst || (dpFirstAsk && dpActive)) && !head2)));
        card.us += card.edid_ms * 1000;
        if ((!head2 || (dpFirstAsk && !head2Tmds)) && !dpMonitor.empty()) { memcpy(out, dpMonitor.data(), dpMonitor.size()); *len = static_cast<uint32_t>(dpMonitor.size()); return true; }
        if (edid_reads++ < edid_fails) return false;
        assert(monitor.size() <= max);
        memcpy(out, monitor.data(), monitor.size()); *len = edid_short-- > 0 ? 128 : static_cast<uint32_t>(monitor.size());
        return true;
    }
    // A mode change of HDMI
    IOReturn setModeLive(uint32_t);
    bool pipeReady {true};
    rn_edid_info edidInfo {};
    int selIndex {0};
    uint32_t selPitch {1920};
    uint32_t dpMaxRate {0x14}, dpDsc {0}; bool dpFast {false}; unsigned dpTries(const rn_mode &, rn_dp::Try out[3]) const;
    bool linkCarries(const rn_mode &) { return true; }
    bool smu_dead {false};
    bool dispclkFloor(const rn_mode &m) { assert(stage.heads[1].on || !head2 || (card.capture && rn_dual::same_timing(m, card.mode))); return !smu_dead; }
    void dispclkRaise(const rn_mode &m) { assert(lock.held && (card.capture || card.tmds) && !card.otg1() && (card.tmds || rn_dual::same_timing(m, card.mode))); card.r[B1 + 0x64] = 0x33193333; }
    rn_mode head2Mode {rn_dual::mode_60};
    const rn_dual::Capture *head2Capture {nullptr};
    uint32_t head2Lanes {0};
    void at(uint32_t hz) { const rn_dual::Rate *x = rn_dual::rate(hz); assert(x); card.mode = head2Mode = x->mode; card.capture = head2Capture = &x->capture; }
    void uclkApply(bool) {} bool uclkMustLock(const rn_mode &) const { return true; } void fanEnd() {}
    const int *asic {nullptr}; static bool rn_dcn_is_321(const int *) { return false; } bool inheritPipe {false}, dcn321ModesetReady {false}; IOReturn dcn321SetModeLive(uint32_t) { return kIOReturnUnsupported; }
    bool programLive(const rn_mode &) { assert(false); return false; }
    // DP-1 as the first screen: a mode change of its pipe only records, and takes an HDMI head away as the kext's does.
    int dp_fails {0}; std::vector<uint32_t> dp_rates; bool probe_fails {false};
    bool modelPrimarySink {false}, needsLongPauses {false};
    unsigned primaryAttempts {0};
    bool programPrimary(const rn_mode &);
    bool dscReady(const rn_mode &, uint32_t) { return false; }
    void bootMark(const char *) {}
    bool dpProgram(const rn_mode &m) {
        if (modelPrimarySink) return programPrimary(m);
        assert(lock.held);
        if (head2Tmds) dualStop();
        assert(!head2);
        dp_rates.push_back(m.refresh_hz);
        if (dp_fails-- > 0) return false;
        selMode = m;
        return true;
    }
    bool dpFirstGaveUp {false}, dpSinkSync {true};
    uint32_t dpFirstHz {60};
    int dpModeIndex(uint32_t) const;
    bool dpFirstSetRate(uint32_t);
    void dpFirstPublish(), dpFirstArrived(), dpFirstRestore(const rn_dp_path *);
    IOReturn dpFirstRateLive(uint32_t);
    std::vector<uint8_t> firstEdid;
    std::vector<uint8_t> firstList;
    void setProperty(const char *k, OSData *d) { if (!strcmp(k, "edid")) firstEdid = d->v; if (!strcmp(k, "fb-modes")) firstList = d->v; }
    bool hdmiFast {false}, hdmiKeep {false}, rateList {false};
    rn_dual::HdmiRates hdmiRates[2] {}; rn_dual::HdmiValues hdmiValues {}; rn_dual::RateHold otherHold {}; rn_dual::RateHold &secondHold() { return dpFirst && dpActive ? otherHold : rateHold; } OSData *dpList {nullptr}; uint32_t headBootHz {144};
    int headKeptPin {-1}; bool dpFirstAsk {false}; uint32_t dpFirstWant {165}, dpAdoptTries {0};
    bool dpFirstAdopt(); unsigned firstModes(rn_dual::ListMode *) const;
    void publishModes(const uint8_t *e, size_t n) { assert(lock.held && !rn_edid_parse(e, n, &edidInfo)); }
    bool hdmiFirst() const { return hdmiFast && hdmiPipe && !dpActive && hdmiRates[0].count; }
    bool firstOk() const { return dpActive ? rn_dual::first_rate(selMode) : rn_dual::mode_ok(selMode) || (hdmiFirst() && rn_dual::hdmi_rate(selMode, 0)); }
    void head2Use(const rn_mode &, const rn_dual::Capture *, bool);
    void hdmiFirstMonitor(const uint8_t *, uint32_t, const rn_edid_info &);
    template <typename T> void listPublish(T *to, const void *list, uint32_t bytes) { if (bytes) { static OSData d; d.v.assign(static_cast<const uint8_t *>(list), static_cast<const uint8_t *>(list) + bytes); to->setProperty("fb-modes", &d); } }
    bool hdmiFirstSetRate(uint32_t);
    bool headRelight();
    void headList(IOService *);
    void listPublish(IOService *to, const void *list, uint32_t bytes) { listPublish(static_cast<RedNaviHead *>(to), list, bytes); }
    std::vector<rn_dual::ListMode> listOf(const std::vector<uint8_t> &b) { std::vector<rn_dual::ListMode> l(b.size() / sizeof(rn_dual::ListMode)); memcpy(l.data(), b.data(), b.size()); return l; }
    int set_fails {0}; std::vector<uint32_t> hdmi_rates_set;
    uint32_t head2 {0}, head2Rate {0}, head2Gone {0}, head2RateDiv {0}, head2DppCtrl {0}, head2Pstate {0}, head2Marks[rn_dual::two_head_count] {};
    bool uclkLocked {true};
    rn_stage::Pool stage;
    int scannedSurface(uint32_t = 0) { assert(lock.held); return static_cast<int>(stage.heads[0].front); }
    bool smuSilent {false}; uint32_t pool {6}; uint32_t scanoutPool() const { return pool; }
    rn_mode selMode = hd60();
    static rn_mode hd60() { rn_mode m {}; m.pclk_khz = 148500; m.hactive = 1920; m.vactive = 1080; m.htotal = 2200; m.vtotal = 1125; m.refresh_hz = 60; return m; }
    rn_dual::State dual{};

    // Around hdmiHotplug(): the parts that reprogram the primary only record that they ran, and take the second head away first as the kext's do.
    struct Pci { uint16_t configRead16(int) const { return 0x747e; } } pciDevice, *pci = &pciDevice;
    int moves {0}, sets {0};
    uint32_t dpGone {0}, dpPresent {0}, hdmiFailRounds {0}, hdmiPresent {0}, hdmiReplugs {0};
    bool dpProbed {false};
    struct { bool have, attrsDone; } cursor[2] {};
    const rn_dp_path *dpWaiting {nullptr};
    const char *hdmiCaller {nullptr};
    void dpLeave() { assert(lock.held && dpActive); dpActive = false; hdmiRelink = true; wires(); }
    // For a start on HDMI: clock and encoders on for the link that has the first pipe and off for the others, as the parts that only record would leave them.
    void wires() {
        if (!dpFirstAsk) return;
        assert(!head2);
        for (const rn_dp_path *p : {&board->dp, &board->dp_other}) { const bool on = dpActive && &dpNow() == p; card.r[B1 + 0xa0 + p->phy_id] = on ? 0x401 : 0; card.r[B2 + rn_dig_off(0x24b1, p->dig)] = on ? 0x40001000 : 0; card.r[B2 + rn_dig_off(0x24b2, p->dig)] = on ? 0x101 : 0; }
        for (const uint32_t phy : {1u, 3u}) {
            const bool on = !dpActive && !hdmiRelink && hdmiLink.phy == phy;
            card.r[B1 + 0xa0 + phy] = on ? 0x301 : 0; card.r[B2 + 0x208b + phy * 0x100] = on ? 0x01000100 : 0;
            card.r[B2 + 0x20b1 + phy * 0x100] = on ? 0x30000 | 1u << (8 + phy) | static_cast<uint32_t>(hdmiLink.hpd) << 28 : 0; card.r[B2 + 0x20b2 + phy * 0x100] = on ? 0x101 : 0;
        }
    }
    // The training left HBR2; what it keeps about the link goes back, as in the other parts that only record.
    void dpProbe() {
        assert(lock.held && !head2); moves++;
        const uint32_t rate = selRate; const rn_dp::Try way = dpTry;
        selRate = 0x14;
        if (!probe_fails && !dpArrive()) dpActive = true;
        wires();
        selRate = rate; dpTry = way;
    }
    bool dpArrive();
    int arrivals {0};
    bool dpEnter(bool modeSet, bool arriving = false) {
        assert(lock.held && modeSet && liveSwitch && dpTry.rate == selRate);
        if (arriving) { assert(!dpActive); arrivals++; }
        else {
            assert(modelPrimarySink && dpActive);
            primaryAttempts++;
            dpStep("mock primary stream");
            dpSinkSync = !needsLongPauses || stepsLong;
        }
        liveSwitch = false;
        dpActive = true;
        return true;
    }
    bool hdmiProgram(const rn_mode &m, const rn_hdmi::Link *to = nullptr) { if (!hdmiKeep) dualStop(); assert(lock.held && !head2); sets++; hdmi_rates_set.push_back(m.refresh_hz); if (to) hdmiLink = *to; if (dpFirstAsk) hdmiRelink = false; wires(); selMode = m; return set_fails-- <= 0; }
    rn_mode modeForLink() { return selMode; }
    void cursorProgram(bool, uint32_t head = 0) { pointers += head; }
    void hdmiHotplug(uint32_t);
};

static RedNaviProbe *now;
void RedNaviHead::setProperty(const char *k, bool yes) { assert(!strcmp(k, "fb-connected")); now->headSaid(yes); }
static void IOSleep(uint32_t ms) { now->card.us += ms * 1000ull; }
static void thread_call_enter(thread_call_t c) { assert(!now->lock.held && !*c); ++*c; }
static void IODelay(uint32_t us) { now->card.us += us; }
static void clock_get_uptime(uint64_t *t) { *t = now->card.us; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t * 1000; }
static void IOLockLock(Lock *l) {
    assert(!l->held); l->held = true; now->card.held_since = now->card.us;
    if (now->card.hdmi_unplugged_after_try && now->card.trains) now->card.r[B2 + 0x1f14] = 0;
}
static void IOLockUnlock(Lock *l) {
    assert(l->held); l->held = false;
    const uint64_t held = now->card.us - now->card.held_since;
    if (held > now->longest) now->longest = held;
    // What the primary keeps about its own link is back before anybody else can look.
    assert(now->moves || now->dpPath == now->pathBefore);
    if (!now->modelPrimarySink || !now->dpActive)
        assert(now->selRate == 6 && now->dpLanes == 2 && now->dpTry.rate == 0x0a && !now->dpTry.dsc && !now->dpQuick);
    if (now->headStarting && now->sleeps++ == now->at_sleep) now->meanwhile();
}
static bool IOLockTryLock(Lock *l) { if (l->held) return false; IOLockLock(l); return true; }
static uint32_t rnUptimeMs() { return static_cast<uint32_t>(now->card.us / 1000); }
static void rnPublish(RedNaviProbe *p, const char *key, const char *const *n, const uint32_t *v, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) p->shown[key][n[i]] = v[i];
}
namespace rn { struct SleepClock { static uint64_t nowNs() { return now->card.us * 1000; } static void pause() { IOSleep(1); } }; }
#include "dual_train_body.inc"
#define dpProgram programPrimary
#include "dp_program_body.inc"
#undef dpProgram

using namespace rn_dual;
struct Run { std::map<std::string, uint32_t> out; uint64_t longest; uint32_t defers; std::map<std::string, uint32_t> train; };
template <class Setup> static Run run(Card &c, Setup setup, Train want) {
    RedNaviProbe p(c);
    now = &p;
    setup(p);
    const IOReturn rc = p.dualTrain();
    auto &out = p.shown["dual-train"];
    if (out["result"] != want) fprintf(stderr, "result %u, wanted %u, tries %u, changed %u\n", out["result"], want, out["tries"], out["changed"]);
    assert(out["result"] == want && (rc == kIOReturnSuccess) == (want == train_ok));
    return {out, p.longest, p.dpDefers, p.shown["dp-train"]};
}
static const auto plain = [](RedNaviProbe &) {};

static std::vector<uint8_t> edidOf(bool full, bool at144 = false) {
    std::vector<uint8_t> e(128, 0);
    for (int i = 1; i < 7; i++) e[i] = 0xff;
    for (int i = 38; i < 54; i++) e[i] = 1;
    e[18] = 1; e[19] = 4; e[21] = 60; e[22] = 34;
    const uint8_t hd[18] = {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0x00, 0x56, 0x50, 0x21, 0x00, 0x00, 0x1e},
                  small[18] = {0x01, 0x1d, 0x00, 0x72, 0x51, 0xd0, 0x1e, 0x20, 0x6e, 0x28, 0x55, 0x00, 0x56, 0x50, 0x21, 0x00, 0x00, 0x1e};
    memcpy(&e[54], full ? hd : small, 18);
    for (int i = 72; i < 126; i += 18) e[i + 3] = 0x10;
    const uint8_t fast[18] = {0xb3, 0x7d, 0x80, 0x6a, 0x70, 0x38, 0x17, 0x40, 0x2c, 0x20, 0x35, 0x00, 0x56, 0x50, 0x21, 0x00, 0x00, 0x1e};      // 1080p144 as the iiyama PL2470H has it over HDMI
    if (at144) memcpy(&e[72], fast, 18);
    unsigned sum = 0; for (int i = 0; i < 127; i++) sum += e[i];
    e[127] = static_cast<uint8_t>(256 - sum % 256);
    return e;
}

int main() {
    {
        Card c; const auto start = c.r;
        const Run r = run(c, plain, train_ok);
        assert(r.out.at("tries") == 1 && r.out.at("lanes01") == 0x77 && r.out.at("lanes23") == 0x77 && r.out.at("align") == 1 && r.out.at("rate") == 0x14);
        assert(r.out.at("lane_count") == 4 && !r.out.at("changed") && r.out.at("hdmi_frames") >= 1);
        assert(c.actions.front() == 1 && c.actions.back() == 0 && !(c.r[B1 + 0xa4] & 1));
        for (const auto &x : start) if (!c.written.count(x.first) && x.first != B2 + 0x1d7) assert(c.r[x.first] == x.second);
        printf("dual_train_test: one try holds the display lock for %llu ms\n", static_cast<unsigned long long>(r.longest / 1000));
        assert(r.longest < 100000);                                                         // with the pauses of dpStep it is over two seconds
    }
    { Card c; c.fail_tries = 2; const Run r = run(c, plain, train_ok); assert(r.out.at("tries") == 3 && r.longest < 400000 && !(c.r[B1 + 0xa4] & 1)); }
    { Card c; c.fail_tries = 9; const Run r = run(c, plain, train_no_lock); assert(r.out.at("tries") == 4 && !(c.r[B1 + 0xa4] & 1)); }
    {   // The monitor puts off the first answer of the equalisation, as in the Linux run: the same try goes on, at the same drive, and each deferral costs milliseconds.
        Card c; c.defer = 1; const Run r = run(c, plain, train_ok);
        assert(r.out.at("tries") == 1 && c.deferred == 1 && r.defers == 1 && r.train.at("defers") == 1 && r.train.at("eq_tries") == 2 && c.trains == 1 && r.longest < 100000);
        Card d; d.defer = 7; const Run s = run(d, plain, train_ok); assert(s.out.at("tries") == 1 && d.deferred == 7 && d.trains == 1);
        Card e; e.defer = 1 << 30; const Run t = run(e, plain, train_no_lock);       // for ever: ends, and holds the lock for less than a third of a second
        assert(t.out.at("tries") == 4 && !(e.r[B1 + 0xa4] & 1) && t.longest < 300000);
        Card f; f.no_sink = true; const Run u = run(f, plain, train_no_dpcd); assert(!u.defers);       // a monitor that is not there is not asked again
    }
    // The desktop was on the other DisplayPort connector earlier in this boot.
    { Card c; run(c, [](RedNaviProbe &p) { p.dpPath = p.pathBefore = &p.board->dp_other; }, train_ok); }
    // Refused without a write or a command.
    const auto refused = [](Card c, auto setup, Train want) { const Run r = run(c, setup, want); assert(c.written.empty() && c.actions.empty() && r.out.at("tries") == 1); };
    refused({}, [](RedNaviProbe &p) { p.dmubUp = false; }, train_dmcub_down);
    refused({}, [](RedNaviProbe &p) { p.dmubTimeouts = 1; }, train_dmcub_failed_before);
    refused({}, [](RedNaviProbe &p) { p.props.insert("dp-tx-fail"); }, train_dmcub_failed_before);
    refused({}, [](RedNaviProbe &p) { p.hdmiPipe = false; }, train_not_on_hdmi);
    refused({}, [](RedNaviProbe &p) { p.hdmiModeset = false; }, train_not_on_hdmi);
    refused({}, [](RedNaviProbe &p) { p.dpActive = true; }, train_not_on_hdmi);
    refused({}, [](RedNaviProbe &p) { p.hdmiRelink = true; }, train_not_on_hdmi);
    refused({}, [](RedNaviProbe &p) { p.hdmiLost = true; }, train_not_on_hdmi);
    { Card c; c.r[B2 + 0x1f14] = 0; refused(c, plain, train_not_on_hdmi); }
    { Card c; c.r[B1 + 0xa3] = 0x300; refused(c, plain, train_hdmi_not_clocked); }
    { Card c; c.r[B2 + 0x1f34] = 0; refused(c, plain, train_no_monitor); }
    { Card c; c.r[B1 + 0xa4] = 0x401; refused(c, plain, train_phy_in_use); }
    refused({}, [](RedNaviProbe &p) { p.hdmiLink.phy = 4; }, train_same_phy);
    // Failures on the way.
    { Card c; c.no_sink = true; run(c, plain, train_no_dpcd); assert(c.actions.empty()); }
    { Card c; c.stop_at_action = 1; run(c, plain, train_transmitter); assert(c.actions.size() == 1); }      // not one command more
    { Card c; c.stop_at_action = 11; run(c, plain, train_transmitter); assert(c.actions.size() == 2 && c.us < 2500000); }      // stops in the middle: one time-out, not one for each lane and try
    { Card c; c.no_symclk = true; run(c, plain, train_no_lock); }                          // the card stops the test on a DIG4 access
    { Card c; c.stop_at_action = 0; run(c, plain, train_transmitter_off); }
    { Card c; c.stuck_on = true; const Run r = run(c, plain, train_transmitter_off); assert(r.out.at("tries") == 1); }
    { Card c; c.disturbs_hdmi = true; const Run r = run(c, plain, train_primary_changed); assert(r.out.at("changed") == 9 && r.out.at("tries") == 1 && !(c.r[B1 + 0xa4] & 1)); }
    { Card c; c.hdmi_stops = true; run(c, plain, train_primary_stopped); }
    { Card c; c.fail_tries = 1; c.hdmi_unplugged_after_try = true; const Run r = run(c, plain, train_not_on_hdmi); assert(r.out.at("tries") == 2 && c.trains == 1); }

    // The picture.
    const auto show = [](Card &c, auto setup, uint32_t want, Picture expect) {
        static RedNaviProbe *p = nullptr;
        delete p;
        p = new RedNaviProbe(c);
        now = p;
        c.allow_picture();
        setup(*p);
        const IOReturn rc = p->dualPicture(want);
        auto &out = p->shown["dual-picture"];
        if (out["result"] != expect) fprintf(stderr, "picture %u, wanted %u\n", out["result"], expect);
        assert(out["result"] == expect && (rc == kIOReturnSuccess) == (expect == picture_ok) && out["head"] == p->head2);
        assert((p->head2 != head2_off) == (p->dual.second == dp1));
        return p;
    };
    const auto poll = [](RedNaviProbe *p, uint32_t levels, int times) { while (times--) p->hdmiHotplug(levels); };
    constexpr uint32_t both = 0x11, hdmi_only = 0x01, dp_only = 0x10;
    {   // Pattern, image, off, and on again.
        Card c; RedNaviProbe *p = show(c, plain, 1, picture_ok);
        assert(p->head2 == head2_pipe && c.video1() && !c.plane_seen && c.r[B2 + 0x18ae] == 0x661001 && c.actions.back() != 0);
        assert(!c.written.count(B2 + 0x4fc));
        for (uint32_t i = 0; i < 36; i++) assert(!c.written.count(B2 + 0x4fe + i));         // no memory is read, so nothing of it changes
        const size_t sent = c.actions.size();
        assert(p->dualPicture(2) == kIOReturnSuccess && p->head2 == head2_plane && c.plane1() && c.video1() && c.actions.size() == sent);      // no second training
        assert(p->dualPicture(1) == kIOReturnSuccess && p->head2 == head2_plane);           // asked for less: stays
        assert(p->dualTrain() == kIOReturnError && p->shown["dual-train"]["result"] == train_phy_in_use && p->head2 == head2_plane);
        printf("dual_train_test: a picture holds the display lock for at most %llu ms at a time\n", static_cast<unsigned long long>(p->longest / 1000));
        assert(p->longest < 250000);
        assert(p->dualPicture(0) == kIOReturnSuccess && p->head2 == head2_off && p->dual.second == no_connector && !(c.r[B1 + 0xa4] & 1));
        c.assert_off();
        const size_t after = c.actions.size();
        assert(p->dualPicture(0) == kIOReturnSuccess && c.actions.size() == after);         // nothing up: nothing sent
        assert(p->dualPicture(2) == kIOReturnSuccess && c.plane1());
    }
    const auto on_dp2 = [](Card &c) { c.port = {3, 0, 4, 19, 4, 0}; c.r[B1 + 0xa0] = 0x400; c.r[B2 + 0x1f34] = 0; c.r[B2 + 0x1f2c] = 0x12; c.r[B2 + 0x28dc] = 0; c.r[B2 + 0x291d] = 0xf000; };
    // Pipe 1 ends up as Linux left it, register by register. On DP-2 Linux wrote the same values one block down (2026-12-28, 144 and 165 Hz), but for the route in DIG_BE_CNTL.
    for (const bool other : {false, true}) for (const uint32_t hz : {60u, 144u, 165u}) {
        Card c; if (other) on_dp2(c);
        static RedNaviProbe *q; q = new RedNaviProbe(c); now = q; c.allow_picture(); c.defer = 1; if (hz != 60) q->at(hz);
        if (other) { q->dualDp2 = true; IOLockLock(q->modeLock); q->dualChoose(0x09); IOLockUnlock(q->modeLock); }
        assert(q->dualPicture(2) == kIOReturnSuccess && q->dual.second == (other ? dp2 : dp1));
        std::map<uint32_t, uint32_t> meant = {{0x2512, hz == 60 ? 0x2333 : hz == 144 ? 0x4d32 : 0x5a4d},      // HBR2 here; Linux took RBR, HBR and HBR2
            {0x250c, 0x100201}, {0x6e6, static_cast<uint32_t>(kRNHighVramOff)}, {0x6e7, 0x80}, {0x1bc1, 0x1201}, {0x252b, 0}};     // 0x252b: no audio
        if (hz != 60) meant[0x189b] = 0x60c900;                                             // dither as in the capture of 60 Hz: follows a property of the connector
        const std::set<uint32_t> left = {0x4bb, 0x4bc, 0x6f8, 0x6fb, 0x1bba, 0x1be3, 0x1be6, 0x1c09, 0x24b0, 0x2531, 0x2535,     // DET, interrupts, audio
            0x2508, 0x250b, 0x250f, 0x2517, 0x2518, 0x251d, 0x251e};                        // the training's own, checked by the lock it reached
        std::ifstream in(hz == 60 ? "tests/fixtures/pipe1_747e.tsv" : hz == 144 ? "tests/fixtures/pipe1_747e_144.tsv" : "tests/fixtures/pipe1_747e_165.tsv");
        std::string line;
        unsigned compared = 0, different = 0;
        while (std::getline(in, line)) {
            unsigned base, dword, value;
            if (sscanf(line.c_str(), "%u\t0x%x\t0x%x", &base, &dword, &value) != 3 || (base == 2 && left.count(dword))) continue;
            const bool dig = base == 2 && dword >= 0x248b && dword < 0x258b;
            const uint32_t d = dig ? c.S(dword) : (base == 1 ? B1 : base == 2 ? B2 : B3) + dword;
            if (other && base == 2 && dword == 0x24b1) value = 0x30000100;
            if (Card::watermark(d)) { if (c.r[d] < value) { fprintf(stderr, "%u Hz watermark 0x%x: %x, Linux %x\n", hz, dword, c.r[d], value); different++; } continue; }
            if (base == 1 && (dword == 0x64 || dword == 0xb6)) continue;                    // shared with HDMI, checked above and by the card
            if (base == 1 && dword == 0x84 && hz != 60) value = 0xd010;                     // a running counter and pipe 0's own bit 7
            if (base == 1 && dword == 0x9a) value = 0xff00ff;                               // the pixel pipe at the full rate, never slower than Linux
            if (base == 2 && meant.count(dword)) value = meant.at(dword);
            if (c.r[d] != value || !c.written.count(d)) { fprintf(stderr, "%u Hz, base %u 0x%x: %x, Linux %x\n", hz, base, dword, c.r[d], value); different++; }
            compared++;
        }
        assert(compared > 140 && !different);
        now->dualPicture(0);
        assert(now->head2 == head2_off && !(c.r[B2 + 0x52f] >> 31) && c.r[B2 + 0x52f] == c.of(2, 0x52f));
        c.assert_off();
        printf("dual_train_test: %u registers of the second pipe as in Linux at %u Hz on DP-%u\n", compared, hz, other ? 2u : 1u);
        delete q;
    }
    // A rate that cannot run takes the link down again and touches neither pipe nor clock.
    const auto no_rate = [&show](auto setup, Picture expect) {
        Card c; RedNaviProbe *p = show(c, setup, 2, expect);
        assert(p->head2 == head2_off && !c.plane_seen && !c.written.count(B2 + 0x1baa) && c.r[B1 + 0x64] == 0x54195454 && !(c.r[B1 + 0xa4] & 1)); c.assert_off();
    };
    no_rate([](RedNaviProbe &p) { p.at(144); p.smu_dead = true; }, picture_smu_silent);
    no_rate([](RedNaviProbe &p) { p.at(165); p.card.capture = p.head2Capture = &rate(144)->capture; }, picture_rate);
    no_rate([](RedNaviProbe &p) { p.at(144); p.head2Capture = nullptr; }, picture_rate);
    no_rate([](RedNaviProbe &p) { p.at(165); p.card.dpcd[2] = 0xc2; }, picture_rate);       // two lanes carry 144 Hz and not 165
    { Card c; show(c, [](RedNaviProbe &p) { p.at(144); p.card.dpcd[2] = 0xc2; }, 2, picture_ok); }
    // Refused without a write.
    const auto no_start = [&show](auto setup, uint32_t want, Picture expect) {
        Card c; RedNaviProbe *p = show(c, setup, want, expect); assert(c.written.empty() && c.actions.empty() && p->head2 == head2_off);
    };
    no_start([](RedNaviProbe &p) { p.selMode.pclk_khz = 325670; }, 1, picture_mode);
    no_start([](RedNaviProbe &p) { p.selMode.vactive = 1200; }, 2, picture_mode);
    no_start([](RedNaviProbe &p) { p.uclkLocked = false; }, 2, picture_memory_clock);
    no_start([](RedNaviProbe &p) { p.image_ok = false; }, 2, picture_no_image);
    no_start([](RedNaviProbe &p) { p.stage.heads[0].front = 3; }, 2, picture_no_image);        // HDMI is still on a surface of the pool for two
    no_start([](RedNaviProbe &p) { p.dmubTimeouts = 1; }, 1, picture_no_link);
    {   // Taking the second head down takes it out of the staged frames too.
        Card c; RedNaviProbe *p = show(c, [](RedNaviProbe &q) { q.stage.heads[1].on = true; q.stage.heads[1].front = 3; }, 2, picture_ok);
        assert(p->stage.heads[1].on && p->dualPicture(0) == kIOReturnSuccess && !p->stage.heads[1].on && p->stage.heads[0].on);
    }
    no_start([](RedNaviProbe &p) { p.dpActive = true; }, 1, picture_not_admitted);     // DP-1 first: HDMI would be the second head, and none answers
    {   // The SMU already owes an answer: no plane, and the pipe that ran for it goes too.
        Card c; RedNaviProbe *p = show(c, [](RedNaviProbe &q) { q.smuSilent = true; }, 2, picture_smu_silent);
        assert(p->head2 == head2_off && !c.plane_seen && !c.written.count(B2 + 0x4fc)); c.assert_off();
    }
    {   // HDMI had the force on already: it stays on.
        Card c; RedNaviProbe *p = show(c, [&c](RedNaviProbe &) { c.shared[B2 + 0x4fc] = c.r[B2 + 0x4fc] = 0x1030; }, 2, picture_ok);
        assert(p->dualPicture(0) == kIOReturnSuccess && c.r[B2 + 0x4fc] == 0x1030); c.assert_off();
    }
    {   // Bit 1 changes while the picture is up: only the two bits are put back.
        Card c; RedNaviProbe *p = show(c, plain, 2, picture_ok);
        c.r[B2 + 0x4fc] &= ~2u; assert(p->dualPicture(0) == kIOReturnSuccess && c.r[B2 + 0x4fc] == 0x1000);
    }
    // Failures on the way take everything down.
    const auto fails = [&show](auto spoil, uint32_t want, Picture expect) {
        Card c; spoil(c); RedNaviProbe *p = show(c, plain, want, expect);
        assert(p->head2 == head2_off && !(c.r[B1 + 0xa4] & 1)); c.assert_off();
    };
    fails([](Card &c) { c.fail_tries = 9; }, 1, picture_no_link);
    fails([](Card &c) { c.disturbs_hdmi = true; }, 1, picture_no_link);
    fails([](Card &c) { c.no_timing = true; }, 1, picture_no_timing);
    fails([](Card &c) { c.no_video = true; }, 1, picture_no_video);
    fails([](Card &c) { c.frozen = true; }, 1, picture_no_frames);
    fails([](Card &c) { c.underflow = true; }, 2, picture_underflow);
    fails([](Card &c) { c.plane_changes_hdmi = true; }, 2, picture_primary_changed);
    {   // The buffers cannot carry a second plane: the pipe that already ran goes too.
        Card c; RedNaviProbe *p = show(c, plain, 1, picture_ok);
        c.r[B2 + 0x4bc] = 0;
        assert(p->dualPicture(2) == kIOReturnError && p->shown["dual-picture"]["result"] == picture_not_admitted && p->head2 == head2_off);
        c.assert_off(); assert(!c.plane_seen);
    }
    { Card c; c.no_sync = true; RedNaviProbe *p = show(c, plain, 1, picture_no_sync); assert(p->head2 == head2_pipe && c.video1()); }       // left on, to be looked at
    {   // The DMCUB stands when it is taken down: the rest still goes, the watermarks come back, and no second command is sent.
        Card c; RedNaviProbe *p = show(c, plain, 2, picture_ok);
        c.dead_mailbox = true;
        const size_t sent = c.actions.size();
        assert(p->dualPicture(0) == kIOReturnSuccess && p->head2 == head2_off && c.actions.size() == sent + 1);
        c.assert_off();
        assert(p->dualPicture(1) == kIOReturnError && c.actions.size() == sent + 1);
    }
    {   // The symbol clock is gone behind the driver's back: DIG4 is left alone (the card stops the test otherwise).
        Card c; RedNaviProbe *p = show(c, plain, 2, picture_ok);
        c.r[B1 + 0xa4] &= ~1u; c.r[B2 + 0x250c] = 0;
        assert(p->dualPicture(0) == kIOReturnSuccess && p->head2 == head2_off); c.assert_off();
    }
    {   // The second head on the other DisplayPort connector: PHY 0, hot plug pin 3, AUX 3, DIG0. The card refuses DIG4, PHY 4 and AUX 4 here.
        Card c;
        c.port = {3, 0, 4, 19, 4, 0};
        c.r[B1 + 0xa0] = 0x400; c.r[B2 + 0x1f2c] = 0x12; c.r[B2 + 0x28dc] = 0; c.r[B2 + 0x291d] = 0xf000;
        static RedNaviProbe *q;
        q = new RedNaviProbe(c); now = q; c.allow_picture();
        q->head2Path = &q->board->dp_other;
        assert(q->dualPicture(2) == kIOReturnSuccess && q->head2 == head2_plane && c.plane1() && c.video1());
        assert(q->dual.second == dp2 && c.r[c.S(0x24b1)] == 0x30000100 && !c.written.count(B2 + 0x248b) && !(c.r[B1 + 0xa4] & 1));
        assert(q->head2Pin() == hpd_pin[dp2] && primary_levels(q->dual, 0x19) == 0x11);       // hidden from the primary: pin 3, not DP-1's pin 4
        { static int call; q->headCall = &call; q->headAuto = {}; q->dualAuto(0x09); assert(!q->headAuto.away); q->dualAuto(0x11); assert(q->headAuto.away == 1); }      // the automatic start watches pin 3
        q->hdmiHotplug(0x09); q->hdmiHotplug(0x09); assert(q->head2);                        // HDMI's and its own pin up: stays
        q->hdmiHotplug(0x11); q->hdmiHotplug(0x11); assert(!q->head2);                       // DP-1's pin is not this connector's: gone
        assert(!(c.r[B1 + 0xa0] & 1)); c.assert_off();
        delete q;
    }
    {   // DP-1 first, HDMI as the second head, by the root command: pattern, then the plane, and off.
        static const auto first = [](RedNaviProbe &q) {
            q.card.tmds = true; q.dpActive = true; q.monitor = edidOf(true);
            q.card.r[B2 + 0x23b1] = 0; q.card.r[B1 + 0xa3] = 0; q.card.r[B2 + 0x24b1] = 0x40001000; q.card.r[B2 + 0x24b2] = 0x101; q.card.r[B1 + 0xa4] = 0x401;
        };
        const auto start = [&](Card &c, uint32_t want, Picture expect, const std::function<void(RedNaviProbe &)> &more = {}) {
            static RedNaviProbe *q; q = new RedNaviProbe(c); now = q; c.allow_picture(); first(*q); if (more) more(*q);
            const bool ok = q->dualPicture(want) == kIOReturnSuccess;
            if (q->shown["dual-picture"]["result"] != expect) fprintf(stderr, "hdmi head: result %u, wanted %u\n", q->shown["dual-picture"]["result"], expect);
            assert(q->shown["dual-picture"]["result"] == expect && ok == (expect == picture_ok));
            return q;
        };
        {
            Card c; RedNaviProbe *q = start(c, 1, picture_ok);
            assert(q->head2 == head2_pipe && c.hdmi1() && q->dual.second == hdmi_a4 && q->head2Pin() == 0 && c.r[B1 + 0x6f] == (0xdb6 & ~0x38u) + 0x30u);
            assert((c.sent == std::vector<std::pair<int, int>>{{2, 1}, {0, 1}, {1, 1}}) && !c.written.count(B1 + 0x85) && c.actions.empty());
            assert(q->dualPicture(2) == kIOReturnSuccess && q->head2 == head2_plane && c.plane1() && c.hdmi1());
            q->hdmiHotplug(0x11); q->hdmiHotplug(0x11); assert(q->head2);                              // both pins up: stays
            assert(q->dualPicture(0) == kIOReturnSuccess && q->head2 == head2_off && !q->head2Tmds);
            assert((c.sent == std::vector<std::pair<int, int>>{{2, 1}, {0, 1}, {1, 1}, {1, 0}, {2, 0}}) && !(c.r[B2 + 0x23b1] & 0x7f00)); c.assert_off();
        }
        {   // DP-1 first at 144 Hz: the display clock goes up before the second timing generator runs.
            Card c; c.fast = true; RedNaviProbe *q = start(c, 2, picture_ok, [](RedNaviProbe &p) { p.selMode = rn_dual::mode_144; });
            assert(c.r[B1 + 0x64] == 0x33193333 && c.hdmi1() && c.plane1()); assert(q->dualPicture(0) == kIOReturnSuccess); c.assert_off();
        }
        {   // The DMCUB stands on the pixel clock: nothing further is built.
            Card c; c.dead_pll = true; RedNaviProbe *q = start(c, 2, picture_no_timing);
            assert(!q->head2 && c.sent == (std::vector<std::pair<int, int>>{{2, 1}}) && !c.written.count(B2 + 0x238b)); c.assert_off();
        }
        {   // The HDMI symbol clock is gone behind the driver's back: its stream block is left alone.
            Card c; RedNaviProbe *q = start(c, 2, picture_ok);
            c.r[B1 + 0xa3] &= ~1u; c.written.clear();
            assert(q->dualPicture(0) == kIOReturnSuccess && !c.written.count(B2 + 0x2391) && !c.written.count(B2 + 0x23b1));
        }
        {   // DP-1's cable out: the HDMI head goes before the first screen's link is touched.
            Card c; RedNaviProbe *q = start(c, 2, picture_ok);
            for (int i = 0; i < 8; i++) q->hdmiHotplug(0x01);
            assert(!q->head2 && !q->dpActive); c.assert_off();
        }
        {   // HDMI's own cable out: gone after two polls.
            Card c; RedNaviProbe *q = start(c, 2, picture_ok);
            q->hdmiHotplug(0x10); assert(q->head2); q->hdmiHotplug(0x10); assert(!q->head2 && q->dpActive); c.assert_off();
        }
        for (int fault : {0, 1, 2}) {   // no timing, a FIFO error, a primary that changes: all of it goes again
            Card c; c.no_pll = fault == 0; c.no_video = fault == 1; c.plane_changes_hdmi = fault == 2;
            RedNaviProbe *q = start(c, 2, fault == 0 ? picture_no_timing : fault == 1 ? picture_no_video : picture_primary_changed);
            assert(q->head2 == head2_off && !q->head2Tmds); c.assert_off();
            assert(c.sent.back() == std::make_pair(2, 0));
        }
        {   // The DMCUB stands on ENABLE: not one more command.
            Card c; c.stop_at_action = 1; RedNaviProbe *q = start(c, 2, picture_no_video);
            assert(q->head2 == head2_off && c.sent.back() == std::make_pair(1, 1)); c.assert_off();
        }
        {   // Only by the hand-typed command: a desktop start with DP-1 first does not reach for HDMI.
            Card c; static RedNaviProbe *q; q = new RedNaviProbe(c); now = q; c.allow_picture(); first(*q);
            assert(q->dualPicture(2, true) == kIOReturnError && !q->head2 && !q->head2Tmds && c.sent.empty() && c.written.empty());
        }
        {   // Refused without a write: the first screen at another rate, or an HDMI monitor without 1080p60.
            Card c; RedNaviProbe *q = start(c, 2, picture_not_admitted, [](RedNaviProbe &p) { p.selMode.pclk_khz = 380000; });
            assert(!q->head2 && c.written.empty() && c.sent.empty());
            Card d; RedNaviProbe *e = start(d, 2, picture_not_admitted, [](RedNaviProbe &p) { p.monitor.assign(128, 0); });
            assert(!e->head2 && d.written.empty() && d.sent.empty());
        }
    }
    {   // rednavi_dp_first: HDMI is the second desktop. It starts, follows HDMI's cable, and when DP-1 goes HDMI gets the first pipe at 60 Hz.
        static const auto ready = [](RedNaviProbe &q) {
            q.card.tmds = true; q.card.fast = true; q.dpActive = true; q.dpFirst = true; q.hdmiRelink = true; q.hdmiLost = true; q.selMode = rn_dual::mode_144;
            q.monitor = edidOf(true);
            {   // a monitor that also offers 144 Hz: beside DP-1 it is still 60 only
                const uint8_t d[18] = {0x37, 0x7f, 0x80, 0x88, 0x70, 0x38, 0x14, 0x40, 0x18, 0x20, 0x35, 0x00, 0x56, 0x50, 0x21, 0x00, 0x00, 0x1e};
                memcpy(&q.monitor[72], d, 18); unsigned sum = 0; for (int i = 0; i < 127; i++) sum += q.monitor[i]; q.monitor[127] = static_cast<uint8_t>(256 - sum % 256);
            } q.headAuto.want = q.headAuto.arrived = true;
            q.card.r[B2 + 0x23b1] = 0; q.card.r[B1 + 0xa3] = 0; q.card.r[B2 + 0x24b1] = 0x40001000; q.card.r[B2 + 0x24b2] = 0x101; q.card.r[B1 + 0xa4] = 0x401;
        };
        Card c; static RedNaviProbe *q; static int call; q = new RedNaviProbe(c); now = q; c.allow_picture(); ready(*q); q->headCall = &call;
        assert(q->dualDesktopStart() == kIOReturnSuccess && q->head2 == head2_plane && q->head2Tmds && c.hdmi1() && q->is_connected && q->theHead.edid == q->monitor);
        assert(q->headRates == 1 && q->image_black);
        q->hdmiHotplug(0x10); q->hdmiHotplug(0x10); assert(!q->head2 && !q->is_connected && q->dpActive); c.assert_off();
        // HDMI back: the automatic start, watching HDMI's pin and not DP-1's.
        call = 0; q->headAuto.tries = 0;
        for (int i = 0; i < 30; i++) q->dualAuto(0x10); assert(!call);
        for (int i = 0; i < 30 && !call; i++) q->dualAuto(0x11); assert(call == 1);
        assert(q->dualDesktopStart() == kIOReturnSuccess && q->head2 == head2_plane && q->head2Tmds);
        for (int i = 0; i < 8; i++) q->hdmiHotplug(0x01);
        assert(!q->head2 && !q->dpActive && !q->is_connected && rn_dual::same_timing(q->selMode, rn_dual::mode_60)); c.assert_off();
        assert(q->sets == 2 && q->firstEdid == q->monitor);      // the first screen is HDMI's now, and says so
        delete q;
    }
    {   // Every order of plugging and unplugging, four steps deep, both HDMI connectors: with both monitors there, DP-1 has the first pipe at its rate and HDMI is the second desktop;
        // one monitor alone has the first pipe; a rate chosen for DP-1 stays through a replug.
        enum : uint32_t { dp = 0x10, port0 = 0x01, port2 = 0x04 };
        const uint32_t states[] = {dp | port0, dp | port2, dp, port0, port2, 0};
        static RedNaviProbe *q; static int call;
        const auto poll = [](uint32_t levels) {
            for (const uint32_t pin : {0u, 2u, 4u}) q->card.r[B2 + 0x1f14 + pin * 8] = levels >> pin & 1 ? 0xf12 : 0xf02;
            for (int i = 0; i < 80; i++) { q->hdmiHotplug(levels); q->dualAuto(levels); q->card.us += 500000; if (call) { call = 0; q->headWork(); } }
        };
        const auto check = [](uint32_t levels, uint32_t hz, int seq) {
            const bool hasDp = levels & dp, hasHdmi = levels & (port0 | port2), second = hasDp && hasHdmi;
            bool ok = q->stage.heads[1].on == second && q->is_connected == second && (q->head2 == rn_dual::head2_plane) == second && q->head2Tmds == second;
            if (hasDp) ok &= q->dpActive && q->selMode.refresh_hz == hz && q->firstEdid != q->monitor;
            else ok &= !q->dpActive && q->selMode.refresh_hz == 60;
            if (second) ok &= q->head2Pin() == (levels & port0 ? 0u : 2u) && q->theHead.edid == q->monitor;
            if (!ok) fprintf(stderr, "cables: sequence %d, pins %02x, wanted %u Hz: dp %d rate %u second %d pipe %u tmds %d connected %d first-is-dp %d\n", seq, levels, hz, q->dpActive, q->selMode.refresh_hz,
                             q->stage.heads[1].on, q->head2, q->head2Tmds, q->is_connected, q->firstEdid != q->monitor);
            assert(ok);
        };
        for (int seq = 0; seq < 6 * 6 * 6 * 6; seq++) {
            Card c; c.tmds = true; c.fast = true; q = new RedNaviProbe(c); now = q; c.allow_picture(); call = 0;
            q->dpActive = q->dpFirst = true; q->hdmiRelink = true; q->selMode = rn_dual::mode_144; q->dpFirstHz = 144; q->selIndex = 1;
            q->edidInfo.mode_count = 2; q->edidInfo.modes[0] = rn_dual::mode_60; q->edidInfo.modes[1] = rn_dual::mode_144;
            q->monitor = edidOf(true); q->dpMonitor = edidOf(false); q->headCall = &call; q->headAuto.want = q->headAuto.arrived = true;
            q->stepsShort = (seq / 6 + seq) % 2;                                                // both ways of a replug
            c.r[B2 + 0x23b1] = c.r[B2 + 0x21b1] = 0; c.r[B1 + 0xa3] = c.r[B1 + 0xa1] = 0; c.r[B2 + 0x24b1] = 0x40001000; c.r[B2 + 0x24b2] = 0x101; c.r[B1 + 0xa4] = 0x401;
            uint32_t hz = 144;
            poll(dp | port0); check(dp | port0, hz, seq);
            for (int step = 0, rest = seq; step < 4; step++, rest /= 6) {
                const uint32_t levels = states[rest % 6];
                poll(levels);
                if (levels) check(levels, hz, seq);
                if (step == 1 && (levels & dp)) {      // the menu, with and without the second desktop
                    hz = seq & 1 ? 60 : 144;
                    q->lock.held = false;
                    assert(q->setModeLive(hz == 60 ? 0 : 1) == kIOReturnSuccess);
                    check(levels, hz, seq);
                }
            }
            delete q;
        }
    }
    {   // The machine starts on HDMI and DisplayPort comes later, with rednavi_dp_first=1 (ran on 2026-12-30 without this: DisplayPort alone, with HDMI's list, and the other HDMI monitor dark).
        enum : uint32_t { dp = 0x10, port0 = 0x01, port2 = 0x04 };
        static RedNaviProbe *q; static int call; static std::vector<uint8_t> dpEdid;
        {   // A DisplayPort monitor with the three rates: synthetic.
            dpEdid = edidOf(true); const auto dtd = [](int at, const rn_mode &m) {
                const uint32_t c = m.pclk_khz / 10, hb = m.htotal - m.hactive, vb = m.vtotal - m.vactive;
                const uint8_t d[18] = {uint8_t(c), uint8_t(c >> 8), 0x80, uint8_t(hb), uint8_t(0x70 | hb >> 8), 0x38, uint8_t(vb), uint8_t(0x40 | vb >> 8), uint8_t(m.hfp), uint8_t(m.hsync), uint8_t((m.vfp & 15) << 4 | (m.vsync & 15)),
                    uint8_t((m.hfp >> 8) << 6 | (m.hsync >> 8) << 4 | (m.vfp >> 4) << 2 | m.vsync >> 4), 0x56, 0x50, 0x21, 0, 0, uint8_t(0x18 | m.vsync_pos << 2 | m.hsync_pos << 1)};
                memcpy(&dpEdid[static_cast<size_t>(at)], d, 18); };
            dtd(72, rn_dual::mode_144); dtd(90, rn_dual::mode_165); dpEdid[8] ^= 1;
            unsigned sum = 0; for (int i = 0; i < 127; i++) sum += dpEdid[i];
            dpEdid[127] = static_cast<uint8_t>(256 - sum % 256);
            static rn_edid_info i; assert(!rn_edid_parse(dpEdid.data(), dpEdid.size(), &i) && i.mode_count == 3 && same_timing(i.modes[1], mode_144) && same_timing(i.modes[2], mode_165));
        }
        const auto poll = [](uint32_t levels, int times = 80) {
            for (const uint32_t pin : {0u, 1u, 2u, 3u, 4u}) q->card.r[B2 + 0x1f14 + pin * 8] = levels >> pin & 1 ? 0xf12 : 0xf02;
            for (int i = 0; i < times; i++) { q->hdmiHotplug(levels); q->card.fast = q->selMode.refresh_hz > 60; q->dualAuto(levels); q->card.us += 500000;
                if (call) { call = 0; if (!q->head2) { const bool dp165 = !q->dpActive && (levels & dp); q->card.tmds = !dp165; q->card.mode = dp165 ? mode_165 : mode_60; q->card.capture = dp165 ? &rate(165)->capture : nullptr; } q->headWork(); } }
        };
        const auto begin = [&](Card &c) {
            c.tmds = true; q = new RedNaviProbe(c); now = q; c.allow_picture(); call = 0; q->board = &q->theBoard;
            q->dualHdmi = q->hdmiFast = q->rateList = q->dpFirstAsk = q->stepsShort = q->headMenu = true; q->hdmiLink = {1, 1, 2}; q->head2Mode = rate(165)->mode; q->head2Capture = &rate(165)->capture;
            q->monitor = edidOf(true, true); q->dpMonitor = dpEdid; q->headCall = &call; q->headAuto.want = q->headAuto.arrived = true;
            assert(!rn_edid_parse(q->monitor.data(), q->monitor.size(), &q->edidInfo)); IOLockLock(q->modeLock); q->hdmiFirstMonitor(q->monitor.data(), 128, q->edidInfo); IOLockUnlock(q->modeLock);
            c.r[B2 + 0x23b1] = c.r[B2 + 0x21b1] = 0; c.r[B1 + 0xa3] = c.r[B1 + 0xa1] = 0;
            for (uint32_t k = 0; k < rn_dual::guard_count; k++) { const auto &g = rn_dual::guard_regs[k]; if (g.perPhy) for (uint32_t phy : {1u, 3u}) c.r.insert({(g.base == 1 ? B1 : B2) + g.dword + g.perPhy * phy, 0x101}); }
            q->wires();
        };
        const auto rates = [] { std::set<uint32_t> s; for (const ListMode &m : q->listOf(q->firstList)) if (m.w == 1920) s.insert(m.refresh); return s; };
        const auto onDp = [&](uint32_t hz) { return q->dpActive && q->dpFirst && q->firstEdid == q->dpMonitor && rates() == (std::set<uint32_t>{60, 144, 165}) && q->selMode.refresh_hz == hz && q->numbers["fb-current-mode"] == static_cast<uint64_t>(q->selIndex); };
        const auto onHdmi = [&] { return !q->dpActive && q->firstEdid == q->monitor && rates() == (std::set<uint32_t>{60, 144}); };
        const auto second = [] { return q->is_connected && q->stage.heads[1].on && q->head2 == head2_plane; };
        for (const bool fast : {false, true}) {      // as it was done: both on HDMI, the first one's cable out, DisplayPort in
            Card c; begin(c); poll(port0 | port2); assert(onHdmi() && second() && q->head2Tmds);
            c.fast = fast; if (fast) assert(q->setModeLive(0x1000 | 144) == kIOReturnSuccess);
            poll(port0, 4); poll(port0 | dp); assert(onDp(165) && second() && q->head2Tmds && q->head2Pin() == 0 && q->theHead.edid == q->monitor && q->hdmi_connected);
            c.us += 40000000; assert(q->setModeLive(1) == kIOReturnSuccess && onDp(144) && second()); poll(port0); assert(onHdmi() && !q->is_connected);      // and from then on like a start with it
            poll(port0 | dp); assert(onDp(144) && second()); poll(port0); poll(port0 | port2); assert(onHdmi() && second() && q->head2Tmds);
            delete q;
        }
        {   // Monitor data that does not come at first: asked again; never, or no 1080p60: DisplayPort as without this, and an end to it.
            Card c; begin(c); q->dpMonitor.assign(128, 0); poll(port2); poll(dp, 22); assert(q->dpActive && !q->dpFirst && q->dpAdoptTries); q->dpMonitor = dpEdid; q->dpAdoptTries = 1; poll(dp, 2); assert(onDp(165)); delete q;
            for (const bool none : {false, true}) { Card d; begin(d); if (none) q->dpMonitor.assign(128, 0); else q->dpMonitor = edidOf(false); poll(port2); poll(dp); assert(q->dpActive && !q->dpFirst && q->dpAdoptTries == 5 && !q->dp_rates.size()); poll(port2); assert(!q->dpActive); delete q; }
            Card e; begin(e); q->dpFirstAsk = false; poll(port2); poll(dp); assert(q->dpActive && !q->dpFirst); delete q;
        }
        for (const bool port1 : {false, true}) {      // The same into DP-2, and from there to DP-1 and back.
            Card c; begin(c); q->dualDp2 = true; const rn_dp_path *const two = &q->board->dp_other, *const one = &q->board->dp; const uint32_t dp2 = 1u << (two->hpd_sel - 1);
            const auto into = [&](const rn_dp_path *p) { poll(port0); assert(!q->dpActive && (second() || onHdmi())); c.port = *p; poll(port0 | (p == two ? dp2 : dp)); assert(onDp(165) && &q->dpNow() == p && second() && q->head2Tmds && q->hdmi_connected); };
            poll(port0 | port2); assert(onHdmi() && second()); into(port1 ? one : two); into(port1 ? two : one); into(port1 ? one : two); poll(port0); poll(port0 | port2); assert(onHdmi() && second()); delete q;
        }
        {   // The moment it takes the pipe, not a poll later, and nothing of the time before is left.
            Card c; begin(c); poll(port2); q->headAuto.tries = 3; q->headAuto.arrived = false; for (int i = 0; i < 80 && !q->dpActive; i++) { q->hdmiHotplug(dp); c.us += 500000; }
            assert(onDp(165) && !q->headMenu && q->headBootHz == 60 && same_timing(q->head2Mode, mode_60) && !q->head2Capture && !q->headAuto.tries && q->headAuto.arrived && !q->pairMode); delete q;
            // Given up on one monitor, not on the next. And never without the list of rates: the list would be another one.
            Card d; begin(d); q->dpMonitor = edidOf(false); poll(port2); poll(dp); assert(!q->dpFirst && q->dpAdoptTries == 5); poll(port2); q->dpMonitor = dpEdid; poll(dp); assert(onDp(165)); delete q;
            Card e; begin(e); q->rateList = false; poll(port2); poll(dp); assert(q->dpActive && !q->dpFirst && !q->dpAdoptTries); delete q;
        }
        {   // A picture that is down for a moment comes back on its own connector or not at all.
            const auto down = [&](uint32_t before, uint32_t after) {
                poll(before); assert(second()); IOLockLock(q->modeLock); q->headStarting = true; q->dualStop(true); IOLockUnlock(q->modeLock); assert(q->stage.heads[1].on && !q->head2);
                for (const uint32_t pin : {0u, 1u, 2u, 3u, 4u}) q->card.r[B2 + 0x1f14 + pin * 8] = after >> pin & 1 ? 0xf12 : 0xf02;
            };
            Card c; begin(c); down(port0 | port2, port2 | dp); assert(!q->headRelight() && !q->head2 && !q->is_connected && c.actions.empty()); delete q;      // not on DisplayPort
            Card d; begin(d); poll(port0 | port2); poll(port0); poll(port0 | dp); down(port0 | dp, port2 | dp); const size_t sent = d.sent.size(); assert(!q->headRelight() && !q->head2 && !q->is_connected && d.sent.size() == sent); delete q;      // not on the other HDMI
            Card e; begin(e); down(port0 | port2, port0 | port2); assert(q->headRelight() && second()); delete q;
            // Both HDMI cables change at once: the first is programmed without the second's desktop.
            Card f; begin(f); poll(port0 | port2); poll(port0, 1); poll(port2, 1); assert(!q->head2 || !q->headStarting); poll(port2); assert(!second() && onHdmi()); delete q;
        }
        {   // Every order from there, four steps deep: as many screens as monitors, two at most, and each list and name is the one of the monitor that has the pipe.
            const uint32_t states[] = {dp | port0, dp | port2, dp, port0, port2, port0 | port2}; unsigned dps = 0;
            for (int seq = 0; seq < 6 * 6 * 6 * 6; seq++) {
                Card c; begin(c); poll(port0 | port2);
                for (int step = 0, rest = seq; step < 4; step++, rest /= 6) {
                    const uint32_t levels = states[rest % 6]; poll(levels);
                    const bool first = q->dpActive ? levels & dp : levels >> q->hdmiLink.hpd & 1, two = second();       // two HDMI monitors, the first one's cable out: the other stays the second screen
                    const bool ok = q->is_connected == two && first + two == __builtin_popcount(levels) && (!first || (q->dpActive ? onDp(165) : onHdmi())) && (!two || q->theHead.edid == (q->head2Tmds ? q->monitor : q->dpMonitor)) && ((levels & dp) || !q->dpActive);
                    if (!ok) { fprintf(stderr, "from HDMI: sequence %d step %d pins %02x: dp %d first %d second %d hz %u tmds %d tries %u\n", seq, step, levels, q->dpActive, q->dpFirst, second(), q->selMode.refresh_hz, q->head2Tmds, q->dpAdoptTries); assert(false); }
                    dps += q->dpActive;
                }
                delete q;
            }
            assert(dps > 1000); puts("dual_train_test: 1296 orders of the cables after a start on HDMI");
        }
    }
    {   // Taking the first pipe back fails, or DP-1's monitor sees no stream: HDMI is built again at 60, its list still offers nothing faster, DP-1 comes as the second desktop, and the next replug tries again.
        static RedNaviProbe *q; static int call;
        const auto poll = [](uint32_t levels) {
            for (const uint32_t pin : {0u, 2u, 4u}) q->card.r[B2 + 0x1f14 + pin * 8] = levels >> pin & 1 ? 0xf12 : 0xf02;
            for (int i = 0; i < 80; i++) { q->hdmiHotplug(levels); q->dualAuto(levels); q->card.us += 500000; if (call) { call = 0; q->headWork(); } }
        };
        for (const bool quick : {false, true}) for (const bool dead : {false, true}) {
            Card c; c.tmds = true; c.fast = true; q = new RedNaviProbe(c); now = q; c.allow_picture(); call = 0;
            q->dpActive = q->dpFirst = true; q->hdmiRelink = true; q->selMode = rn_dual::mode_144; q->dpFirstHz = 144; q->selIndex = 1;
            q->edidInfo.mode_count = 2; q->edidInfo.modes[0] = rn_dual::mode_60; q->edidInfo.modes[1] = rn_dual::mode_144;
            q->monitor = edidOf(true); q->dpMonitor = edidOf(false); q->headCall = &call; q->headAuto.want = q->headAuto.arrived = true;
            c.r[B2 + 0x23b1] = 0; c.r[B1 + 0xa3] = 0; c.r[B2 + 0x24b1] = 0x40001000; c.r[B2 + 0x24b2] = 0x101; c.r[B1 + 0xa4] = 0x401;
            q->stepsShort = quick;
            poll(0x11); poll(0x01);
            assert(!q->dpActive && q->selMode.refresh_hz == 60 && q->selIndex == 0);      // DP-1 gone: the list position is the 60 Hz one
            q->lock.held = false; assert(q->setModeLive(1) == kIOReturnUnsupportedMode);
            // While taking the first pipe back is still to come, DP-1 is not started as the second desktop.
            call = 0; q->headAuto = {}; q->headAuto.want = q->headAuto.arrived = true; q->hdmiRelink = false;
            for (int i = 0; i < 40; i++) q->dualAuto(0x11);
            assert(!call);
            if (dead) { q->dpSinkSync = false; q->dp_fails = 9; } else q->probe_fails = true;
            const int sets = q->sets;
            poll(0x11);
            assert(q->dpFirst && q->dpFirstGaveUp && !q->dpActive && q->sets > sets && q->selMode.refresh_hz == 60);
            q->lock.held = false; assert(q->setModeLive(1) == kIOReturnUnsupportedMode);
            // Given up: DP-1 is offered as the second desktop, and nothing tries to take the first pipe again, whatever HDMI does meanwhile.
            const int moves = q->moves;
            call = 0; q->headAuto = {}; q->headAuto.want = q->headAuto.arrived = true; q->dpWaiting = nullptr; q->dpProbed = false;
            for (int i = 0; i < 40 && !call; i++) q->dualAuto(0x11);
            assert(call == 1); call = 0;
            for (int i = 0; i < 40; i++) q->hdmiHotplug(0x11);
            assert(q->moves == moves && !q->dpActive);
            poll(0x01); assert(!q->dpFirstGaveUp);
            q->dpSinkSync = true; q->dp_fails = 0; q->probe_fails = false; q->dp_rates.clear(); q->arrivals = 0; poll(0x11);
            assert(q->arrivals == quick && q->dp_rates.size() == (quick ? 0u : 1u));                  // straight to its rate: no mode change after the first picture
            assert(q->dpActive && !q->dpFirstGaveUp && q->selMode.refresh_hz == 144 && q->head2Tmds && q->stage.heads[1].on);
            delete q;
        }
    }
    {   // DP-1 comes back but shows nothing at 144 Hz: its picture at 60 is kept, HDMI is not needed.
        static RedNaviProbe *q; Card c; c.tmds = true; c.fast = true; q = new RedNaviProbe(c); now = q; c.allow_picture();
        q->dpFirst = q->stepsShort = true; q->dpSinkSync = false; q->dp_fails = 1; q->dpFirstHz = 144; q->selMode = rn_dual::mode_60; q->selIndex = 0;
        q->edidInfo.mode_count = 2; q->edidInfo.modes[0] = rn_dual::mode_60; q->edidInfo.modes[1] = rn_dual::mode_144; q->dpMonitor = edidOf(false);
        IOLockLock(q->modeLock); q->dpFirstRestore(&q->board->dp); IOLockUnlock(q->modeLock);
        assert(q->dpActive && !q->dpFirstGaveUp && !q->sets && q->arrivals == 1 && q->dp_rates.size() >= 2 && q->dp_rates[0] == 144 && q->dp_rates[1] == 60);
        delete q;
    }
    for (bool needsLongPauses : {false, true}) {
        // A single DP monitor comes back. An active pipe without sink sync must get to dpProgram's retry path.
        Card c;
        RedNaviProbe q(c);
        now = &q;
        q.headCall = nullptr;
        c.r[B2 + 0x05f3] = 0; // primary HUBP status read by dpProgram
        c.r[B2 + 0x1aca] = 0; // primary OPTC status
        q.stepsShort = q.modelPrimarySink = true;
        q.needsLongPauses = needsLongPauses;
        q.dpSinkSync = !needsLongPauses;
        q.selMode = rn_dual::mode_60;
        poll(&q, dp_only, 2);
        assert(q.dpActive && q.moves == 1 && q.dpSinkSync);
        assert(q.stepsLong == needsLongPauses && q.stepsRetried == needsLongPauses);
        const unsigned attempts = q.primaryAttempts;
        assert(needsLongPauses ? attempts > 1 : attempts == 0);
        poll(&q, dp_only, 4);
        assert(q.moves == 1 && q.primaryAttempts == attempts);
    }
    {   // The pause of a step: long until the poll runs, short after it, long again once a change needed it, none in a second-screen start.
        Card c; RedNaviProbe q(c); now = &q;
        const auto pause = [&] { const uint64_t t = c.us; q.dpStep("x"); return (c.us - t) / 1000; };
        assert(pause() == 150); q.stepsShort = true; assert(pause() == 5); q.stepsLong = true; assert(pause() == 150); q.dpQuick = true; assert(pause() == 0);
    }
    {   // The second screen: three seconds after a plug, one after the driver took it down itself, also when the desktop is not ready at first.
        const auto polls = [](bool soon, int blocked) {
            rn_dual::Auto a {}; a.want = a.arrived = true; a.soon = soon;
            int n = 1; while (!rn_dual::auto_step(a, true, false, n > blocked)) n++;
            assert(!a.soon); return n - blocked;
        };
        assert(polls(false, 0) == 6 && polls(true, 0) == 2 && polls(true, 5) == 2);
        rn_dual::Auto a {}; a.want = a.arrived = a.soon = true; rn_dual::auto_step(a, false, false, true); assert(!a.soon);
    }
    {   // A start of the HDMI head that stops before its pipe leaves no claim on the connector.
        static RedNaviProbe *q; Card c; c.tmds = true; c.fast = true; q = new RedNaviProbe(c); now = q; c.allow_picture();
        q->dpActive = q->dpFirst = true; q->head2Tmds = true; q->dual.second = rn_dual::hdmi_a4;
        IOLockLock(q->modeLock); q->dualStop(); IOLockUnlock(q->modeLock);
        assert(!q->head2Tmds && q->dual.second == rn_dual::no_connector); delete q;
    }
    // Cables.
    for (uint32_t want : {1u, 2u}) {
        Card c; RedNaviProbe *p = show(c, plain, want, picture_ok);
        poll(p, both, 5); assert(p->head2 && !p->moves && !p->sets);
        poll(p, hdmi_only, 1); poll(p, both, 1); poll(p, hdmi_only, 1); assert(p->head2);  // one missed poll is no unplug
        poll(p, hdmi_only, 1); assert(!p->head2 && !p->moves && !p->sets); c.assert_off();  // DP-1 out: HDMI is not reprogrammed
    }
    {   // HDMI out and back: the desktop does not move to DP-1, and the second head goes before HDMI is programmed again.
        Card c; RedNaviProbe *p = show(c, plain, 2, picture_ok);
        poll(p, dp_only, 10); assert(!p->moves && !p->sets && p->head2 == head2_plane);
        poll(p, both, 3); assert(p->sets >= 1 && !p->moves && !p->head2); c.assert_off();
    }
    {   // HDMI out with a monitor on the other DisplayPort connector: the desktop moves there, and the second head goes first (dpProbe checks).
        Card c; RedNaviProbe *p = show(c, plain, 2, picture_ok);
        poll(p, 0x18, 3); assert(p->moves == 1 && p->dpPath == &p->board->dp_other && !p->head2); c.assert_off();
    }
    {   // The desktop was on the other DisplayPort connector earlier: the commands still name DP-1 (the card checks), also for the way down.
        Card c; RedNaviProbe *p = show(c, [](RedNaviProbe &q) { q.dpPath = q.pathBefore = &q.board->dp_other; }, 2, picture_ok);
        assert(p->dualPicture(0) == kIOReturnSuccess && !(c.r[B1 + 0xa4] & 1)); c.assert_off();
    }
    {   // The DMCUB failed on another command while the picture was up: none is sent for the way down.
        Card c; RedNaviProbe *p = show(c, plain, 2, picture_ok);
        const size_t sent = c.actions.size();
        p->dmubTimeouts = 1;
        assert(p->dualPicture(0) == kIOReturnSuccess && p->head2 == head2_off && c.actions.size() == sent); c.assert_off();
    }
    {   // Another pixel rate divider for the other pipes: only OTG1's field changes (the card checks).
        Card c; c.r[B1 + 0x6f] = 0x0e4b; RedNaviProbe *p = show(c, plain, 1, picture_ok);
        assert(((c.r[B1 + 0x6f] >> 3) & 7) == 2 && p->dualPicture(0) == kIOReturnSuccess); c.assert_off();
    }
    {   // Both out, DP-1 back alone: no second head any more, so the desktop may move there as before.
        Card c; RedNaviProbe *p = show(c, plain, 1, picture_ok);
        poll(p, 0, 3); assert(!p->head2); poll(p, dp_only, 3); assert(p->moves == 1);
    }
    // The second desktop. The EDID says 1920x1080 at 148.5 MHz, or 1280x720.
    const auto edid = [](bool full) { return edidOf(full); };
    const auto checksum = [](std::vector<uint8_t> &e) { unsigned sum = 0; for (int i = 0; i < 127; i++) sum += e[i]; e[127] = static_cast<uint8_t>(256 - sum % 256); };
    const auto fast = [&checksum](std::vector<uint8_t> &e) {                                // 1920x1080 at 144 Hz as the PL2470H has it
        const uint8_t d[18] = {0x37, 0x7f, 0x80, 0x88, 0x70, 0x38, 0x14, 0x40, 0x18, 0x20, 0x35, 0x00, 0x56, 0x50, 0x21, 0x00, 0x00, 0x1e};
        memcpy(&e[72], d, 18); checksum(e);
    };
    const auto desktop = [&edid](Card &c, auto setup, Desktop expect) {
        static RedNaviProbe *p = nullptr;
        delete p;
        p = new RedNaviProbe(c); now = p;
        c.allow_picture();
        p->monitor = edid(true);
        setup(*p);
        const IOReturn rc = p->dualDesktop(true);
        const uint32_t result = p->shown["dual-desktop"]["result"];
        if (result != expect) fprintf(stderr, "desktop %u, wanted %u\n", result, expect);
        const bool ok = expect == desktop_ok;
        assert(result == expect && (rc == kIOReturnSuccess) == ok && !p->lock.held && p->is_connected == ok && p->stage.heads[1].on == ok && p->told == ok);
        return p;
    };
    {   // On, a second request changes nothing, off, on again.
        Card c; RedNaviProbe *p = desktop(c, plain, desktop_ok);
        assert(p->image_black && p->head2 == head2_plane && c.plane1() && c.video1() && p->theHead.edid == p->monitor && p->theHead.n["monitor-width-mm"] && p->theHead.n["monitor-height-mm"]);
        assert(p->stage.heads[1].front == 3 && p->stage.heads[1].prev == 3 && p->stage.heads[0].on && !p->stage.heads[0].front);
        const size_t sent = c.actions.size();
        assert(p->dualDesktop(true) == kIOReturnSuccess && c.actions.size() == sent && p->told == 1);
        // Its pointer is taken off with it, and only then are those registers touched.
        p->cursor[1].attrsDone = true; c.r[B2 + 0x754] = 0x3000201; c.r[B2 + 0xe5c] = 0x21;
        assert(p->dualDesktop(false) == kIOReturnSuccess && !p->is_connected && !p->stage.heads[1].on && c.r[B2 + 0x754] == 0x3000200 && c.r[B2 + 0xe5c] == 0x20 && !p->cursor[1].attrsDone);
        c.assert_off();
        assert(p->dualDesktop(true) == kIOReturnSuccess && p->is_connected && p->told == 2);
        // While it is on, HDMI takes no other mode, not even one with the same timing (3): programming it would take the second screen down. Afterwards any goes through.
        p->edidInfo.mode_count = 4; for (rn_mode &m : p->edidInfo.modes) m = p->selMode;
        p->edidInfo.modes[1].pclk_khz = 325670; p->edidInfo.modes[2].hactive = 1280;
        for (uint32_t i = 1; i < 4; i++) assert(p->setModeLive(i) == kIOReturnUnsupportedMode && !p->sets && p->selIndex == 0 && p->is_connected && !p->lock.held);
        assert(p->setModeLive(0) == kIOReturnSuccess && !p->sets && p->dualDesktop(false) == kIOReturnSuccess);
        assert(p->setModeLive(1) == kIOReturnSuccess && p->sets == 1 && p->selIndex == 1);
    }
    const auto no_desktop = [&desktop](auto setup, Desktop expect, bool untouched) {
        Card c; RedNaviProbe *p = desktop(c, setup, expect);
        assert(p->head2 == head2_off && (!untouched || (c.written.empty() && c.actions.empty()))); c.assert_off();
    };
    no_desktop([](RedNaviProbe &p) { p.pool = 5; }, desktop_no_plugin, true);              // no room for the second screen's surfaces
    no_desktop([](RedNaviProbe &p) { p.gpuDirect = false; }, desktop_no_plugin, true);      // no plug-in that draws
    no_desktop([](RedNaviProbe &p) { p.stagedQuarantine = true; }, desktop_no_plugin, true);
    no_desktop([](RedNaviProbe &p) { p.selMode.pclk_khz = 325670; }, desktop_no_picture, true);
    no_desktop([](RedNaviProbe &p) { p.edid_fails = 3; }, desktop_no_edid, false);
    no_desktop([edid](RedNaviProbe &p) { p.monitor = edid(false); }, desktop_no_mode, false);
    no_desktop([](RedNaviProbe &p) { p.monitor[20] ^= 1; }, desktop_no_mode, false);           // a wrong checksum
    { Card c; assert(desktop(c, [](RedNaviProbe &p) { p.edid_fails = 2; }, desktop_ok)->edid_reads == 3); }
    // At 144 Hz the monitor has to offer exactly that timing; 1080p60 in its EDID is not enough.
    no_desktop([](RedNaviProbe &p) { p.at(144); }, desktop_no_mode, false);
    { Card c; desktop(c, [&](RedNaviProbe &p) { p.at(144); fast(p.monitor); }, desktop_ok); }
    no_desktop([&](RedNaviProbe &p) { fast(p.monitor); p.monitor[72 + 8]++; checksum(p.monitor); p.at(144); }, desktop_no_mode, false);
    // The rate changed by macOS while the desktop is on.
    const auto rates = [&](Card &c, uint32_t hz) {
        RedNaviProbe *p = desktop(c, [&](RedNaviProbe &q) {
            if (hz != 60) q.at(hz);
            q.headMenu = true; fast(q.monitor);
            const uint8_t d[18] = {0xd0, 0x94, 0x80, 0xa0, 0x70, 0x38, 0x1e, 0x40, 0x30, 0x40, 0x35, 0x00, 0x56, 0x50, 0x21, 0x00, 0x00, 0x1a};      // 165 Hz as the PL2470H has it
            memcpy(&q.monitor[90], d, 18); checksum(q.monitor);
        }, desktop_ok);
        assert(p->headRates == 7); c.written.clear();
        c.us += 9000000;                                  // the time after a plug is over
        return p;
    };
    const auto expect_rate = [](Card &c, uint32_t hz) { c.mode = hz == 60 ? mode_60 : rate(hz)->mode; c.capture = hz == 60 ? nullptr : &rate(hz)->capture; };
    for (uint32_t from : {60u, 144u, 165u}) for (uint32_t to : {60u, 144u, 165u}) {
        Card fresh; rates(fresh, to); std::map<uint32_t, uint32_t> want(fresh.r.begin(), fresh.r.end());
        Card c; RedNaviProbe *p = rates(c, from); const size_t sent = c.actions.size(); const uint64_t at = c.us;
        p->cursor[1].have = true; p->stage.heads[1].front = 4; p->stage.staged[5] = {9, 1, 1}; p->longest = 0;
        if (from != to) c.dark = [&] { expect_rate(c, to); c.scans = static_cast<uint32_t>(p->scanoutOff(4)); };
        assert(p->headSetHz(to) == kIOReturnSuccess && p->is_connected && p->hdmi_connected && p->told == 1 && !p->sets && !p->lock.held && !p->headStarting);
        assert(p->head2Mode.refresh_hz == to && (p->head2Capture != nullptr) == (to != 60) && p->stage.heads[1].on && p->stage.heads[1].front == 4 && p->stage.staged[5].id == 9);
        if (from == to) { assert(c.actions.size() == sent && c.written.empty() && !p->pointers); continue; }
        assert(c.plane1() && c.video1() && p->shownHz == to && p->pointers == 1 && p->shown["dual-rate"]["ok"] && c.us - at < 2000000 && p->longest < 300000);
        const uint64_t mc = kRNVramMcBase + p->scanoutOff(4); assert(c.r[B2 + 0x6e6] == static_cast<uint32_t>(mc) && c.r[B2 + 0x6e7] == static_cast<uint32_t>(mc >> 32) && !c.dark);      // its newest frame, not black
        for (const auto &[reg, v] : want) {
            const bool own = reg == B2 + 0x6e6 || reg == B2 + 0x6e7 || reg == B1 + 0x64 || reg == B2 + 0x1bcc || reg == B2 + 0x1b4c;       // address, display clock (stays up), frame counters
            const bool compared = Card::pipe1(reg) || Card::watermark(reg) || reg == B2 + 0x4fc || reg == B1 + 0x6f || reg == B1 + 0xb6 || (reg >= B2 + 0x248b && reg < B2 + 0x2560);
            if (compared && !own && c.r[reg] != v) { fprintf(stderr, "%u to %u Hz: register %x is %x, fresh %x\n", from, to, reg, c.r[reg], v); assert(false); }
        }
        assert(p->dualDesktop(false) == kIOReturnSuccess && !p->is_connected); c.assert_off();
    }
    const auto no_change = [&](auto setup, uint32_t hz, IOReturn why) {
        Card c; RedNaviProbe *p = rates(c, 144); setup(*p); const size_t sent = c.actions.size();
        assert(p->headSetHz(hz) == why && c.actions.size() == sent && c.written.empty() && p->head2Mode.refresh_hz == 144 && !p->headFails && !p->lock.held);
    };
    no_change(plain, 120, kIOReturnUnsupportedMode); no_change(plain, 0, kIOReturnUnsupportedMode);
    no_change([](RedNaviProbe &p) { p.headMenu = false; }, 60, kIOReturnUnsupportedMode);
    no_change([](RedNaviProbe &p) { p.headRates = 3; }, 165, kIOReturnUnsupportedMode);              // the monitor has no such timing
    no_change([](RedNaviProbe &p) { p.headRates = 6; }, 60, kIOReturnUnsupportedMode);
    no_change([](RedNaviProbe &p) { p.headStarting = true; }, 60, kIOReturnNotReady);
    no_change([](RedNaviProbe &p) { p.headAuto.want = false; }, 60, kIOReturnNotReady);
    no_change([](RedNaviProbe &p) { p.smu_dead = true; }, 165, kIOReturnNotResponding);
    { Card c; RedNaviProbe *p = rates(c, 144); assert(p->dualDesktop(false) == kIOReturnSuccess); const size_t sent = c.actions.size(); assert(p->headSetHz(60) == kIOReturnNotReady && c.actions.size() == sent && p->head2Mode.refresh_hz == 144); }
    {   // Without the head object (the boot-arg is not there) there is no such request.
        Card c; RedNaviProbe p(c); now = &p; p.headObj = nullptr; assert(p.dualDesktop(true) == kIOReturnUnsupported && p.dualDesktop(false) == kIOReturnUnsupported);
    }
    {   // Before macOS (rednavi_dual_boot=2): no plug-in yet, DP-1 comes on all the same, black and reported. Once the plug-in draws, the accelerator is told, once.
        Card c; RedNaviProbe p(c); now = &p; c.allow_picture(); p.monitor = edid(true); p.gpuDirect = false; p.headAuto.want = p.headAuto.arrived = true;
        assert(p.dualDesktopStart(true) == kIOReturnSuccess && p.is_connected && p.image_black && c.plane1() && p.headEarly == 1);
        const int told = p.told; const size_t sent = c.actions.size();
        for (int i = 0; i < 40; i++) p.dualAuto(0x11);
        static_assert(early_wait >= 60 && early_wait <= 240);                                   // half seconds
        p.dualAuto(0x11); assert(!p.queued && p.headEarly == 1);
        p.gpuDirect = true; p.dualAuto(0x11); assert(p.queued == 1 && p.headEarly == 2 && p.dualDesktopStart() == kIOReturnSuccess && p.told == told + 1 && !p.headEarly);
        for (int i = 0; i < 300; i++) p.dualAuto(0x11); assert(p.queued == 1 && p.is_connected && c.actions.size() == sent && p.dualDesktopStart() == kIOReturnSuccess && p.told == told + 1);
        assert(p.dualDesktop(false) == kIOReturnSuccess); c.assert_off();
    }
    {   // The plug-in never comes: DP-1 goes again after a minute and does not come back.
        Card c; RedNaviProbe p(c); now = &p; c.allow_picture(); p.monitor = edid(true); p.gpuDirect = false; p.headAuto.want = p.headAuto.arrived = true;
        assert(p.dualDesktopStart(true) == kIOReturnSuccess);
        for (uint32_t i = 1; i < early_wait; i++) p.dualAuto(0x11);
        assert(p.is_connected); p.dualAuto(0x11); assert(!p.is_connected && !p.headEarly); c.assert_off();
        for (int i = 0; i < 100; i++) p.dualAuto(0x11); assert(!p.queued && !p.is_connected && !p.lock.held);
    }
    {   // It fails before macOS: the poll starts it later, as before.
        Card c; RedNaviProbe p(c); now = &p; c.allow_picture(); p.monitor = edid(true); p.edid_fails = 3; p.gpuDirect = false; p.headAuto.want = p.headAuto.arrived = true;
        assert(p.dualDesktopStart(true) == kIOReturnError && !p.is_connected && !p.headEarly && !p.headStarting); c.assert_off();
        p.gpuDirect = true; for (uint32_t i = 0; i < auto_wait; i++) p.dualAuto(0x11); assert(p.queued == 1 && p.dualDesktopStart() == kIOReturnSuccess && p.is_connected);
        assert(p.dualDesktop(false) == kIOReturnSuccess);
    }
    {   // The test image is on: it stays, and macOS is told nothing.
        Card c; RedNaviProbe *p = show(c, [](RedNaviProbe &) {}, 2, picture_ok);
        assert(!p->image_black && p->dualDesktop(true) == kIOReturnError && p->shown["dual-desktop"]["result"] == desktop_busy && p->head2 == head2_plane && !p->is_connected);
    }
    {   // DP-1 unplugged, and HDMI out and back: macOS hears that the screen is gone.
        Card c; RedNaviProbe *p = desktop(c, plain, desktop_ok);
        poll(p, hdmi_only, 1); assert(p->is_connected); poll(p, hdmi_only, 1); assert(!p->is_connected && !p->stage.heads[1].on && !p->sets); c.assert_off();
        Card d; p = desktop(d, plain, desktop_ok);
        poll(p, dp_only, 10); assert(p->is_connected); poll(p, both, 3); assert(!p->is_connected && !p->stage.heads[1].on && p->sets); d.assert_off();
    }
    // The desktop comes back by itself. One poll of the driver, then the start it asked for.
    const auto tick = [](RedNaviProbe *p, uint32_t levels, int times) {
        while (times--) {
            p->card.r[B2 + 0x1f14] = levels & 1 ? 0x12 : 0; p->card.r[B2 + 0x1f34] = levels & 0x10 ? 0x12 : 0;
            p->hdmiHotplug(levels); p->dualAuto(levels); p->card.us += 500000;
            assert(p->hdmi_connected || (p->is_connected && !(levels & 1)));      // told to be away only beside DP-1, and back with the first poll that sees it
            if (p->queued) { p->queued = 0; p->dualDesktopStart(); assert(!p->headStarting && !p->lock.held); }
        }
    };
    const auto boot = [&edid](Card &c) {                                                    // as after headPublish(): nobody has asked for anything
        static RedNaviProbe *p = nullptr;
        delete p; p = new RedNaviProbe(c); now = p; c.allow_picture(); p->monitor = edid(true); p->headAuto.want = true;
        return p;
    };
    {   // DP-1 in since boot: not started. Out and in: started, after three seconds.
        Card c; RedNaviProbe *p = boot(c); tick(p, both, 100); assert(!p->is_connected && c.actions.empty());
        tick(p, hdmi_only, 1); tick(p, both, 20); assert(!p->is_connected && c.actions.empty());     // one missed poll is no arrival
        tick(p, hdmi_only, 2); tick(p, both, 5); assert(!p->is_connected && c.actions.empty()); tick(p, both, 1);
        assert(p->is_connected && p->told == 1 && !p->sets && p->shown["dual-desktop"]["auto_try"] == 1);
        const size_t sent = c.actions.size(); tick(p, both, 100); assert(p->is_connected && c.actions.size() == sent && p->told == 1);
        // Frames of the desktop that went are still in its surfaces: they do not keep the next one out.
        p->stage.staged[4] = {77, 1, 1}; p->stage.staged[5] = {78, 0, 2};
        tick(p, hdmi_only, 2); assert(!p->is_connected); c.assert_off(); tick(p, both, 6); assert(p->is_connected && p->told == 2);
        tick(p, hdmi_only, 1); assert(p->is_connected); tick(p, both, 1); assert(!p->is_connected); tick(p, both, 6); assert(p->is_connected && !p->sets);     // away for one poll
        // Request 0 holds over cables, request 1 ends that.
        const uint32_t tried = p->headAuto.tries;
        assert(p->dualDesktop(false) == kIOReturnSuccess && !p->is_connected); tick(p, both, 20); tick(p, hdmi_only, 5); tick(p, both, 20); assert(!p->is_connected && p->headAuto.tries == tried && p->dualDesktopStart() == kIOReturnBusy);
        assert(p->dualDesktop(true) == kIOReturnSuccess && p->is_connected && !p->shown["dual-desktop"]["auto_try"]);
    }
    {   // rednavi_dual_dp2=1: the DisplayPort cable moves between the two connectors, and the second desktop comes up on whichever has the monitor. Without it only DP-1 counts.
        const auto plug = [&](RedNaviProbe *p, int port, bool hdmi, int times) {               // port: 1, 2 or 0 for none
            while (times--) {
                const uint32_t levels = (hdmi ? 1u : 0u) | (port == 1 ? 0x10u : port == 2 ? 0x08u : 0u);
                p->card.r[B2 + 0x1f14] = hdmi ? 0x12 : 0; p->card.r[B2 + 0x1f34] = port == 1 ? 0x12 : 0; p->card.r[B2 + 0x1f2c] = port == 2 ? 0x12 : 0;
                p->hdmiHotplug(levels);
                if (!p->head2) p->card.port = p->head2Path ? p->board->dp_other : p->board->dp;      // from here the card takes the registers of this connector only
                p->dualAuto(levels); p->card.us += 500000;
                if (p->queued) { p->queued = 0; p->dualDesktopStart(); assert(!p->headStarting && !p->lock.held); }
            }
        };
        const auto both_ports = [](Card &c) { c.r[B1 + 0xa0] = 0x400; c.r[B2 + 0x1f2c] = 0; c.r[B2 + 0x28dc] = 0; c.defer = 1; };
        for (const bool allowed : {false, true}) for (int gap = 0; gap < 4; gap++) {
            Card c; both_ports(c); RedNaviProbe *p = boot(c); p->dualDp2 = allowed;
            plug(p, 0, true, 3); plug(p, 1, true, 8); assert(p->is_connected && p->dual.second == dp1);
            plug(p, 0, true, gap); plug(p, 2, true, 12);                                    // also between two polls
            assert(p->is_connected == allowed && (p->head2 == head2_plane) == allowed && !(c.r[B1 + 0xa4] & 1) && !p->sets && !p->moves);
            if (allowed) assert(p->dual.second == dp2 && p->head2Pin() == 3 && c.video1() && c.plane1()); else c.assert_off();
            plug(p, 0, true, gap); plug(p, 1, true, 12);
            assert(p->is_connected && p->dual.second == dp1 && !(c.r[B1 + 0xa0] & 1) && c.video1() && !p->sets && !p->moves);
        }
        {   // HDMI out and back beside DP-2: as beside DP-1. HDMI's desktop stays put for ten seconds, then DP-2 takes it.
            Card c; both_ports(c); RedNaviProbe *p = boot(c); p->dualDp2 = true;
            plug(p, 0, true, 3); plug(p, 2, true, 12); assert(p->is_connected && p->head2Pin() == 3);
            plug(p, 2, false, 10); assert(p->is_connected && !p->moves); plug(p, 2, true, 20); assert(p->is_connected && p->sets && !p->moves && p->head2Pin() == 3);
        }
        {   // A monitor on both: DP-1 is the one, and one that runs on DP-2 is not taken away for it.
            Card c; both_ports(c); RedNaviProbe *p = boot(c); p->dualDp2 = true; const auto choose = [&](uint32_t l) { IOLockLock(p->modeLock); p->dualChoose(l); IOLockUnlock(p->modeLock); return p->head2Path != nullptr; };
            assert(!choose(0x19) && choose(0x09) && choose(0x01) && !choose(0x19) && choose(0x09));
            p->head2 = head2_link; assert(choose(0x19)); p->head2 = head2_off; p->headStarting = true; assert(choose(0x19)); p->headStarting = false; p->stage.heads[1].on = true; assert(choose(0x19)); p->stage.heads[1].on = false;
            p->dpFirstGaveUp = true; p->headAuto.tries = 3; assert(!choose(0x11) && !p->headAuto.tries && !p->dpFirstGaveUp && p->props.count("dual-dp"));
            p->dpFirstGaveUp = true; assert(!choose(0x11) && p->dpFirstGaveUp);                // the same connector: what failed stays noted
        }
    }
    {   // rednavi_dp_first with the first screen's cable moved to DP-2: HDMI takes over for a moment, then DP-2 is the first screen at its rate and HDMI the second again. And back.
        static RedNaviProbe *q; static int call;
        for (const bool allowed : {false, true}) for (const bool quick : {false, true}) for (int gap : {4, 80}) {
            Card c; c.tmds = true; c.fast = true; q = new RedNaviProbe(c); now = q; c.allow_picture(); call = 0; q->dualDp2 = allowed;
            q->dpActive = q->dpFirst = true; q->hdmiRelink = true; q->selMode = rn_dual::mode_144; q->dpFirstHz = 144; q->selIndex = 1; q->stepsShort = quick;
            q->edidInfo.mode_count = 2; q->edidInfo.modes[0] = rn_dual::mode_60; q->edidInfo.modes[1] = rn_dual::mode_144;
            q->monitor = edidOf(true); q->dpMonitor = edidOf(false); q->headCall = &call; q->headAuto.want = q->headAuto.arrived = true;
            c.r[B2 + 0x23b1] = 0; c.r[B1 + 0xa3] = 0; c.r[B2 + 0x24b1] = 0x40001000; c.r[B2 + 0x24b2] = 0x101; c.r[B1 + 0xa4] = 0x401; c.r[B1 + 0xa0] = 0x401; c.r[B2 + 0x20b1] = 0x30000100; c.r[B2 + 0x20b2] = 0x101;
            const auto plug = [&](int port, int times) {
                const uint32_t levels = 1u | (port == 1 ? 0x10u : port == 2 ? 0x08u : 0u);
                for (const uint32_t pin : {0u, 2u, 3u, 4u}) q->card.r[B2 + 0x1f14 + pin * 8] = levels >> pin & 1 ? 0xf12 : 0xf02;
                if (port && allowed) c.port = port == 2 ? q->board->dp_other : q->board->dp;
                for (int i = 0; i < times; i++) { q->hdmiHotplug(levels); q->dualAuto(levels); q->card.us += 500000; if (call) { call = 0; q->headWork(); } }
            };
            const auto good = [&](const rn_dp_path *want) { return q->dpActive && &q->dpNow() == want && q->selMode.refresh_hz == 144 && q->head2Tmds && q->is_connected && q->head2 == head2_plane && !q->dpFirstGaveUp; };
            plug(1, 80); assert(good(&q->board->dp));
            plug(0, gap); plug(2, 80);
            if (!allowed) { assert(!q->dpActive && !q->is_connected && q->selMode.refresh_hz == 60); delete q; continue; }       // as before: HDMI alone
            assert(good(&q->board->dp_other));
            plug(0, gap); plug(1, 80); assert(good(&q->board->dp));
            delete q;
        }
    }
    // macOS after a screen appears: 60 Hz at once, the saved rate some seconds later. The cable must not see either.
    for (const uint32_t saved : {144u, 165u}) for (const bool boots : {false, true}) for (const uint32_t wait_ms : {400u, 1900u, 5400u, 60000u}) {
        static RedNaviProbe *q; static int call;
        Card c; c.tmds = true; c.fast = true; q = new RedNaviProbe(c); now = q; c.allow_picture(); call = 0;
        q->edidInfo.mode_count = 3; q->edidInfo.modes[0] = rn_dual::mode_60; q->edidInfo.modes[1] = rn_dual::mode_144; q->edidInfo.modes[2] = rn_dual::mode_165;
        const int index = saved == 144 ? 1 : 2;
        q->dpActive = q->dpFirst = q->stepsShort = true; q->hdmiRelink = true; q->selMode = q->edidInfo.modes[index]; q->dpFirstHz = saved; q->selIndex = index;
        q->monitor = edidOf(true); q->dpMonitor = edidOf(false); q->headCall = &call; q->headAuto.want = q->headAuto.arrived = true;
        c.r[B2 + 0x23b1] = 0; c.r[B1 + 0xa3] = 0; c.r[B2 + 0x24b1] = 0x40001000; c.r[B2 + 0x24b2] = 0x101; c.r[B1 + 0xa4] = 0x401;
        const auto poll = [&](uint32_t levels, uint32_t ms) {
            for (const uint32_t pin : {0u, 2u, 4u}) q->card.r[B2 + 0x1f14 + pin * 8] = levels >> pin & 1 ? 0xf12 : 0xf02;
            for (const uint64_t end = c.us + ms * 1000ull; c.us < end; c.us += 500000) { q->hdmiHotplug(levels); q->dualAuto(levels); if (call) { call = 0; q->headWork(); } }
        };
        const auto ask = [&](int i) { return q->setModeLive(static_cast<uint32_t>(i)); };
        if (boots) { rn_dual::hold_boot(q->rateHold); while (!q->is_connected) poll(0x11, 500); poll(0x11, 90000); }      // macOS takes its time to come up
        else { poll(0x11, 30000); poll(0x01, 6000); while (!q->dpActive) poll(0x11, 500); }
        q->dp_rates.clear(); const int told = q->told;
        assert(ask(0) == kIOReturnSuccess); const bool still = q->is_connected;
        poll(0x11, wait_ms); assert(ask(index) == kIOReturnSuccess); poll(0x11, 30000);
        assert(q->selMode.refresh_hz == saved && q->is_connected && q->head2 == head2_plane && !q->rateHold.hz);
        if (wait_ms < 8000) assert(q->dp_rates.empty() && (!still || q->told == told));        // nothing was programmed, HDMI stayed
        else assert(q->dp_rates == (std::vector<uint32_t> {60, saved}));                       // 60 Hz was meant: it came late, and the saved rate after it
        // Chosen in the menu, long after a plug: at once.
        q->dp_rates.clear(); assert(ask(0) == kIOReturnSuccess && q->dp_rates == std::vector<uint32_t> {60} && ask(index) == kIOReturnSuccess && q->selMode.refresh_hz == saved);
        // DisplayPort goes while a 60 Hz is kept: it comes back at its rate, and macOS asks again.
        poll(0x11, 30000); poll(0x01, 6000); while (!q->dpActive) poll(0x11, 500);
        assert(ask(0) == kIOReturnSuccess); poll(0x01, 6000); assert(!q->dpActive); poll(0x01, 20000); q->dp_rates.clear();
        while (!q->dpActive) poll(0x11, 500);
        assert(q->selMode.refresh_hz == saved && ask(0) == kIOReturnSuccess && ask(index) == kIOReturnSuccess); poll(0x11, 30000);
        assert(q->selMode.refresh_hz == saved && q->is_connected && std::count(q->dp_rates.begin(), q->dp_rates.end(), 60u) == 0);
        delete q;
    }
    // As on the card on 2026-12-28 at 165 Hz: 60 for the new screen, 144 for DisplayPort alone, 165 once HDMI is there too. Nothing may change.
    for (const bool comes : {true, false}) {
        static RedNaviProbe *q; static int call;
        Card c; c.tmds = true; c.fast = true; q = new RedNaviProbe(c); now = q; c.allow_picture(); call = 0;
        q->edidInfo.mode_count = 3; q->edidInfo.modes[0] = rn_dual::mode_60; q->edidInfo.modes[1] = rn_dual::mode_144; q->edidInfo.modes[2] = rn_dual::mode_165;
        q->dpActive = q->dpFirst = q->stepsShort = true; q->hdmiRelink = true; q->selMode = rn_dual::mode_165; q->dpFirstHz = 165; q->selIndex = 2;
        q->monitor = edidOf(true); q->dpMonitor = edidOf(false); q->headCall = &call; q->headAuto.want = q->headAuto.arrived = true;
        c.r[B2 + 0x23b1] = 0; c.r[B1 + 0xa3] = 0; c.r[B2 + 0x24b1] = 0x40001000; c.r[B2 + 0x24b2] = 0x101; c.r[B1 + 0xa4] = 0x401;
        const auto poll = [&](uint32_t levels, uint32_t ms) {
            for (const uint32_t pin : {0u, 2u, 4u}) q->card.r[B2 + 0x1f14 + pin * 8] = levels >> pin & 1 ? 0xf12 : 0xf02;
            for (const uint64_t end = c.us + ms * 1000ull; c.us < end; c.us += 500000) { q->hdmiHotplug(levels); q->dualAuto(levels); if (call) { call = 0; q->headWork(); } }
        };
        poll(0x11, 30000); poll(0x01, 6000); while (!q->dpActive) poll(0x11, 500);
        assert(q->selMode.refresh_hz == 165); q->dp_rates.clear();
        assert(q->setModeLive(0) == kIOReturnSuccess); poll(0x11, 1500); assert(q->setModeLive(1) == kIOReturnSuccess && q->rateHold.hz == 144);
        poll(0x11, 2500); assert(q->setModeLive(0) == kIOReturnSuccess && q->dp_rates.empty());
        poll(0x11, 1000); assert(q->setModeLive(comes ? 2 : 1) == kIOReturnSuccess && q->dp_rates.empty());
        poll(0x11, 30000); assert(q->is_connected && !q->rateHold.hz && q->selMode.refresh_hz == (comes ? 165 : 144));
        assert(q->dp_rates == (comes ? std::vector<uint32_t> {} : std::vector<uint32_t> {144}));       // 144 saved for both screens: once, late, and straight to it
        // A higher rate never waits.
        if (!comes) { rn_dual::hold_open(q->rateHold, rnUptimeMs(), hold_plug_ms); assert(q->setModeLive(2) == kIOReturnSuccess && q->selMode.refresh_hz == 165); }
        delete q;
    }
    {   // HDMI beside DisplayPort: its own rates, and what macOS asks of one screen never reaches the other.
        static RedNaviProbe *q; static int call; static HdmiValues v144;
        const rn_mode h144 = {321790, 1920, 44, 32, 30, 2026, 1080, 3, 5, 15, 1103, 1, 1, 0, 0, 144}; assert(hdmi_values(h144, v144));
        Card c; c.tmds = true; c.fast = true; q = new RedNaviProbe(c); now = q; c.allow_picture(); call = 0;
        q->edidInfo.mode_count = 2; q->edidInfo.modes[0] = rn_dual::mode_60; q->edidInfo.modes[1] = rn_dual::mode_144;
        q->dpActive = q->dpFirst = q->stepsShort = q->hdmiFast = q->rateList = true; q->hdmiRelink = true; q->selMode = rn_dual::mode_144; q->dpFirstHz = 144; q->selIndex = 1;
        q->monitor = edidOf(true, true); q->dpMonitor = edidOf(false); q->headCall = &call; q->headAuto.want = q->headAuto.arrived = true;
        c.r[B2 + 0x23b1] = 0; c.r[B1 + 0xa3] = 0; c.r[B2 + 0x24b1] = 0x40001000; c.r[B2 + 0x24b2] = 0x101; c.r[B1 + 0xa4] = 0x401;
        const auto poll = [&](uint32_t ms, uint32_t levels = 0x11) {
            for (const uint32_t pin : {0u, 2u, 4u}) q->card.r[B2 + 0x1f14 + pin * 8] = levels >> pin & 1 ? 0xf12 : 0xf02;
            for (const uint64_t end = c.us + ms * 1000ull; c.us < end; c.us += 500000) { q->hdmiHotplug(levels); q->dualAuto(levels); if (call) { call = 0; q->headWork(); } }
        };
        const ListMode ofDp[] = {{1920, 1080, 144, 1}, {1920, 1080, 60, 0}}; q->dpList = OSData::withBytes(ofDp, sizeof(ofDp));
        poll(30000); assert(q->is_connected && q->head2Tmds && q->listOf(q->theHead.list).size() == 2);
        c.dark = [&] { c.mode = h144; c.capture = &v144.capture; }; assert(q->headSetHz(144) == kIOReturnSuccess && q->is_connected && q->shownHz == 144 && q->dp_rates.empty() && q->selMode.refresh_hz == 144);
        for (RateHold *h : {&q->rateHold, &q->otherHold}) hold_open(*h, rnUptimeMs(), hold_plug_ms);
        assert(q->headSetHz(60) == kIOReturnSuccess && q->head2Mode.refresh_hz == 144 && q->otherHold.hz == 60 && !q->rateHold.hz);
        c.dark = [&] { c.mode = mode_60; c.capture = nullptr; }; poll(12000);
        assert(q->head2Mode.refresh_hz == 60 && q->is_connected && q->dp_rates.empty() && q->selMode.refresh_hz == 144);
        // DP-1's own change builds the HDMI picture again at the rate it had.
        c.us += 40000000; c.dark = [&] { c.mode = h144; c.capture = &v144.capture; }; assert(q->headSetHz(144) == kIOReturnSuccess);
        assert(q->setModeLive(0) == kIOReturnSuccess && q->selMode.refresh_hz == 60 && q->is_connected && q->head2Mode.refresh_hz == 144);
        // The DisplayPort cable out: HDMI takes the pipe with its own list, at 60, and goes to 144 when asked, also with a number of the old list.
        c.us += 40000000; poll(12000, 0x01); assert(!q->dpActive && !q->head2 && same_timing(q->selMode, mode_60) && q->firstEdid == q->monitor && q->listOf(q->firstList).size() == 2 && q->numbers["fb-current-mode"] == (0x1000 | 60));
        assert(q->head2Capture == &q->hdmiValues.capture);
        assert(q->setModeLive(1) == kIOReturnSuccess && same_timing(q->selMode, h144) && q->numbers["fb-current-mode"] == (0x1000 | 144) && q->dpFirstHz == 60);
        // It joins as the second one without having the pipe: never with the HDMI timing.
        q->dualPicture(1, true); assert(same_timing(q->selMode, mode_60) && !q->head2Capture && same_timing(q->head2Mode, mode_60)); IOLockLock(q->modeLock); q->dualStop(); IOLockUnlock(q->modeLock);
        // And back: DisplayPort's list, and a rate of its own, also when the first mode set fails.
        assert(q->setModeLive(0x1000 | 144) == kIOReturnSuccess); q->dp_rates.clear(); q->dpFirstHz = 144; q->dpActive = true; q->dp_fails = 1; IOLockLock(q->modeLock); q->dpFirstArrived(); IOLockUnlock(q->modeLock);
        assert(first_rate(q->selMode) && q->dp_rates.size() >= 2 && !q->hdmiRates[0].count && q->listOf(q->firstList).size() == 2 && q->numbers["fb-current-mode"] == static_cast<uint64_t>(q->selIndex) && q->selIndex < 2);
        // Without readable monitor data nothing is left of the list of the monitor before.
        q->hdmiRates[0].count = 1; q->monitor.clear(); poll(12000, 0x01); assert(!q->dpActive && !q->hdmiRates[0].count);
        delete q;
    }
    {   // The same for DisplayPort as the second desktop.
        Card c; RedNaviProbe *p = rates(c, 144); rn_dual::hold_open(p->rateHold, rnUptimeMs(), hold_plug_ms);
        const size_t sent = c.actions.size();
        assert(p->headSetHz(60) == kIOReturnSuccess && p->rateHold.hz == 60 && p->headSetHz(144) == kIOReturnSuccess && !p->rateHold.hz && c.actions.size() == sent && p->head2Mode.refresh_hz == 144);
        assert(p->headSetHz(60) == kIOReturnSuccess && c.actions.size() == sent); c.us += 9000000;
        expect_rate(c, 144); c.dark = [&c, &expect_rate] { expect_rate(c, 60); };
        p->headWork(); assert(p->head2Mode.refresh_hz == 60 && p->is_connected && p->told == 1);
    }
    {   // rednavi_dual_hdmi=1: the two HDMI connectors as the two screens. The first one's registers are never written (first_port).
        static RedNaviProbe *q; static int call;
        const auto fresh_pair = [&](Card &c, bool allowed, uint32_t first) {
            c.tmds = true; c.first_port = first; q = new RedNaviProbe(c); now = q; c.allow_picture(); call = 0;
            q->dualHdmi = allowed; q->hdmiLink = {static_cast<uint8_t>(first), static_cast<uint8_t>(first), static_cast<uint8_t>(first == 3 ? 0 : 2)};
            q->monitor = edidOf(true); q->headCall = &call; q->headAuto.want = q->headAuto.arrived = true; q->stepsShort = true;
            q->at(144); c.mode = rn_dual::mode_60; c.capture = nullptr;                          // the rate kept for DisplayPort
            const uint32_t fe = B2 + 0x208b + first * 0x100, be = B2 + 0x20b1 + first * 0x100, other = B2 + 0x20b1 + (4 - first) * 0x100;
            c.r[fe] = 0x01000100; c.r[be] = 0x30000 | 1u << (8 + first) | q->hdmiLink.hpd << 28; c.r[be + 1] = 0x101; c.r[other] = 0; c.r[B1 + 0xa0 + first] = 0x301; c.r[B1 + 0xa0 + 4 - first] = 0;
            for (uint32_t k = 0; k < rn_dual::guard_count; k++) { const auto &g = rn_dual::guard_regs[k]; if (g.perPhy) c.r.insert({(g.base == 1 ? B1 : B2) + g.dword + g.perPhy * first, 0x101}); }
        };
        const auto poll = [](uint32_t levels, int times) {
            for (uint32_t pin = 0; pin < 5; pin++) q->card.r[B2 + 0x1f14 + pin * 8] = levels >> pin & 1 ? 0xf12 : 0xf02;
            for (int i = 0; i < times; i++) { q->hdmiHotplug(levels); q->dualAuto(levels); q->card.us += 500000; if (call) { call = 0; q->headWork(); } }
        };
        const auto up = [] { return q->is_connected && q->head2 == head2_plane && q->head2Tmds && q->card.hdmi1() && q->card.plane1(); };
        for (const uint32_t first : {1u, 3u}) {
            const uint32_t one = first == 3 ? 0x01 : 0x04, two = 0x05 & ~one;
            { Card c; fresh_pair(c, false, first); poll(one | two, 60); assert(!q->is_connected && !q->head2 && !q->sets && c.sent.empty() && !q->dualPair(one | two) && !q->headAuto.tries); delete q; }         // without the boot-arg: HDMI alone
            Card c; fresh_pair(c, true, first);
            poll(one, 40); assert(!q->is_connected && !q->sets && c.sent.empty());
            poll(one | two, 20); assert(up() && q->told == 1 && q->head2Link.phy == 4 - first && !q->sets && q->waits_missed == 0 && q->dual.second == (first == 3 ? hdmi_a3 : hdmi_a4));
            // The monitor lets go once, as in the Linux run: the picture is built again and macOS hears nothing.
            for (int away = 1; away <= 3; away++) {
                c.us += 40000000; const size_t sent = c.sent.size(); const int said = q->told;
                poll(one, away); assert(q->is_connected && c.sent.size() == sent);
                poll(one | two, 3); assert(up() && c.sent.size() > sent && q->told == said && !q->sets && q->hdmi_connected);
            }
            // Again and again: after two the desktop goes and comes back the normal way.
            c.us += 40000000; for (int i = 0; i < 3; i++) { assert(q->is_connected); poll(one, 1); poll(one | two, 1); }
            assert(!q->is_connected && !q->head2); poll(one | two, 20); assert(up());
            // Away for good, and back.
            poll(one, 4); assert(!q->is_connected && !q->head2 && q->hdmi_connected && !q->sets); c.assert_off();
            poll(one | two, 20); assert(up() && !q->sets);
            // The first screen's monitor goes: the link does not move to the connector of the second.
            poll(two, 3); assert(up() && !q->sets && q->hdmiLink.phy == first); poll(two, 3); assert(!q->hdmi_connected && up()); poll(one | two, 1); assert(q->hdmi_connected);
            c.first_port = 0; q->hdmiLost = false;
            // A picture that fails leaves nothing behind.
            poll(one, 4); c.no_video = true; q->headAuto.tries = 0; poll(one | two, 60); assert(!q->is_connected && !q->head2); c.assert_off(); c.no_video = false;
            delete q;
        }
        {   // A DisplayPort monitor anywhere: no pair, also before DisplayPort is ready. And DisplayPort gets its own rate back.
            Card c; fresh_pair(c, true, 3); q->board = &q->theBoard;
            for (const uint32_t dp : {0x10u, 0x08u}) { IOLockLock(q->modeLock); assert(!q->dualPair(0x05 | dp) && q->dualPair(0x05) && !q->dualPair(0x01) && q->dualPair(0x04)); IOLockUnlock(q->modeLock); }
            poll(0x05, 20); assert(up() && q->pairMode && q->pairKept.refresh_hz == 144 && q->head2Mode.refresh_hz == 60);
            poll(0x01, 6); assert(!q->head2);
            q->dualPicture(2, true); assert(!q->pairMode && q->head2Mode.refresh_hz == 144);
            delete q;
        }
        {   // Above 60 Hz (rednavi_dual_hz beside rednavi_dual_hdmi=1). Every register of the second pipe is held against the values for the rate that is wanted (Card::of).
            const rn_mode h144 = {321790, 1920, 44, 32, 30, 2026, 1080, 3, 5, 15, 1103, 1, 1, 0, 0, 144}; static HdmiValues v144; assert(hdmi_values(h144, v144));
            const auto quick = [&](Card &c, uint32_t first, bool monitor144) {
                fresh_pair(c, true, first); q->hdmiFast = q->rateList = true; q->monitor = edidOf(true, monitor144); static rn_edid_info i; assert(!rn_edid_parse(q->monitor.data(), q->monitor.size(), &i));
                IOLockLock(q->modeLock); q->hdmiFirstMonitor(nullptr, 0, i); IOLockUnlock(q->modeLock); poll(0x05, 20); assert(up() && q->told == 1 && !q->sets); c.us += 9000000;
            };
            const auto wants = [&](Card &c, bool f) {      // from the moment the plane that runs goes off
                const auto now_ = [&c, &h144, f] { c.mode = f ? h144 : mode_60; c.capture = f ? &v144.capture : nullptr; };
                if (c.plane1()) c.dark = now_; else now_();
            };
            const auto rates = [](const std::vector<uint8_t> &b) { std::set<uint32_t> s; for (const ListMode &m : q->listOf(b)) s.insert(m.index); return s; };
            for (const uint32_t first : {1u, 3u}) {
                const uint32_t one = first == 3 ? 0x01 : 0x04, two = 0x05 & ~one;
                Card c; quick(c, first, true);
                assert(rates(q->firstList) == (std::set<uint32_t>{0x1000 | 60, 0x1000 | 144}) && rates(q->theHead.list) == (std::set<uint32_t>{60, 144}) && q->listOf(q->theHead.list).size() == 2);
                // The second screen: up, over its monitor's short drop, and down again. The first one is left alone.
                wants(c, true); assert(q->headSetHz(144) == kIOReturnSuccess && up() && q->shownHz == 144 && q->told == 1 && !q->sets && same_timing(q->head2Mode, h144) && q->longest < 400000);
                assert(q->headSetHz(165) == kIOReturnUnsupportedMode && q->headSetHz(120) == kIOReturnUnsupportedMode && up());
                poll(two == 0x01 ? 0x04 : 0x01, 1); poll(0x05, 3); assert(up() && q->head2Mode.refresh_hz == 144 && q->told == 1 && !q->sets);
                // The first one beside it: its own mode set, the second desktop's picture comes back at 144.
                c.us += 40000000; c.fast = true; assert(q->setModeLive(0x1000 | 144) == kIOReturnSuccess && q->hdmi_rates_set == (std::vector<uint32_t>{144}) && up() && q->head2Mode.refresh_hz == 144 && q->told == 1 && q->hdmi_connected && !q->headStarting);
                assert(q->setModeLive(0x1000 | 144) == kIOReturnSuccess && q->sets == 1 && q->setModeLive(0x1000 | 165) == kIOReturnUnsupportedMode && q->sets == 1);
                wants(c, false); assert(q->headSetHz(60) == kIOReturnSuccess && up() && q->shownHz == 60);
                // The first one's monitor lets go for a moment: built again at its rate, both desktops stay.
                poll(two, 1); poll(0x05, 3); assert(up() && q->sets == 2 && q->selMode.refresh_hz == 144 && q->told == 1 && !q->headStarting && !q->hdmiKeep);
                // Another monitor on that cable, without 144 Hz: 60, and its own list.
                const auto was = q->monitor; q->monitor = edidOf(true); c.fast = false; poll(two, 1); poll(0x05, 3); assert(up() && q->selMode.refresh_hz == 60 && rates(q->firstList) == (std::set<uint32_t>{0x1000 | 60}) && q->firstEdid == q->monitor); q->monitor = was;
                delete q;
            }
            {   // A monitor without 1080p60 is no second screen.
                Card c; quick(c, 3, true); poll(0x01, 6); for (const uint32_t pin : {0u, 2u}) c.r[B2 + 0x1f14 + pin * 8] = 0xf12; IOLockLock(q->modeLock); assert(q->dualHdmiAdmit()); q->monitor = edidOf(false); assert(!q->dualHdmiAdmit()); IOLockUnlock(q->modeLock); delete q;
            }
            {   // What a monitor does not have is refused with the picture untouched.
                Card c; quick(c, 3, false); const size_t sent = c.sent.size();
                assert(q->headSetHz(144) == kIOReturnUnsupportedMode && q->setModeLive(0x1000 | 144) == kIOReturnUnsupportedMode && c.sent.size() == sent && up() && !q->sets && !q->headFails && q->listOf(q->theHead.list).size() == 1);
                delete q;
            }
            {   // A rate that does not come up: the second desktop comes back at 60, the first goes back to what it had.
                Card c; quick(c, 3, true); wants(c, true); c.no_video = true; assert(q->headSetHz(144) == kIOReturnIOError && !q->is_connected && !q->head2 && same_timing(q->head2Mode, mode_60) && !q->head2Capture); c.assert_off();
                c.no_video = false; wants(c, false); poll(0x05, 20); assert(up() && q->told == 2);
                c.us += 40000000; q->set_fails = 2; assert(q->setModeLive(0x1000 | 144) == kIOReturnIOError && q->hdmi_rates_set == (std::vector<uint32_t>{144, 144, 60}) && up() && q->told == 2);
                q->smu_dead = true; const int sets = q->sets; assert(q->setModeLive(0x1000 | 144) == kIOReturnIOError && q->sets == sets); q->smu_dead = false;
                delete q;
            }
            {   // After a plug macOS asks for 60 before the saved rate, of both screens: only kept, and done when nothing better comes.
                Card c; quick(c, 3, true); wants(c, true); assert(q->headSetHz(144) == kIOReturnSuccess && q->setModeLive(0x1000 | 144) == kIOReturnSuccess);
                for (RateHold *h : {&q->rateHold, &q->otherHold}) hold_open(*h, rnUptimeMs(), hold_plug_ms);
                const size_t sent = c.sent.size(); assert(q->headSetHz(60) == kIOReturnSuccess && q->setModeLive(0x1000 | 60) == kIOReturnSuccess && c.sent.size() == sent && q->rateHold.hz == 60 && q->otherHold.hz == 60);
                assert(q->setModeLive(0x1000 | 144) == kIOReturnSuccess && !q->otherHold.hz); q->setModeLive(0x1000 | 60); wants(c, false);
                poll(0x05, 24); assert(up() && q->head2Mode.refresh_hz == 60 && q->selMode.refresh_hz == 60 && q->sets == 2);
                delete q;
            }
            {   // DisplayPort joins: the HDMI screen goes to 60 Hz first, and the HDMI timing is not taken along to DisplayPort.
                Card c; quick(c, 3, true); q->board = &q->theBoard; wants(c, true); assert(q->headSetHz(144) == kIOReturnSuccess && q->setModeLive(0x1000 | 144) == kIOReturnSuccess);
                poll(0x01, 6); assert(!q->head2 && !q->is_connected && q->selMode.refresh_hz == 144); q->dualPicture(2, true);
                assert(q->selMode.refresh_hz == 60 && !q->pairMode && q->head2Mode.refresh_hz == 144 && same_timing(q->head2Mode, mode_144) && q->head2Capture == &rate(144)->capture);
                delete q;
            }
        }
        for (int what = 0; what < 6; what++) {      // never beside something that is not ready
            Card c; fresh_pair(c, true, 3);
            if (what == 0) q->hdmiLost = true;
            if (what == 1) q->hdmiRelink = true;
            if (what == 2) q->hdmiPipe = false;
            if (what == 3) q->hdmiModeset = false;
            if (what == 4) q->dmubTimeouts = 1;
            if (what == 5) q->selMode = rn_dual::mode_144;
            for (const uint32_t pin : {0u, 1u, 2u, 3u, 4u}) c.r[B2 + 0x1f14 + pin * 8] = pin == 0 || pin == 2 ? 0xf12 : 0xf02;
            for (int i = 0; i < 40; i++) { q->dualAuto(0x05); assert(!call); }
            IOLockLock(q->modeLock); assert(!q->dualHdmiAdmit()); IOLockUnlock(q->modeLock);
            delete q;
        }
    }
    {   // DP-1 in since boot and asked for: from then on it comes back after HDMI too.
        Card c; RedNaviProbe *p = boot(c); tick(p, both, 10); assert(p->dualDesktop(true) == kIOReturnSuccess); tick(p, dp_only, 4); tick(p, both, 20); assert(p->is_connected && p->told == 2 && p->sets);
    }
    {   // Not beside an HDMI that is missing, was not programmed again or runs another mode, and not without what a start needs. None of it costs a try.
        const std::function<void(RedNaviProbe &)> blocks[] = {[](RedNaviProbe &p) { p.hdmiFailRounds = 3; }, [](RedNaviProbe &p) { p.liveSwitch = true; }, [](RedNaviProbe &p) { p.pool = 5; },
            [](RedNaviProbe &p) { p.gpuDirect = false; }, [](RedNaviProbe &p) { p.stagedQuarantine = true; }, [](RedNaviProbe &p) { p.selMode.pclk_khz = 325670; }, [](RedNaviProbe &p) { p.uclkLocked = false; },
            [](RedNaviProbe &p) { p.dmubTimeouts = 1; }, [](RedNaviProbe &p) { p.props.insert("dp-tx-fail"); }, [](RedNaviProbe &p) { p.dmubUp = false; }, [](RedNaviProbe &p) { p.smuSilent = true; }, [](RedNaviProbe &p) { p.headStarting = true; },
            [](RedNaviProbe &p) { p.stage.heads[0].front = 3; }, [](RedNaviProbe &p) { p.hdmiModeset = false; }, [](RedNaviProbe &p) { p.hdmiPipe = false; }, [](RedNaviProbe &p) { p.headCall = nullptr; }};
        for (const auto &block : blocks) {
            Card c; RedNaviProbe *p = boot(c); block(*p);
            tick(p, hdmi_only, 2); tick(p, both, 30); assert(!p->is_connected && c.actions.empty() && !p->headAuto.tries);
        }
        Card c; RedNaviProbe *p = boot(c); p->headAuto.arrived = true; p->hdmiLost = true;
        for (int i = 0; i < 30; i++) p->dualAuto(both); assert(!p->queued && !p->headAuto.tries);
        p->hdmiLost = false; p->hdmiRelink = true; for (int i = 0; i < 30; i++) p->dualAuto(both); assert(!p->queued); p->hdmiRelink = false; p->dpActive = true; for (int i = 0; i < 30; i++) p->dualAuto(both); assert(!p->queued);
        p->dpActive = false; for (int i = 0; i < 30; i++) p->dualAuto(dp_only); assert(!p->queued); for (int i = 0; i < 5; i++) p->dualAuto(both); p->dualAuto(dp_only);
        for (int i = 0; i < 5; i++) p->dualAuto(both); assert(!p->queued); p->dualAuto(both); assert(p->queued == 1);        // the wait starts anew
    }
    {   // A start that fails is tried three times, and again when the cable was out.
        Card c; RedNaviProbe *p = boot(c); c.no_sink = true;
        tick(p, hdmi_only, 2); tick(p, both, 100); assert(p->headAuto.tries == 3 && !p->is_connected && p->shown["dual-desktop"]["auto_try"] == 3); c.assert_off();
        assert(p->dualDesktop(true) == kIOReturnError && !p->headAuto.tries); tick(p, both, 60); assert(p->headAuto.tries == 3); tick(p, hdmi_only, 19);
        c.no_sink = false; tick(p, both, 20); tick(p, hdmi_only, 1); tick(p, both, 20); assert(!p->is_connected); tick(p, hdmi_only, 20); tick(p, both, 6); assert(p->is_connected && p->headAuto.tries == 1);
    }
    {   // A second desktop that costs HDMI its signal each time does not go on for ever; one that ran for half a minute counts anew.
        Card c; RedNaviProbe *p = boot(c); tick(p, hdmi_only, 2); int starts = 0;
        for (int i = 0; i < 10; i++) { const int had = p->told; tick(p, both, 10); starts += p->told - had; tick(p, dp_only, 1); }
        assert(starts == 3);
        Card d; p = boot(d); tick(p, hdmi_only, 2); for (int i = 0; i < 6; i++) { tick(p, both, 80); assert(p->is_connected); tick(p, dp_only, 3); }
    }
    for (int low : {1, 2, 4}) {   // A monitor that lets its hot-plug pin go for a moment each time its picture starts: three starts, not one after the other.
        Card c; RedNaviProbe *p = boot(c); tick(p, hdmi_only, 2);
        for (int i = 0, had = 0; i < 300; i++) { tick(p, both, 1); if (p->told != had) { had = p->told; tick(p, hdmi_only, low); } }
        assert(p->told == 3);
    }
    {   // The EDID is read with the display lock free between the tries, and one cut short is read again. If the monitor never gives all of it, what it gave is taken.
        Card c; c.edid_ms = 200; RedNaviProbe *p = desktop(c, [](RedNaviProbe &q) { q.edid_fails = 2; }, desktop_ok); assert(p->edid_reads == 3 && p->longest < 300000);
        Card d; p = desktop(d, [](RedNaviProbe &q) { q.monitor.resize(256); q.monitor[126] = 1; q.monitor[127]--; q.edid_short = 1; }, desktop_ok); assert(p->edid_reads == 2 && p->theHead.edid.size() == 256);
        Card e; p = desktop(e, [](RedNaviProbe &q) { q.monitor.resize(256); q.monitor[126] = 1; q.monitor[127]--; q.edid_short = 9; }, desktop_ok); assert(p->edid_reads == 3 && p->theHead.edid.size() == 128);
        // Another monitor on the cable: macOS gets that one's EDID.
        Card f; p = boot(f); tick(p, hdmi_only, 2); tick(p, both, 6); const auto first = p->theHead.edid; tick(p, hdmi_only, 3); p->monitor[10] ^= 1; p->monitor[11] ^= 1;
        p->monitor[127] = static_cast<uint8_t>(p->monitor[127] + (first[10] + first[11]) - (p->monitor[10] + p->monitor[11])); tick(p, both, 6); assert(p->is_connected && p->theHead.edid == p->monitor && p->theHead.edid != first);
    }
    {   // Every order of the two cables, each state for one, two or nine polls: with both in, both screens run at the end, and HDMI is programmed only when it was out.
        unsigned orders = 0;
        for (int n = 0; n < 12 * 12 * 12; n++, orders++) {
            Card c; RedNaviProbe *p = boot(c); tick(p, hdmi_only, 2); tick(p, both, 6); assert(p->is_connected);
            bool hdmi_out = false;
            for (int k = 0, left = n; k < 3; k++, left /= 12) {
                static const uint32_t states[] = {both, hdmi_only, dp_only, 0}; static const int polls[] = {1, 2, 9};
                const uint32_t s = states[left % 4]; hdmi_out |= !(s & 1); tick(p, s, polls[left % 12 / 4]);
                if (polls[left % 12 / 4] > 1 && !(s & 0x10)) assert(!p->is_connected && p->head2 == head2_off);
            }
            tick(p, both, 20);
            assert(p->is_connected && p->head2 == head2_plane && c.plane1() && c.video1() && !p->hdmiLost && (p->sets > 0) == hdmi_out);
            assert(p->dualDesktop(false) == kIOReturnSuccess); c.assert_off();
        }
        printf("dual_train_test: %u orders of the two cables\n", orders);
    }
    {   // Both monitors lose power and DP-1's is back first, or DP-1 misses a poll while HDMI is out: HDMI's desktop stays where it is.
        Card c; RedNaviProbe *p = boot(c); tick(p, hdmi_only, 2); tick(p, both, 6); tick(p, 0, 3); tick(p, dp_only, 19); assert(!p->moves);
        tick(p, both, 20); assert(p->is_connected && !p->moves && !p->dpActive);
        tick(p, dp_only, 5); tick(p, 0, 1); tick(p, dp_only, 30); assert(!p->moves && p->is_connected); tick(p, both, 20); assert(p->is_connected && !p->moves);
        // HDMI out for good: after ten seconds alone DP-1 takes the desktop over, and with DP-1 out it goes back.
        tick(p, 0, 3); tick(p, dp_only, 20); assert(p->moves == 1 && p->dpActive && !p->is_connected); tick(p, both, 30); assert(!p->is_connected && p->dpActive);
        tick(p, hdmi_only, 20); assert(!p->dpActive && !p->hdmiRelink); tick(p, both, 6); assert(p->is_connected);
        // The other DisplayPort connector, and a second desktop nobody wants: at once, as before.
        Card d; p = boot(d); tick(p, 0x08, 2); assert(p->moves == 1);
        Card e; p = boot(e); p->headAuto.want = false; tick(p, dp_only, 2); assert(p->moves == 1);
    }
    {   // HDMI out beside DP-1: macOS is told after two seconds, once, and again when it is back, or DP-1 goes. HDMI alone is never reported away.
        Card c; RedNaviProbe *p = boot(c); tick(p, 0, 30); assert(p->hdmi_connected); tick(p, hdmi_only, 5); tick(p, both, 6); assert(p->is_connected); p->sets = 0;
        tick(p, dp_only, 3); assert(p->hdmi_connected); tick(p, both, 1); tick(p, dp_only, 3); assert(p->hdmi_connected);      // short losses do not add up
        tick(p, dp_only, 1); assert(!p->hdmi_connected && p->is_connected && !p->sets); tick(p, dp_only, 100); assert(!p->hdmi_connected && p->is_connected);
        tick(p, both, 1); assert(p->hdmi_connected && p->is_connected); tick(p, both, 20); assert(p->hdmi_connected && p->is_connected && p->sets == 1);
        tick(p, dp_only, 10); assert(!p->hdmi_connected); tick(p, 0, 2); assert(p->hdmi_connected && !p->is_connected);           // both out
        tick(p, both, 20); tick(p, dp_only, 10); assert(!p->hdmi_connected && p->dualDesktop(false) == kIOReturnSuccess && p->hdmi_connected && !p->is_connected);
        Card d; p = boot(d); tick(p, hdmi_only, 2); tick(p, both, 6); tick(p, dp_only, 10); RedNaviProbe::powerChange(p, nullptr, kIOMessageSystemWillRestart, nullptr, nullptr, 0); assert(p->hdmi_connected);
    }
    {   // What is read every other second while both run, and that it changes nothing.
        Card c; RedNaviProbe *p = boot(c); tick(p, hdmi_only, 2); tick(p, both, 6); const size_t sent = c.actions.size();
        c.underflow = true; c.dpcd[0x202] = 0; tick(p, both, 4);
        assert(p->shown["dual-watch"]["aux"] && !p->shown["dual-watch"]["lanes01"] && p->shown["dual-watch"]["lanes23"] == 0x77 && (p->shown["dual-watch"]["optc1_seen"] & 0x2000) && p->is_connected && c.actions.size() == sent);
        tick(p, hdmi_only, 2); p->shown.clear(); tick(p, hdmi_only, 20); assert(!p->shown.count("dual-watch"));
    }
    {   // The flag of an underflow that has passed stays up until it is cleared: each one is counted, with the first and the last time, and nothing but that bit is written.
        Card c; RedNaviProbe *p = boot(c); tick(p, hdmi_only, 2); tick(p, both, 10); auto &w = p->shown["dual-watch"]; assert(p->is_connected); const size_t sent = c.actions.size();
        c.r[B2 + 0x1ada] |= 0x100; const uint32_t before = w["underflows"], kept = c.r[B2 + 0x1ada] & 0x300; tick(p, both, 8); assert(p->shown["dual-watch"]["underflows"] == before);
        for (uint32_t i = 1; i < 4; i++) { c.occurred = true; tick(p, both, 8); auto &x = p->shown["dual-watch"]; assert(!c.occurred && x["underflows"] == before + i && x["underflow_last_ms"] >= x["underflow_ms"] && (x["optc1_seen"] & 0x400)); }
        assert((c.r[B2 + 0x1ada] & 0x300) == kept && c.actions.size() == sent && p->is_connected);
    }
    {   // A rate that does not come up: the desktop goes, comes back by itself at the old one, and after three of them macOS is refused.
        Card c; RedNaviProbe *p = rates(c, 144); p->headAuto.arrived = false;
        for (uint32_t i = 1; i <= 3; i++) {
            (i == 2 ? c.no_sync : c.no_sink) = true; c.dark = [&] { expect_rate(c, 165); };
            assert(p->headSetHz(165) == kIOReturnIOError && !p->is_connected && !p->stage.heads[1].on && p->head2Mode.refresh_hz == 144 && p->head2Capture == &rate(144)->capture && p->headFails == i && !p->shown["dual-rate"]["ok"]);
            c.no_sink = c.no_sync = false; expect_rate(c, 144); c.assert_off(); tick(p, both, 6); assert(p->is_connected && c.plane1() && !p->sets);
        }
        const size_t sent = c.actions.size(); assert(p->headSetHz(165) == kIOReturnUnsupportedMode && p->is_connected && c.actions.size() == sent);
    }
    {   // Something else happens during a change of the rate, each time it leaves the lock free.
        unsigned pauses = 0;
        for (int what = 0; what < 6; what++) for (int k = 0; ; k++) {
            Card c; RedNaviProbe *p = rates(c, 144); c.dark = [&] { expect_rate(c, 60); }; p->sleeps = 0; p->at_sleep = k; uint32_t levels = both;
            p->meanwhile = [&] {
                if (what == 0) p->dualDesktop(false);
                if (what == 1) { p->hdmiHotplug(levels = hdmi_only); p->hdmiHotplug(levels); p->card.r[B2 + 0x1f34] = 0; }
                if (what == 2) { IOLockLock(p->modeLock); p->hdmiProgram(p->selMode); IOLockUnlock(p->modeLock); }
                if (what == 3) RedNaviProbe::powerChange(p, nullptr, kIOMessageSystemWillRestart, nullptr, nullptr, 0);
                if (what == 4) { p->hdmiHotplug(hdmi_only); p->hdmiHotplug(both); p->dualAuto(both); assert(p->hdmi_connected); }      // the pin goes for one poll as the picture changes
                if (what == 5) { assert(p->setModeLive(1) != kIOReturnSuccess && p->headSetHz(165) != kIOReturnSuccess && p->dualDesktopStart() == kIOReturnBusy); }
                c.cancelled = what == 0 || what == 3;
            };
            p->edidInfo.mode_count = 2;
            const IOReturn rc = p->headSetHz(60);
            if (p->sleeps <= k) { assert(rc == kIOReturnSuccess); break; }
            pauses++;
            assert(!p->headStarting && !p->lock.held && p->is_connected == p->stage.heads[1].on && p->is_connected == (p->head2 == head2_plane) && (rc == kIOReturnSuccess || p->head2Mode.refresh_hz == 144));
            if (!p->is_connected) { assert(p->head2 == head2_off); c.assert_off(); }
            if (what == 0 || what == 3) assert(!p->is_connected);
            if (what >= 4) assert(rc == kIOReturnSuccess && p->is_connected && p->head2Mode.refresh_hz == 60 && !p->sets);
            p->at_sleep = -1; expect_rate(c, p->head2Mode.refresh_hz); tick(p, both, 20); assert(p->is_connected == (what != 0 && what != 3));
        }
        assert(pauses > 20); printf("dual_train_test: %u interruptions of a change of the rate\n", pauses);
    }
    {   // HDMI takes no other mode while a start is under way: its picture may lie where the black image is being written.
        Card c; RedNaviProbe *p = boot(c); p->edidInfo.mode_count = 2; p->headStarting = true; assert(p->setModeLive(1) == kIOReturnUnsupportedMode && !p->sets);
    }
    {   // Something else happens during a start, each time it leaves the lock free: it ends with everything on or everything off, and comes back only where it should.
        unsigned pauses = 0;
        for (int what = 0; what < 6; what++) for (int k = 0; ; k++) {
            Card c; c.fail_tries = 1; c.no_sync = what == 5; RedNaviProbe *p = boot(c); p->at_sleep = k; uint32_t levels = both; IOReturn second = kIOReturnSuccess; size_t sent = 0; uint64_t at = 0;
            p->meanwhile = [&] {
                if (what == 0) p->dualDesktop(false);
                if (what == 1) { p->hdmiHotplug(levels = hdmi_only); p->hdmiHotplug(levels); }
                if (what == 2) { IOLockLock(p->modeLock); p->hdmiProgram(p->selMode); IOLockUnlock(p->modeLock); }
                if (what == 3) second = p->dualDesktop(true);
                if (what == 4) { const uint64_t from = c.us; RedNaviProbe::powerChange(p, nullptr, kIOMessageSystemWillRestart, nullptr, nullptr, 0); assert(c.us - from >= 1000000); }     // it waits for the start to end
                if (what == 5) p->headAuto.want = false;                                    // the first moment of that
                c.cancelled = what == 0 || what == 4 || what == 5; at = c.us;
                sent = c.actions.size();
            };
            tick(p, hdmi_only, 2); tick(p, both, 6);
            if (what == 5 && at && p->shown["dual-desktop"]["result"] != desktop_ok) assert(p->shown["dual-desktop"]["at_ms"] - at / 1000 < 150);
            if (p->sleeps <= k) break;
            pauses++;
            assert(p->is_connected == (p->head2 == head2_plane) && p->is_connected == p->stage.heads[1].on && !p->headStarting);
            if (!p->is_connected) { assert(p->head2 == head2_off); c.assert_off(); }
            if (what == 0 || what == 4) assert(!p->is_connected && c.actions.size() <= sent + 1);      // not one step further: at most the transmitter goes off
            if (what == 3) assert(second == kIOReturnBusy && p->is_connected);
            p->at_sleep = -1; tick(p, both, 20); if (what != 5) assert(p->is_connected == (what != 0 && what != 4));
        }
        assert(pauses > 40); printf("dual_train_test: %u interruptions of a start\n", pauses);
    }
    assert(image_pixel(0, 0) == 0xffffff && image_pixel(1919, 1079) == 0xffffff && image_pixel(100, 540) != image_pixel(1800, 540));
    assert(rn_scanout_stride(1920, 1080) * 3 <= kRNCursorVramOff - kRNScanoutVramOff && !rn_scanout_uses_high(rn_scanout_stride(1920, 1080)));     // the image's place is free
    puts("dual_train_test: ok");
}
