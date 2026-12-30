// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// Whether the DisplayPort link of a second head may be trained while HDMI runs, and the registers of the HDMI output that have to
// read the same afterwards. Plain logic for RedNaviProbe::dualTrain() and tests/host/dual_train_test.cpp.
#pragma once
#include <stdint.h>

namespace rn_dual {
enum Train : uint32_t {
    train_ok, train_dmcub_down, train_dmcub_failed_before, train_not_on_hdmi, train_same_phy, train_hdmi_not_clocked, train_no_monitor,
    train_phy_in_use, train_no_dpcd, train_transmitter, train_no_lock, train_primary_changed, train_primary_stopped, train_transmitter_off
};
struct TrainState {
    bool dmcubUp, dmcubFailed;            // failed: a command was not consumed in this boot. One more could take HDMI down with it
    bool onHdmi;                          // HDMI is the only output, set up by the driver, no move under way
    uint32_t hdmiPhy, dpPhy;
    uint32_t hdmiSymclk, dpSymclk;        // SYMCLKx_CLOCK_ENABLE of the two, bit 0: on
    bool hdmiSensed, dpSensed;            // hot-plug pins
};
// Asked again before every try, because the lock is released in between.
inline Train admit_training(const TrainState &s) {
    if (!s.dmcubUp) return train_dmcub_down;
    if (s.dmcubFailed) return train_dmcub_failed_before;
    if (!s.onHdmi || !s.hdmiSensed) return train_not_on_hdmi;
    if (s.hdmiPhy == s.dpPhy) return train_same_phy;
    if (s.hdmiSymclk == 0xffffffffu || !(s.hdmiSymclk & 1u)) return train_hdmi_not_clocked;
    if (!s.dpSensed) return train_no_monitor;
    if (s.dpSymclk & 1u) return train_phy_in_use;                           // also a dead read
    return train_ok;
}

// The HDMI output, as (DMU base, dword). perPhy: what to add for each PHY. All are read by the driver on every HDMI boot.
struct GuardReg { uint8_t base; uint16_t dword, perPhy; };
constexpr uint32_t guard_count = 13;
constexpr GuardReg guard_regs[guard_count] = {
    {1, 0x64, 0}, {1, 0x6f, 0}, {1, 0x80, 0}, {1, 0x83, 0}, {1, 0xa0, 1},           // display clock, pixel rate divider, pixel clock source, symbol clock
    {2, 0x1b41, 0}, {2, 0x1b2a, 0}, {2, 0x1b2f, 0}, {2, 0x1aca, 0},                 // OTG0 on, its totals, underflow
    {2, 0x05e5, 0}, {2, 0x0607, 0}, {2, 0x20b1, 0x100}, {2, 0x20b2, 0x100},         // plane format and pitch, link encoder mode and enable
};
constexpr uint32_t reg_frame_count = 0x1b4c;                                        // of OTG0, base 2
} // namespace rn_dual
