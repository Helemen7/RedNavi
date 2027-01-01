// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 RedNavi contributors
// Host-testable validation for a GOP framebuffer inherited by the Navi 33 probe.
#pragma once

#include <stdint.h>
#include "navi33_dcn321.h"

namespace rn_navi33 {
namespace gop {

enum class Error : uint8_t {
    Ok,
    MissingGeometry,
    UnsupportedFormat,
    BadStride,
    SizeOverflow,
    ConsoleTooSmall,
    AddressOverflow,
    AddressMismatch,
    OutsideBar,
    OverlapsReservedVram,
};

struct ConsoleInfo {
    uint64_t baseAddress = 0;
    uint64_t rowBytes = 0;
    uint64_t width = 0;
    uint64_t height = 0;
    uint64_t depth = 0;
    uint64_t offset = 0;
    uint64_t length = 0;
    uint32_t rotation = 0;
};

struct SurfaceInfo {
    uint64_t barBase = 0;
    uint64_t barLength = 0;
    uint64_t barOffset = 0;
    uint64_t reservedVramEnd = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitchPixels = 0;
};

// Returns the page-rounded span needed to keep the inherited surface clear of
// BAR0 bounds and VRAM reserved by the kext. No hardware access is performed.
inline Error validateConsole(const ConsoleInfo &c, const SurfaceInfo &s,
                             uint64_t *spanBytes) {
    if (spanBytes) *spanBytes = 0;
    if (!spanBytes || !c.baseAddress || !c.rowBytes || !c.width || !c.height ||
        !s.barBase || !s.barLength || !s.width || !s.height || !s.pitchPixels)
        return Error::MissingGeometry;

    if (c.depth != 32u || c.rotation != 0u)
        return Error::UnsupportedFormat;

    if (c.width != s.width || c.height != s.height)
        return Error::AddressMismatch;

    if (s.pitchPixels < s.width)
        return Error::BadStride;

    const uint64_t expectedRowBytes = static_cast<uint64_t>(s.pitchPixels) * 4u;
    if (c.rowBytes != expectedRowBytes || (c.rowBytes & 3u) != 0u ||
        c.width > UINT64_MAX / 4u || c.rowBytes < c.width * 4u)
        return Error::BadStride;

    if (c.height > UINT64_MAX / c.rowBytes)
        return Error::SizeOverflow;
    const uint64_t imageBytes = c.rowBytes * c.height;
    if (imageBytes > UINT64_MAX - 4095u)
        return Error::SizeOverflow;
    const uint64_t roundedBytes = (imageBytes + 4095u) & ~4095ull;

    const uint64_t base = c.baseAddress & ~1ull; // bit 0 is a GOP flag on tested RX 7600 firmware.
    if (c.offset > UINT64_MAX - base ||
        s.barOffset > UINT64_MAX - s.barBase)
        return Error::AddressOverflow;
    const uint64_t consoleStart = base + c.offset;
    const uint64_t surfaceStart = s.barBase + s.barOffset;
    if (consoleStart != surfaceStart)
        return Error::AddressMismatch;

    // v_length == 0 means rowBytes * height. A non-zero offset cannot be
    // proven to fit in that implicit allocation, so fail closed.
    if (c.length == 0u) {
        if (c.offset != 0u) return Error::ConsoleTooSmall;
    } else {
        if (c.offset > c.length || imageBytes > c.length - c.offset)
            return Error::ConsoleTooSmall;
    }

    if (s.barOffset > s.barLength ||
        roundedBytes > s.barLength - s.barOffset)
        return Error::OutsideBar;

    if (s.barOffset > s.reservedVramEnd ||
        roundedBytes > s.reservedVramEnd - s.barOffset)
        return Error::OverlapsReservedVram;

    *spanBytes = roundedBytes;
    return Error::Ok;
}

inline const char *errorMessage(Error e) {
    switch (e) {
        case Error::Ok: return "ok";
        case Error::MissingGeometry: return "boot console geometry is incomplete";
        case Error::UnsupportedFormat: return "boot console is not unrotated 32-bit pixels";
        case Error::BadStride: return "boot console row stride does not match the DCN surface";
        case Error::SizeOverflow: return "boot console surface size overflows";
        case Error::ConsoleTooSmall: return "boot console allocation is too small for its offset and rows";
        case Error::AddressOverflow: return "boot console physical address overflows";
        case Error::AddressMismatch: return "DCN surface does not match the boot console address or dimensions";
        case Error::OutsideBar: return "boot console surface is outside BAR0";
        case Error::OverlapsReservedVram: return "boot console surface overlaps VRAM reserved by the kext";
    }
    return "unknown GOP validation error";
}

// Two snapshots separated by measured frame-counter progress must describe
// the same active scanout before its memory is handed to WindowServer.
inline bool stableScanout(const dcn321::Snapshot &a,
                          const dcn321::Snapshot &b) {
    if (!dcn321::frameAdvanced(a.frame, b.frame) ||
        !a.otgEnabled || !a.clockOn || !b.otgEnabled || !b.clockOn ||
        a.updateLocked || b.updateLocked || a.flipPending || b.flipPending ||
        !a.surfaceMcAddress ||
        a.surfaceMcAddress != a.earliestMcAddress ||
        b.surfaceMcAddress != b.earliestMcAddress)
        return false;

    return a.surfaceMcAddress == b.surfaceMcAddress &&
           a.inuseMcAddress == b.inuseMcAddress &&
           a.metaMcAddress == b.metaMcAddress &&
           a.flipControl2 == b.flipControl2 &&
           a.tripleBuffer == b.tripleBuffer &&
           a.pitchPixels == b.pitchPixels &&
           a.pixelFormat == b.pixelFormat &&
           a.swizzle == b.swizzle &&
           a.viewportWidth == b.viewportWidth &&
           a.viewportHeight == b.viewportHeight &&
           a.dccEnabled == b.dccEnabled &&
           a.tmzEnabled == b.tmzEnabled &&
           a.rotated == b.rotated &&
           a.hTotal == b.hTotal && a.vTotal == b.vTotal &&
           a.hActive == b.hActive && a.vActive == b.vActive &&
           a.hFrontPorch == b.hFrontPorch &&
           a.hSyncWidth == b.hSyncWidth &&
           a.hBackPorch == b.hBackPorch &&
           a.vFrontPorch == b.vFrontPorch &&
           a.vSyncWidth == b.vSyncWidth &&
           a.vBackPorch == b.vBackPorch &&
           a.hSyncPositive == b.hSyncPositive &&
           a.vSyncPositive == b.vSyncPositive &&
           a.timingAgrees && b.timingAgrees;
}

} // namespace gop
} // namespace rn_navi33
