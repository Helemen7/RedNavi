// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "display_policy.h"

int main() {
    using namespace rn_display;

    assert(!strcmp(bringupModeName(BringupMode::Legacy), "legacy"));
    assert(!strcmp(bringupModeName(BringupMode::OrderedInherit), "ordered-inherit"));

    // Ordered bring-up requires explicit opt-in, stage >= 3, inherited fixed mode,
    // ready framebuffer, ready graphics queue, and matching UAPI version.
    assert(orderedInheritStart(true, 3, true, true, true, true, 11));
    assert(orderedInheritStart(true, 4, true, true, true, true, 11));
    assert(!orderedInheritStart(false, 3, true, true, true, true, 11));
    assert(!orderedInheritStart(true, 2, true, true, true, true, 11));
    assert(!orderedInheritStart(true, 3, false, true, true, true, 11));
    assert(!orderedInheritStart(true, 3, true, false, true, true, 11));
    assert(!orderedInheritStart(true, 3, true, true, false, true, 11));
    assert(!orderedInheritStart(true, 3, true, true, true, false, 11));
    assert(!orderedInheritStart(true, 3, true, true, true, true, 15));

    // Mode-0 aliasing applies strictly to a single-mode fixed inherited display.
    assert(fixedModeQueryAlias(0, true, 1, 0) == 1);
    assert(fixedModeQueryAlias(1, true, 1, 0) == 1);
    assert(fixedModeQueryAlias(2, true, 1, 0) == 2);
    assert(fixedModeQueryAlias(0, false, 1, 0) == 0);
    assert(fixedModeQueryAlias(0, true, 2, 0) == 0);
    assert(fixedModeQueryAlias(0, true, 1, 1) == 0);

    const rn_navi33::fb::Mode mode = {1920, 1080, 60, 0};
    assert(validFixedMode(mode, 1920, 1080, 60, 1920 * 4));
    assert(validFixedMode(mode, 1920, 1080, 60, 2048 * 4));
    assert(!validFixedMode(mode, 1920, 1080, 60, 1920 * 4 - 4));
    assert(!validFixedMode(mode, 1920, 1080, 60, 1920 * 4 + 2));
    assert(!validFixedMode(mode, 1280, 720, 60, 1920 * 4));
    assert(!validFixedMode(mode, 1920, 1080, 144, 1920 * 4));

    rn_mode wire = {};
    wire.pclk_khz = 148500;
    wire.hactive = 1920; wire.hfp = 88; wire.hsync = 44; wire.hbp = 148; wire.htotal = 2200;
    wire.vactive = 1080; wire.vfp = 4; wire.vsync = 5; wire.vbp = 36; wire.vtotal = 1125;
    wire.hsync_pos = 1; wire.vsync_pos = 1; wire.refresh_hz = 60;
    rn_mode parsed = {};
    assert(wireTiming(&wire, sizeof(wire), mode, parsed));
    assert(parsed.pclk_khz == 148500 && parsed.htotal == 2200);
    assert(!wireTiming(&wire, sizeof(wire) - 1, mode, parsed));
    assert(!wireTiming(nullptr, sizeof(wire), mode, parsed));
    const rn_navi33::fb::Mode badRefresh = {1920, 1080, 144, 0};
    assert(!wireTiming(&wire, sizeof(wire), badRefresh, parsed));
    wire.hsync = 0;
    assert(!wireTiming(&wire, sizeof(wire), mode, parsed));

    // Per-provider gate keeps independent GPUs isolated and never blocks on overflow or ID 0.
    MatchGate gate;
    assert(gate.claim(0, true) == MatchAction::Start);
    assert(gate.claim(0x101, false) == MatchAction::Start);
    assert(gate.claim(0x101, true) == MatchAction::Schedule);
    assert(gate.claim(0x101, true) == MatchAction::Wait);
    assert(gate.claim(0x202, true) == MatchAction::Schedule);
    assert(gate.claim(0x202, true) == MatchAction::Wait);
    gate.release(0x101);
    assert(gate.claim(0x101, true) == MatchAction::Start);
    assert(gate.claim(0x202, true) == MatchAction::Wait);
    gate.release(0x202);
    assert(gate.claim(0x202, true) == MatchAction::Start);
    for (uint64_t i = 1; i <= MatchGate::kMaxProviders - 2; ++i) {
        assert(gate.claim(0x1000 + i, true) == MatchAction::Schedule);
    }
    assert(gate.claim(0x9999, true) == MatchAction::Start);  // table full: fail open to immediate start

    puts("display_policy_test: ok");
    return 0;
}
