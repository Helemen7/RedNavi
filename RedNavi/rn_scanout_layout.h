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
//
// Two screens (rn_stage.h) share six surfaces of one size: surfaces 3 to 5 lie in the high range, for modes whose first three are packed. They exist whenever the mode
// allows them, but are leased only while the second screen is on, and programs are not told about them (rn_uc_info.fb_surfaces stays 3: a swapchain draws into every surface it knows).
#ifndef RN_SCANOUT_LAYOUT_H
#define RN_SCANOUT_LAYOUT_H

#include <stdint.h>

#define kRNScanoutVramOff     0x08000000ull    // 128 MB into VRAM, inside the 256 MB macOS maps through BAR0: MC address 0x8008000000, the value in dcn_replay.h
#define kRNCursorVramOff      0x0A200000ull    // the hardware cursor image: 64 KB right after the packed scanout surfaces, the CPU-visible pool starts behind it
#define kRNCursorVramSize     0x10000ull
#define kRNKernelVramOff      0x0C000000ull    // rings, GART page table, SMU tables and the MES area: the CPU-visible pool has a hole here
#define kRNHighVramOff        0x0D000000ull    // the free part of the aperture above them
#define kRNScanoutHighBytes   0x02600000ull    // 38 MB, two surfaces of 3440x1440 (pitch 3456 pixels, 19 MB each)
#define kRNVisPoolHighOff     (kRNHighVramOff + kRNScanoutHighBytes)   // the upper range of the CPU-visible pool, up to the end of the aperture
#define kRNApertureEnd        0x10000000ull

static inline uint64_t rn_scanout_stride(uint32_t pitchPixels, uint32_t height) {
    return ((static_cast<uint64_t>(pitchPixels) * 4 * height) + 0xFFFFFull) & ~0xFFFFFull;
}

static inline uint32_t rn_scanout_packed(uint64_t stride) {
    const uint64_t n = stride ? (kRNCursorVramOff - kRNScanoutVramOff) / stride : 0;
    return n > 3 ? 3 : static_cast<uint32_t>(n);
}

// Whether surfaces 1 and 2 of this mode are the high ones: only when the packed layout has no room for three and both fit in the reserved range.
static inline bool rn_scanout_uses_high(uint64_t stride) {
    const uint32_t packed = rn_scanout_packed(stride);
    return packed >= 1 && packed < 3 && 2 * stride <= kRNScanoutHighBytes;
}

static inline uint32_t rn_scanout_surfaces(uint64_t stride) {
    return rn_scanout_uses_high(stride) ? 3 : rn_scanout_packed(stride);
}

// All surfaces of the mode, those for the second screen included.
static inline uint32_t rn_scanout_pool(uint64_t stride) {
    return rn_scanout_packed(stride) == 3 ? 6 : rn_scanout_surfaces(stride);         // three that fit in the packed 34 MB fit in the high 38 MB
}

static inline uint64_t rn_scanout_offset(uint32_t surface, uint64_t stride) {
    if (surface && rn_scanout_uses_high(stride)) return kRNHighVramOff + (surface - 1) * stride;
    if (surface >= 3) return kRNHighVramOff + (surface - 3) * stride;
    return kRNScanoutVramOff + surface * stride;
}

#endif
