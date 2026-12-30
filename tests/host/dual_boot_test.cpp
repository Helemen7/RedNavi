// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// The start with both cables in: RedNaviProbe::dualBoot() and the polls after it, cut out of kern_probe.cpp unchanged.
#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "asic.h"
#include "dual_pipe.h"
#include "dual_rates.h"
#include "rn_dsc.h"
#include "edid.h"
#include "hdmi_mode.h"
#include "rn_dual_state.h"

#define IOLog(...) do { } while (0)
#define IOSleep(x) do { } while (0)
constexpr uint32_t B2 = 0x34c0;
struct Lock { bool held {false}; };
static void IOLockLock(Lock *l) { assert(!l->held); l->held = true; }
static void IOLockUnlock(Lock *l) { assert(l->held); l->held = false; }
struct OSData { size_t n; static OSData *withBytes(const void *, size_t n) { return new OSData {n}; } void release() { delete this; } };

enum { kIOReturnSuccess };
struct RedNaviProbe {
    std::map<std::string, uint32_t> args {{"rednavi_dual_boot", 1}, {"rednavi_dual_fb", 1}};
    rn_asic_board theBoard {}, *board = &theBoard;
    Lock lock, *modeLock = &lock;
    bool right_board {true}, dpActive {true}, hdmiModeset {true}, dmubUp {true}, hdmiRelink {true}, hdmiLost {false}, txFailed {false};
    uint32_t dmubTimeouts {0}, plugged {1u << 0 | 1u << 4}, selPitch {1920};
    const char *hdmiCaller {"?"};
    const rn_dp_path *lit {nullptr};
    int selIndex {9}, edid_fails {0}, set_fails {0}, line {-1}, painted {0};
    rn_dual::Auto headAuto {};
    bool dpFirst {false}, headMenu {true};
    rn_mode selMode = rn_dual::mode_60, head2Mode = rn_dual::mode_144;
    const rn_dual::Capture *head2Capture {nullptr};
    std::vector<uint8_t> monitor;
    std::vector<std::string> did;                       // every step that touches the card
    std::map<std::string, uint32_t> out;
    std::string shown;
    RedNaviProbe() { theBoard.hdmi[0] = {1, 1, 2}; theBoard.hdmi[1] = {3, 3, 0}; theBoard.dp = {4, 4, 5, 19, 4, 4}; theBoard.dp_other = {3, 0, 4, 19, 4, 0}; lit = &theBoard.dp; }

    bool bootArg(const char *k, uint32_t *v, int) { if (!args.count(k)) return false; *v = args[k]; return true; }
    bool dualBoard(uint32_t *b) { *b = B2; return right_board; }
    const rn_dp_path &dpNow() const { return *lit; }
    const rn_dp_path *head2Path {nullptr};
    const rn_dp_path &head2Dp() const { return head2Path ? *head2Path : board->dp; }
    bool dualDp2 {false}, headStarting {false}, dpFirstGaveUp {false};
    uint32_t head2 {0};
    struct { struct { bool on; } heads[2]; } stage {};
    void dualChoose(uint32_t);
    rn_dual::RateHold rateHold {};
    const char *dpSay(const char *a, const char *b) const { return &dpNow() == &board->dp_other ? b : a; }
    void mark(const char *) { assert(lock.held); }
    void setProperty(const char *k, const char *v) { assert(!strcmp(k, "dual-dp")); named = v; }
    std::string named;
    uint32_t rd(uint32_t byte) { assert(lock.held); const uint32_t d = byte / 4 - B2 - 0x1f14; assert(d < 40 && !(d % 8)); return plugged >> d / 8 & 1 ? 0xf12 : 0xf02; }
    bool readEdidI2c(uint32_t l, uint8_t *o, uint32_t max, uint32_t *n) {
        assert(lock.held && did.empty()); line = static_cast<int>(l);
        if (edid_fails-- > 0) return false;
        assert(monitor.size() <= max); memcpy(o, monitor.data(), monitor.size()); *n = static_cast<uint32_t>(monitor.size()); return true;
    }
    bool getProperty(const char *k) { assert(!strcmp(k, "dp-tx-fail")); return txFailed; }
    void setProperty(const char *k, OSData *d) { assert(!strcmp(k, "edid")); shown += "edid" + std::to_string(d->n) + " "; }
    void publishModes(const uint8_t *e, size_t n) { assert(n == monitor.size() && !memcmp(e, monitor.data(), n)); shown += "modes "; }
    void dpLeave() { assert(lock.held && dpActive); did.push_back("leave"); dpActive = false; }
    bool hdmiProgram(const rn_mode &m, const rn_hdmi::Link *to = nullptr) {
        assert(lock.held && !dpActive && rn_dual::mode_ok(m) && !strcmp(hdmiCaller, "boot"));
        did.push_back(to ? "link" + std::to_string(to->phy) + std::to_string(to->fe) + std::to_string(to->hpd) : "mode"); selPitch = 1920;
        return set_fails-- <= 0;
    }
    void fillScanout() { painted++; }
    void dualBoot(), dualEarly();
    uint32_t dpFirstHz {60};
    int dpModeIndex(uint32_t) const; bool dpFirstSetRate(uint32_t);
    rn_edid_info edidInfo {}; bool clock_ok {true}; int dp_fails {0}; uint32_t dpMaxRate {0x14}, dpDsc {0}; uint8_t dpLanes {4}; bool dpFast {false};
    unsigned dpTries(const rn_mode &, rn_dp::Try out[3]) const;
    bool dispclkFloor(const rn_mode &m) { assert(lock.held); return clock_ok && (m.refresh_hz != 165 || clock165); } bool clock165 {true};
    void uclkApply(bool top) { assert(lock.held && top); did.push_back("clock"); }
    bool dpProgram(const rn_mode &m) { assert(lock.held); did.push_back("dp" + std::to_string(m.refresh_hz)); if (dp_fails-- > 0) return false; selMode = m; return true; }
    bool hdmiPipe {true}, head_there {true}; int makes {0}, starts {0}, start_fails {0}; int one {0}, *headObj {nullptr};
    void headMake() { makes++; headObj = head_there ? &one : nullptr; }
    int dualDesktopStart(bool boot) { assert(boot && !lock.held && headObj); return start_fails-- > 0 ? 1 : (starts++, kIOReturnSuccess); }
    void run() { dualBoot(); assert(!lock.held); }
};
static void rnPublish(RedNaviProbe *p, const char *k, const char *const *n, const uint32_t *v, uint32_t c) { assert(!strcmp(k, "dual-boot")); p->out.clear(); for (uint32_t i = 0; i < c; i++) p->out[n[i]] = v[i]; }
#include "dual_boot_body.inc"

// A monitor with one detailed timing.
static std::vector<uint8_t> edid(bool hd60) {
    std::vector<uint8_t> e(128);
    const uint8_t head[] = {0, 255, 255, 255, 255, 255, 255, 0}; memcpy(&e[0], head, 8);
    e[18] = 1; e[19] = 3; e[20] = 0x80;
    for (int i = 38; i < 54; i++) e[static_cast<size_t>(i)] = 1;
    uint8_t d[18] = {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0, 0xdc, 0x0c, 0x11, 0, 0, 0x1e};
    if (!hd60) { d[0] = 0x6a; d[1] = 0x18; }          // another clock
    memcpy(&e[54], d, 18);
    uint8_t sum = 0; for (uint8_t b : e) sum = static_cast<uint8_t>(sum + b);
    e[127] = static_cast<uint8_t>(-sum);
    return e;
}

int main() {
    using V = std::vector<std::string>;
    const auto refused = [](RedNaviProbe &p, uint32_t why) {
        p.run();
        assert(p.did.empty() && p.dpActive && p.shown.empty() && p.selIndex == 9 && !p.painted && p.hdmiRelink && !p.hdmiLost && p.out["result"] == why && !p.out["moved"]);
    };
    {   // As on 2026-12-26: DP-1 lit, HDMI-A-4 dark with its monitor there.
        RedNaviProbe p; p.monitor = edid(true); p.run();
        assert(p.did == (V {"leave", "link330", "mode"}) && p.line == 0 && p.shown == "edid128 modes " && p.selIndex == 0 && !p.hdmiRelink && !p.hdmiLost && !p.painted);
        assert(p.out["result"] == 0 && p.out["moved"] == 1 && p.out["phy"] == 3 && p.out["mode_sets"] == 2);
        // DP-1 follows without its cable being touched, once the rest is ready.
        assert(!p.headAuto.tries); p.headAuto.want = true;
        for (int i = 0; i < 100; i++) assert(!rn_dual::auto_step(p.headAuto, true, false, false));
        for (uint32_t i = 1; i <= rn_dual::auto_wait; i++) assert(rn_dual::auto_step(p.headAuto, true, false, true) == (i == rn_dual::auto_wait));
    }
    { RedNaviProbe p; p.monitor = edid(true); p.plugged = 1u << 2 | 1u << 4; p.run(); assert(p.line == 2 && p.did[1] == "link112"); }       // the other HDMI connector
    { RedNaviProbe p; p.monitor = edid(true); p.selPitch = 2560; p.run(); assert(p.painted == 1); }
    { RedNaviProbe p; p.monitor = edid(true); p.edid_fails = 2; p.run(); assert(p.did.size() == 3); }
    { RedNaviProbe p; p.monitor = edid(true); p.set_fails = 1; p.run(); assert(p.did.size() == 3 && !p.hdmiLost); }
    { RedNaviProbe p; p.monitor = edid(true); p.set_fails = 2; p.run(); assert(p.did == (V {"leave", "link330", "mode", "mode"}) && !p.hdmiLost && p.out["result"] == 0 && p.out["mode_sets"] == 3); }
    { RedNaviProbe p; p.monitor = edid(true); p.set_fails = 9; p.run(); assert(p.did.size() == 4 && p.hdmiLost && p.hdmiRelink && p.out["result"] == 5 && p.out["moved"] == 1); }      // the poll goes on trying
    // Refused before the first write: DP-1 stays the only screen.
    { RedNaviProbe p; p.monitor = edid(true); p.plugged = 1u << 4; refused(p, 1); assert(p.line == -1); }
    { RedNaviProbe p; p.monitor = edid(true); p.hdmiModeset = false; refused(p, 2); }
    { RedNaviProbe p; p.monitor = edid(true); p.dmubUp = false; refused(p, 2); }
    { RedNaviProbe p; p.monitor = edid(true); p.dmubTimeouts = 1; refused(p, 2); }
    { RedNaviProbe p; p.monitor = edid(true); p.txFailed = true; refused(p, 2); }
    { RedNaviProbe p; p.monitor = edid(true); p.lit = &p.theBoard.dp_other; refused(p, 2); }                // DP-2 is lit: only DP-1 has a second head
    { RedNaviProbe p; p.monitor = edid(true); p.edid_fails = 3; refused(p, 3); }
    { RedNaviProbe p; p.monitor = edid(false); refused(p, 4); }
    { RedNaviProbe p; p.monitor = edid(true); p.monitor[127] ^= 1; refused(p, 4); }
    {   // The firmware lit HDMI: nothing to move, and DP-1 still starts by itself.
        RedNaviProbe p; p.dpActive = false; p.hdmiRelink = false; p.run(); assert(p.did.empty() && p.line == -1 && p.headAuto.arrived && p.out["result"] == 0 && !p.out["moved"]);
    }
    for (const char *k : {"rednavi_dual_boot", "rednavi_dual_fb"}) for (uint32_t v : {0u, 2u, 3u, 99u}) {
        if (v == 2 && !strcmp(k, "rednavi_dual_boot")) continue;
        RedNaviProbe p; p.monitor = edid(true); if (v == 99) p.args.erase(k); else p.args[k] = v;
        p.run(); assert(p.did.empty() && p.out.empty() && !p.headAuto.arrived && p.dpActive);
    }
    { RedNaviProbe p; p.monitor = edid(true); p.right_board = false; p.run(); assert(p.did.empty() && p.out.empty() && !p.headAuto.arrived); }
    {   // rednavi_dual_boot=2: the same move, then DP-1 before macOS. A start that fails is tried once more, then the poll has it.
        RedNaviProbe p; p.monitor = edid(true); p.args["rednavi_dual_boot"] = 2; p.run(); assert(p.did == (V {"leave", "link330", "mode"}) && p.headAuto.arrived);
        p.dualEarly(); assert(p.starts == 1 && p.makes == 1);
        p.start_fails = 1; p.dualEarly(); assert(p.starts == 2); p.start_fails = 9; p.dualEarly(); assert(p.starts == 2 && p.start_fails == 7);
    }
    for (int without = 0; without < 6; without++) {
        RedNaviProbe p; p.args["rednavi_dual_boot"] = without == 1 ? 1 : without == 2 ? 3 : 2; p.dpActive = without == 3; p.hdmiPipe = without != 4; p.head_there = without != 5;
        p.dualEarly(); assert(p.starts == !without && p.makes == (!without || without == 5));
    }
    // rednavi_dp_first=1: DP-1 at 60, 144 or 165 Hz stays, nothing is touched, and the second screen is for HDMI at 60.
    for (const rn_mode &m : {rn_dual::mode_60, rn_dual::mode_144, rn_dual::mode_165}) {
        RedNaviProbe p; p.monitor = edid(true); p.args["rednavi_dp_first"] = 1; p.args["rednavi_dual_boot"] = 2; p.selMode = m; p.run();
        assert(p.did.empty() && p.dpActive && p.dpFirst && p.line == -1 && p.headAuto.arrived && !p.headMenu && p.rateHold.boot && rn_dual::same_timing(p.head2Mode, rn_dual::mode_60) && p.out["dp_first"] == 1 && !p.out["moved"]);
        p.dualEarly(); assert(p.starts == 1);
    }
    for (int why = 0; why < 5; why++) {       // Anything else is as without it: the move to HDMI.
        RedNaviProbe p; p.monitor = edid(true); p.args["rednavi_dp_first"] = why == 0 ? 2 : 1;
        if (why == 1) p.selMode.refresh_hz = 120, p.selMode.pclk_khz = 297000;
        if (why == 2) p.lit = &p.theBoard.dp_other;
        if (why == 3) p.hdmiModeset = false;
        if (why == 4) { p.dpActive = false; p.hdmiRelink = false; }
        p.run(); assert(!p.dpFirst && p.headMenu);
        assert(why <= 1 ? p.out["moved"] == 1 : p.did.empty());
    }
    for (int why = 0; why < 6; why++) {       // DP-1 as screen 0 goes to 144 Hz when rednavi_dual_hz asked for it
        RedNaviProbe p; p.monitor = edid(true); p.args["rednavi_dp_first"] = 1; p.selMode = rn_dual::mode_60; p.head2Mode = why == 1 ? rn_dual::mode_60 : rn_dual::mode_144;
        p.edidInfo.mode_count = 2; p.edidInfo.modes[0] = rn_dual::mode_60; p.edidInfo.modes[1] = rn_dual::mode_144;
        if (why == 2) p.dpLanes = 1;
        if (why == 3) p.clock_ok = false;
        if (why == 4) p.dp_fails = 1;
        if (why == 5) p.edidInfo.mode_count = 1;
        p.run(); assert(p.dpFirst && rn_dual::same_timing(p.head2Mode, rn_dual::mode_60));
        if (!why) assert(p.did == (V {"clock", "dp144"}) && p.selIndex == 1 && p.out["hz"] == 144);
        else if (why == 4) assert(p.did == (V {"clock", "dp144", "dp60"}) && p.selIndex == 9 && p.out["hz"] == 60);
        else assert(p.did.empty() && p.selIndex == 9 && p.out["hz"] == 60);
    }
    for (int why = 0; why < 7; why++) {       // rednavi_dual_hz=165: in one step, and 144 where 165 cannot be done
        RedNaviProbe p; p.monitor = edid(true); p.args["rednavi_dp_first"] = 1; p.selMode = why == 5 ? rn_dual::mode_144 : why == 6 ? rn_dual::mode_165 : rn_dual::mode_60; p.head2Mode = why == 6 ? rn_dual::mode_144 : rn_dual::mode_165;
        p.edidInfo.mode_count = 3; p.edidInfo.modes[0] = rn_dual::mode_60; p.edidInfo.modes[1] = rn_dual::mode_144; p.edidInfo.modes[2] = rn_dual::mode_165;
        if (why == 1) p.clock165 = false;
        if (why == 2) p.dp_fails = 1;
        if (why == 3) p.edidInfo.mode_count = 2;
        if (why == 4) p.clock_ok = false;
        p.run(); assert(p.dpFirst && p.rateHold.boot && rn_dual::same_timing(p.head2Mode, rn_dual::mode_60) && !p.head2Capture);
        const uint32_t hz = why == 0 || why == 5 || why == 6 ? 165 : why == 4 ? 60 : 144;
        assert(p.selMode.refresh_hz == hz && p.dpFirstHz == hz && p.out["hz"] == hz);
        if (why == 0 || why == 5) assert(p.did == (V {"clock", "dp165"}) && p.selIndex == 2);
        if (why == 1 || why == 3) assert(p.did == (V {"clock", "dp144"}) && p.selIndex == 1);
        if (why == 2) assert(p.did == (V {"clock", "dp165", "dp60", "clock", "dp144"}) && p.selIndex == 1);
        if (why == 4 || why == 6) assert(p.did.empty());                                         // never down from what the firmware lit
    }
    {   // rednavi_dual_dp2=1, the firmware lit DP-2: the same as with DP-1, moved to HDMI or kept as the first screen.
        RedNaviProbe p; p.monitor = edid(true); p.dualDp2 = true; p.lit = &p.theBoard.dp_other; p.plugged = 1u << 0 | 1u << 3; p.run();
        assert(p.did == (V {"leave", "link330", "mode"}) && p.out["result"] == 0 && p.out["moved"] == 1 && &p.head2Dp() == &p.theBoard.dp_other && p.named == "DP-2");
        RedNaviProbe q; q.monitor = edid(true); q.dualDp2 = true; q.lit = &q.theBoard.dp_other; q.plugged = 1u << 0 | 1u << 3; q.args["rednavi_dp_first"] = 1; q.args["rednavi_dual_boot"] = 2; q.run();
        assert(q.did.empty() && q.dpActive && q.dpFirst && q.out["dp_first"] == 1 && &q.head2Dp() == &q.theBoard.dp_other);
        // The firmware lit HDMI: DP-2 is chosen from its pin before the early start.
        RedNaviProbe r; r.dualDp2 = true; r.dpActive = false; r.hdmiRelink = false; r.plugged = 1u << 0 | 1u << 3; r.args["rednavi_dual_boot"] = 2; r.run(); assert(r.did.empty() && &r.head2Dp() == &r.theBoard.dp_other);
        RedNaviProbe t; t.monitor = edid(true); t.dualDp2 = true; t.run(); assert(t.out["moved"] == 1 && &t.head2Dp() == &t.theBoard.dp && t.named.empty());      // DP-1 lit: nothing differs
        RedNaviProbe u; u.monitor = edid(true); u.dualDp2 = true; u.dpActive = false; u.theBoard.dp_other.lanes = 0; u.plugged = 1u << 0 | 1u << 3; u.run(); assert(!u.head2Path);      // a board without a second connector
    }
    puts("dual boot ok");
}
