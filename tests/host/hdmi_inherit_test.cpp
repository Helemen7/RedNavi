// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// hdmiInherit() itself (tests/host/dual_train_extract.py cuts it out): with a monitor on each HDMI connector the EDID must be the one of the monitor whose picture is taken over, whatever
// line the firmware read last. The other monitor's EDID gives both screens one name (seen on hardware, 2026-12-29).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include "asic.h"
#include "dual_modes.h"
#include "rn_dual_state.h"
#include "edid.h"
#include "hdmi_mode.h"

constexpr uint32_t B1 = 0xc0, B2 = 0x34c0, kRNHwIdDmu = 1, kIOPCIConfigDeviceID = 2;
constexpr uint64_t kRNVramMcBase = 0x8000000000ull, kRNScanoutVramOff = 0x08000000ull;
static uint64_t nowNs;
static void IOSleep(unsigned ms) { nowNs += ms * 1000000ull; }
static void IOLog(const char *, ...) {}
static bool bootArg(const char *, void *, size_t) { return false; }
static void clock_get_uptime(uint64_t *t) { *t = nowNs; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static std::map<std::string, uint32_t> shown;
static void rnPublish(void *, const char *what, const char *const *n, const uint32_t *v, unsigned count) {
    if (!strcmp(what, "hdmi-inherit")) for (unsigned i = 0; i < count; i++) shown[n[i]] = v[i];
}
struct OSData {
    std::string bytes;
    static OSData *withBytes(const void *p, uint32_t n) { return new OSData {std::string(static_cast<const char *>(p), n)}; }
    void release() { delete this; }
};
struct Pci { uint32_t configRead16(uint32_t) { return 0x747e; } };

struct RedNaviProbe {
    std::map<uint32_t, uint32_t> r;
    std::string monitor[5], edid;                   // what answers on each DDC line, and what the driver published
    uint32_t reads[5] {};
    const rn_asic_board *board {nullptr};
    Pci card, *pci = &card;
    rn_dual::State dual {};
    void *modeLock {nullptr};
    bool dualHdmi {true}, keepConsole {false}, hdmiPipe {false}, pipeReady {false}, hdmiModeset {false}, dpActive {false}, dpProbed {false}, hdmiRelink {false}, hdmiFresh {false};
    rn_mode selMode {};
    rn_edid_info edidInfo {};
    int selIndex {-1};
    uint32_t selPitch {0}, dpPrefetchBase {0}, selRate {0}, dpLanes {0};
    struct { struct { uint32_t front; } heads[2]; } stage {};
    struct RegSave { uint32_t off, value; } dpSaved[8];
    size_t dpSavedCount {0};
    const rn_dp_path *dpPath {nullptr}, *dpWaiting {nullptr};
    rn_hdmi::Link hdmiLink {9, 9, 9};
    bool ipBase(uint32_t, uint32_t *out, uint32_t i) { *out = i == 1 ? B1 : B2; return true; }
    uint32_t rd(uint32_t byte) {
        const uint32_t d = byte / 4;
        if (d == B2 + 0x1b4c) return static_cast<uint32_t>(nowNs * 60 / 1000000000ull);
        // A stream encoder of a stopped or unpaired block must not be read.
        for (uint32_t fe = 0; fe < 5; fe++) if (d == B2 + 0x208b + fe * 0x100) {
            bool live = false;
            for (uint32_t be = 0; be < 5; be++) live |= (r[B1 + 0xa0 + be] & 1) && (r[B2 + 0x20b1 + be * 0x100] >> 8 & 0x7f) == 1u << fe;
            assert(live);
        }
        return r[d];
    }
    void wr(uint32_t byte, uint32_t v) { r[byte / 4] = v; }
    void setProperty(const char *key, OSData *d) { if (!strcmp(key, "edid")) edid = d->bytes; }
    void setProperty(const char *, const char *) {}
    void setProperty(const char *, uint64_t, unsigned) {}
    void publishModes(const uint8_t *e, size_t n) { assert(!rn_edid_parse(e, n, &edidInfo)); }
    bool readEdidI2c(uint32_t line, uint8_t *out, uint32_t max, uint32_t *len) {
        assert(line < 5); reads[line]++;
        if (monitor[line].empty()) return false;
        assert(monitor[line].size() <= max);
        memcpy(out, monitor[line].data(), monitor[line].size()); *len = static_cast<uint32_t>(monitor[line].size());
        return true;
    }
    bool hdmiPrepare(const rn_hdmi::Link &link) { hdmiLink = link; return true; }
    void fillScanout() {}
    // DisplayPort, not reached here
    void dpAuxPads(const rn_dp_path &, uint32_t *) { assert(false); }
    bool readEdidAux(uint32_t, uint8_t *, uint32_t, uint32_t *) { assert(false); return false; }
    void dpCaps(uint32_t) { assert(false); }
    bool dpcdRead(uint32_t, uint32_t, uint8_t *, uint32_t) { assert(false); return false; }
    void dpPublishRegs(const char *) { assert(false); }
    bool hdmiInherit(bool look = false);

    void lit(const rn_hdmi_path &c, uint32_t otg) {
        r[B1 + 0xa0 + c.phy] = 1;
        r[B2 + 0x20b1 + c.phy * 0x100] = static_cast<uint32_t>(c.hpd) << 28 | 3u << 16 | 1u << (8 + c.fe);
        r[B2 + 0x208b + c.fe * 0x100] = otg;
    }
    void pipe(uint32_t used, uint32_t lines) {      // 1920x1080 at 60 Hz on the first pipe; the DDC line used last and the ones with a clock
        r[B2 + 0x1b85] = 0x100; r[B2 + 0x1b41] = 1; r[B2 + 0x1b2a] = 2199; r[B2 + 0x1b2f] = 1124;
        r[B2 + 0x1b2b] = 192u << 16 | 2112; r[B2 + 0x1b36] = 41u << 16 | 1121;
        r[B2 + 0x05ea] = 1080u << 16 | 1920; r[B2 + 0x0607] = 1919; r[B2 + 0x05e5] = 8;
        r[B2 + 0x1e98] = used << 8;
        for (uint32_t i = 0; i < 5; i++) if (lines & 1u << i) r[B2 + 0x1ea2 + i * 2] = 0x03e80002;
    }
};
#include "hdmi_inherit_body.inc"

static std::string monitorNamed(char id) {          // 1080p60 only, a product code of its own
    static const uint8_t head[8] = {0, 255, 255, 255, 255, 255, 255, 0}, dtd[18] = {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0, 0, 0, 0, 0, 0, 0x1e};
    std::string e(128, '\0');
    memcpy(&e[0], head, 8); e[10] = id; e[18] = 1; e[19] = 3; e[20] = '\x80'; memcpy(&e[54], dtd, 18);
    uint8_t sum = 0; for (char c : e) sum = static_cast<uint8_t>(sum + static_cast<uint8_t>(c));
    e[127] = static_cast<char>(-sum);
    return e;
}

int main() {
    rn_asic_board board {};                         // the HDMI connectors of the RX 7800 XT (asic_navi32.cpp)
    board.pci_device = 0x747e; board.hdmi[0] = {1, 1, 2}; board.hdmi[1] = {3, 3, 0};
    const std::string name[2] = {monitorNamed('i'), monitorNamed('L')};
    const auto fresh = [&](uint32_t used, uint32_t lines) { RedNaviProbe p; p.board = &board; p.pipe(used, lines); for (int i = 0; i < 2; i++) p.monitor[board.hdmi[i].hpd] = name[i]; return p; };
    for (int on = 0; on < 2; on++) for (int used = 0; used < 2; used++) for (uint32_t lines : {5u, 1u, 4u}) {
        const rn_hdmi_path &c = board.hdmi[on], &last = board.hdmi[used];
        RedNaviProbe p = fresh(last.hpd, lines); p.lit(c, 0);
        assert(p.hdmiInherit() && p.edid == name[on] && shown["ddc_line"] == c.hpd && !p.reads[board.hdmi[!on].hpd]);
        assert(p.hdmiLink.phy == c.phy && p.hdmiLink.hpd == c.hpd && p.dualHdmi);
        RedNaviProbe look = fresh(last.hpd, lines); look.lit(c, 0);
        assert(look.hdmiInherit(true) && look.edid == name[on] && !look.hdmiPipe);
    }
    for (int first = 0; first < 2; first++) {       // both lit: the picture taken over is the one the first timing generator feeds
        RedNaviProbe p = fresh(board.hdmi[!first].hpd, 5); p.lit(board.hdmi[first], 0); p.lit(board.hdmi[!first], 1);
        assert(p.hdmiInherit() && p.edid == name[first] && p.hdmiLink.phy == board.hdmi[first].phy && !p.dualHdmi);
    }
    {   // The line of the table does not answer: the one the firmware used, as before.
        RedNaviProbe p = fresh(3, 8); p.monitor[2].clear(); p.monitor[0].clear(); p.monitor[3] = name[0]; p.lit(board.hdmi[0], 0);
        assert(p.hdmiInherit() && p.edid == name[0] && shown["ddc_line"] == 3 && p.reads[2] == 3 && p.reads[3] == 1);
        RedNaviProbe none = fresh(2, 4); none.monitor[2].clear(); none.lit(board.hdmi[0], 0);
        assert(!none.hdmiInherit() && shown["step"] == 3 && none.reads[2] == 3 && !none.reads[0] && none.edid.empty());
    }
    for (int known = 0; known < 3; known++) {       // no board, a board without HDMI rows (also PHY 0), a connector that is not in them: as before
        rn_asic_board other {}; if (known == 2) other = board;
        RedNaviProbe p = fresh(0, 5); p.board = known ? &other : nullptr; p.lit({static_cast<uint8_t>(known == 2 ? 2 : 0), 0, 1}, 0);
        assert(p.hdmiInherit() && shown["ddc_line"] == 0);
        RedNaviProbe one = fresh(4, 4); one.board = p.board; one.lit({static_cast<uint8_t>(known == 2 ? 2 : 0), 0, 1}, 0);      // the line used last has no clock: the only one that has
        assert(one.hdmiInherit() && shown["ddc_line"] == 2);
    }
    puts("hdmi_inherit_test: ok");
}
