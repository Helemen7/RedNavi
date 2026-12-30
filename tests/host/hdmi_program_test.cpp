// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// hdmiProgram() itself (tests/host/dual_train_extract.py cuts it out): the connector it lights must take its pixels from the first pipe, whatever drove that connector before.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "dual_modes.h"
#include "dual_pipe.h"
#include "edid.h"
#include "hdmi_mode.h"

constexpr uint32_t B1 = 0xc0, B2 = 0x34c0, kRNHwIdDmu = 1;
static void IOSleep(unsigned) {}
static void IODelay(unsigned) {}
static void IOLog(const char *, ...) {}
static std::map<std::string, uint32_t> shown;
static void rnPublish(void *, const char *what, const char *const *n, const uint32_t *v, unsigned count) {
    assert(!strcmp(what, "hdmi-modeset-last"));
    for (unsigned i = 0; i < count; i++) shown[n[i]] = v[i];
}

struct RedNaviProbe {
    std::map<uint32_t, uint32_t> r;
    std::vector<uint32_t> commands;                 // the PHY of each transmitter command
    bool hdmiModeset {true}, liveSwitch {false}, hdmiFresh {false}, dmubUp {true};
    uint32_t dmubTimeouts {0}, frame {0};
    const char *hdmiCaller = "test";
    rn_hdmi::Link hdmiLink {3, 3, 0};
    rn_hdmi::PipeBaseline hdmiBase {};
    bool ipBase(uint32_t, uint32_t *out, uint32_t i) { *out = i == 1 ? B1 : B2; return true; }
    static uint32_t fe(uint32_t n) { return B2 + 0x208b + n * 0x100; }
    uint32_t rd(uint32_t byte) {
        const uint32_t d = byte / 4;
        if (d == B2 + 0x1b4c) return r[B2 + 0x1b41] & 1 ? ++frame : frame;
        if (d == B2 + 0x1b41) return (r[d] & ~0x10000u) | (r[d] & 1) << 16;
        if (d == B2 + 0x05f3) return r[d] | 0xa;
        return r[d];
    }
    void wr(uint32_t byte, uint32_t v) { r[byte / 4] = v; }
    bool settle(const char *, uint32_t byte, uint32_t mask, uint32_t want, unsigned) {
        for (uint32_t n = 0; n < 5; n++) if (byte / 4 == B2 + 0x2091 + n * 0x100) return true;
        return (rd(byte) & mask) == want;
    }
    bool hdmiKeep {false}; int stops {0};
    void dualStop() { stops++; }                              // as the real one, it leaves DIG_FE_CNTL of the second screen alone
    void trace(const char *) {}
    void traceKey(const char *, const char *) {}
    void applyMode(const rn_mode &) {}
    void dispclkRaise(const rn_mode &) {}
    void pipeTiming(const rn_hdmi::PipeRegs &) {}
    bool hdmiCmd(uint8_t *) { return true; }
    bool hdmiProgram(const rn_mode &m, const rn_hdmi::Link *moveTo = nullptr);
    // The connector as dualHdmiOn() leaves it.
    void second(uint32_t n) { for (size_t i = 0; i < 7; i++) r[B2 + rn_hdmi::kStreamEncoderRegs[i] + n * 0x100] = rn_dual::hdmi_stream_values[i]; r[fe(n)] |= rn_hdmi::kFeSymclkOn; }
};
#include "hdmi_program_body.inc"

int main() {
    const rn_hdmi::Link port[2] = {{1, 1, 2}, {3, 3, 0}};
    const auto first = [](RedNaviProbe &p, const rn_hdmi::Link &to) {
        assert(p.hdmiProgram(rn_dual::mode_60, &to) && p.hdmiProgram(rn_dual::mode_60));          // a link built anew gets the mode twice
        assert(!(p.r[RedNaviProbe::fe(to.fe)] & 0x77) && !(shown["encoder"] & 7) && p.hdmiLink.fe == to.fe && !p.liveSwitch);
        assert(p.r[B2 + 0x20b1 + to.phy * 0x100] & 1u << (8 + to.fe));
        { const int was = p.stops; assert(was); p.hdmiKeep = true; assert(p.hdmiProgram(rn_dual::mode_60) && p.stops == was); p.hdmiKeep = false; }      // the caller has taken the second desktop's picture down itself
    };
    for (const auto &was : port) for (const auto &to : port) {
        {   // DisplayPort was the first screen and this connector the second, twice over; then DisplayPort goes.
            RedNaviProbe p; p.hdmiBase.mode = rn_dual::mode_60; p.hdmiLink = was; p.hdmiFresh = true;
            for (int i = 0; i < 3; i++) { p.second(was.fe); p.second(to.fe); first(p, to); p.hdmiLink = to; }
            for (size_t i = 1; i < 7; i++) assert(p.r[B2 + rn_hdmi::kStreamEncoderRegs[i] + to.fe * 0x100] == rn_hdmi::kStreamEncoderValues[i]);
        }
        {   // Lit by the firmware: its values go along, as before.
            RedNaviProbe p; p.hdmiBase.mode = rn_dual::mode_60; p.hdmiLink = was;
            for (size_t i = 0; i < 7; i++) p.r[B2 + rn_hdmi::kStreamEncoderRegs[i] + was.fe * 0x100] = i ? 0x100u + static_cast<uint32_t>(i) : 0x01000100u;
            p.second(4); first(p, to);
            for (size_t i = 1; i < 7; i++) assert(p.r[B2 + rn_hdmi::kStreamEncoderRegs[i] + to.fe * 0x100] == 0x100u + i);
        }
    }
    puts("hdmi_program_test: ok");
}
