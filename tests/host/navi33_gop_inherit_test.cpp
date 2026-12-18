// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 RedNavi contributors
// Host-only tests for GOP framebuffer validation; no IOKit or GPU access.
#include "navi33_gop.h"
#include <cassert>
#include <cstdint>
#include <cstdio>

namespace gop = rn_navi33::gop;
namespace dcn = rn_navi33::dcn321;

static gop::ConsoleInfo consoleInfo() {
    const uint64_t barBase = 0x830000000ull;
    const uint64_t surfaceOffset = 0x00100000ull;
    return {barBase + surfaceOffset + 1u, 7680u, 1920u, 1080u,
            32u, 0u, 0u, 0u};
}

static gop::SurfaceInfo surfaceInfo() {
    const uint64_t barBase = 0x830000000ull;
    const uint64_t surfaceOffset = 0x00100000ull;
    return {barBase, 0x10000000ull, surfaceOffset, 0x02000000ull,
            1920u, 1080u, 1920u};
}

static dcn::Snapshot stableSnapshot(uint32_t frame) {
    dcn::Snapshot s{};
    s.frame = frame;
    s.pitchPixels = 1920u;
    s.pixelFormat = 8u;
    s.viewportWidth = 1920u;
    s.viewportHeight = 1080u;
    s.surfaceMcAddress = 0x8000100000ull;
    s.earliestMcAddress = s.surfaceMcAddress;
    s.inuseMcAddress = s.surfaceMcAddress;
    s.otgEnabled = true;
    s.clockOn = true;
    s.hTotal = 2200u;
    s.vTotal = 1125u;
    s.hActive = 1920u;
    s.vActive = 1080u;
    s.hFrontPorch = 88u;
    s.hSyncWidth = 44u;
    s.hBackPorch = 148u;
    s.vFrontPorch = 4u;
    s.vSyncWidth = 5u;
    s.vBackPorch = 36u;
    s.hSyncPositive = true;
    s.vSyncPositive = true;
    s.timingAgrees = true;
    return s;
}

static void consoleValidationTests() {
    auto c = consoleInfo();
    auto s = surfaceInfo();
    uint64_t bytes = 0;
    assert(gop::validateConsole(c, s, &bytes) == gop::Error::Ok);
    assert(bytes == 8294400ull);

    auto offsetConsole = c;
    offsetConsole.baseAddress -= 0x1000u;
    offsetConsole.offset = 0x1000u;
    offsetConsole.length = 0x1000u + 8294400ull;
    assert(gop::validateConsole(offsetConsole, s, &bytes) == gop::Error::Ok);
    assert(bytes == 8294400ull);

    auto bad = c;
    bad.rowBytes += 4u;
    assert(gop::validateConsole(bad, s, &bytes) == gop::Error::BadStride);

    auto hugeConsole = c;
    hugeConsole.rowBytes = static_cast<uint64_t>(UINT32_MAX) * 4u;
    hugeConsole.height = UINT32_MAX;
    auto hugeSurface = s;
    hugeSurface.width = 1u;
    hugeSurface.height = UINT32_MAX;
    hugeSurface.pitchPixels = UINT32_MAX;
    hugeConsole.width = 1u;
    assert(gop::validateConsole(hugeConsole, hugeSurface, &bytes) == gop::Error::SizeOverflow);

    bad = c;
    bad.depth = 24u;
    assert(gop::validateConsole(bad, s, &bytes) == gop::Error::UnsupportedFormat);

    bad = c;
    bad.rotation = 1u;
    assert(gop::validateConsole(bad, s, &bytes) == gop::Error::UnsupportedFormat);

    bad = c;
    bad.width = 1280u;
    assert(gop::validateConsole(bad, s, &bytes) == gop::Error::AddressMismatch);

    bad = c;
    bad.length = 8294399u;
    assert(gop::validateConsole(bad, s, &bytes) == gop::Error::ConsoleTooSmall);

    bad = c;
    bad.baseAddress -= 0x1000u;
    bad.offset = 0x1000u;
    assert(gop::validateConsole(bad, s, &bytes) == gop::Error::ConsoleTooSmall);

    bad = c;
    bad.baseAddress = UINT64_MAX;
    bad.offset = 2u;
    assert(gop::validateConsole(bad, s, &bytes) == gop::Error::AddressOverflow);

    auto narrowBar = s;
    narrowBar.barLength = narrowBar.barOffset + bytes - 1u;
    assert(gop::validateConsole(c, narrowBar, &bytes) == gop::Error::OutsideBar);

    auto reserved = s;
    reserved.reservedVramEnd = reserved.barOffset + bytes - 1u;
    assert(gop::validateConsole(c, reserved, &bytes) == gop::Error::OverlapsReservedVram);

    auto overflowingBar = s;
    overflowingBar.barBase = UINT64_MAX - 0x100u;
    overflowingBar.barOffset = 0x200u;
    assert(gop::validateConsole(c, overflowingBar, &bytes) == gop::Error::AddressOverflow);

    assert(gop::validateConsole(c, s, nullptr) == gop::Error::MissingGeometry);
}

static void scanoutStabilityTests() {
    auto a = stableSnapshot(0x00fffffeu);
    auto b = stableSnapshot(1u);
    assert(gop::stableScanout(a, b)); // frame counter wrap is valid

    b = stableSnapshot(2u);
    b.surfaceMcAddress += 0x1000u;
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(2u);
    b.earliestMcAddress -= 0x1000u;
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(2u);
    b.inuseMcAddress += 0x1000u;
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(2u);
    b.flipPending = true;
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(2u);
    b.updateLocked = true;
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(2u);
    b.otgEnabled = false;
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(2u);
    b.clockOn = false;
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(2u);
    b.metaMcAddress = 0x8000001000ull;
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(2u);
    b.flipControl2 = 1u;
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(a.frame);
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(2u);
    b.pitchPixels++;
    assert(!gop::stableScanout(a, b));

    b = stableSnapshot(2u);
    b.timingAgrees = false;
    assert(!gop::stableScanout(a, b));
}

int main() {
    consoleValidationTests();
    scanoutStabilityTests();
    std::puts("Navi33 GOP inheritance host tests passed (no GPU I/O)");
    return 0;
}
