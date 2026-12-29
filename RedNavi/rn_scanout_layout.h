// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec (@SzybkiPoPiwo)
// Copyright (c) 2026 Helemen7

// Where the display surfaces of the current mode live in VRAM, as plain arithmetic so that tests/host/scanout_layout_test.cpp can check it. All of them have the size and pitch of the mode
// and must lie in the 256 MB of VRAM the CPU reaches through BAR0. Staged frames (leaseStaged) need three; with fewer the Metal plug-in copies its frames into surface 0 while it is shown.
//
// Packed: up to three surfaces, one after the other on 1 MB boundaries, in the 34 MB between kRNScanoutVramOff and the cursor image. 3 fit at 1080p, 2 at 1440p, 1 at 3440x1440 and at 4K.
//
// High: when fewer than three fit there, surface 0 stays where it is and surfaces 1 and 2 go to the start of the free part of the aperture above the kernel tables. The CPU-visible pool never
// owns that range, whatever the mode turns out to be, because the pool is set up before the mode is known and a mode change must not find buffers there. It has room for two surfaces of
// 3440x1440, not of 4K.
#ifndef RN_SCANOUT_LAYOUT_H
#define RN_SCANOUT_LAYOUT_H

#include <stdint.h>

#define kRNScanoutVramOff     0x08000000ull    // 128 MB into VRAM, inside the 256 MB macOS maps through BAR0: MC address 0x8008000000, the value in dcn_replay.h
#define kRNScanoutPackedEnd   0x0A200000ull    // end of the packed scanout surfaces
#define kRNCursorVramOff      0x0F600000ull    // the hardware cursor image (64 KB), behind the high display surfaces; a second head's one follows it
#define kRNInheritCursorVramOff 0x0A200000ull  // where it stays on a board that inherits the GOP's pipe
#define kRNScanoutBig1Off     0x0A000000ull    // surface 1 of a mode too large for the high range (4K): up to the kernel tables; surface 2 is at kRNHighVramOff
#define kRNCursorVramSize     0x10000ull
#define kRNKernelVramOff      0x0C000000ull    // rings, GART page table, SMU tables and the MES area: the CPU-visible pool has a hole here
#define kRNHighVramOff        0x0D000000ull    // the free part of the aperture above them
#define kRNScanoutHighBytes   0x02600000ull    // 38 MB, two surfaces of 3440x1440 (pitch 3456 pixels, 19 MB each)
#define kRNVisPoolHighOff     (kRNCursorVramOff + 2 * kRNCursorVramSize)   // the upper range of the CPU-visible pool, up to the end of the aperture
#define kRNApertureEnd        0x10000000ull

static inline uint64_t rn_scanout_stride(uint32_t pitchPixels, uint32_t height) {
    return ((static_cast<uint64_t>(pitchPixels) * 4 * height) + 0xFFFFFull) & ~0xFFFFFull;
}

static inline uint32_t rn_scanout_packed(uint64_t stride) {
    const uint64_t n = stride ? (kRNScanoutPackedEnd - kRNScanoutVramOff) / stride : 0;
    return n > 3 ? 3 : static_cast<uint32_t>(n);
}

// Whether surfaces 1 and 2 of this mode are the high ones: only when the packed layout has no room for three and both fit in the reserved range.
static inline bool rn_scanout_uses_high(uint64_t stride) {
    const uint32_t packed = rn_scanout_packed(stride);
    return packed >= 1 && packed < 3 && 2 * stride <= kRNScanoutHighBytes;
}

// Three surfaces of up to 32 MB each (3840x2160): 0 where it always is, 1 below the kernel tables, 2 above them.
static inline bool rn_scanout_uses_big(uint64_t stride) {
    return rn_scanout_packed(stride) == 1 && 2 * stride > kRNScanoutHighBytes && stride <= kRNKernelVramOff - kRNScanoutBig1Off;
}

static inline uint32_t rn_scanout_surfaces(uint64_t stride) {
    return rn_scanout_uses_high(stride) || rn_scanout_uses_big(stride) ? 3 : rn_scanout_packed(stride);
}

static inline uint64_t rn_scanout_offset(uint32_t surface, uint64_t stride) {
    if (surface && rn_scanout_uses_high(stride)) return kRNHighVramOff + (surface - 1) * stride;
    if (surface && rn_scanout_uses_big(stride)) return surface == 1 ? kRNScanoutBig1Off : kRNHighVramOff;
    return kRNScanoutVramOff + surface * stride;
}

#endif
