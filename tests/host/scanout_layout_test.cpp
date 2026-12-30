// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec (@SzybkiPoPiwo)
// Copyright (c) 2026 Helemen7

// Host tests for RedNavi/rn_scanout_layout.h. Run with `make test`.
#include <cstdio>
#include "rn_scanout_layout.h"

static int failures;
static void check(const char *what, bool ok) { if (!ok) { printf("FAIL %s\n", what); failures++; } }

struct Range { uint64_t from, to; };
static bool apart(Range a, Range b) { return a.to <= b.from || b.to <= a.from; }

int main() {
    static const struct { uint32_t pitch, height, packed, surfaces; } modes[] = {
        {1280, 720, 3, 3}, {1920, 1080, 3, 3}, {2560, 1080, 3, 3}, {1920, 1200, 3, 3}, {2560, 1440, 2, 3}, {3456, 1440, 1, 3}, {3840, 2160, 1, 1}, {5120, 1440, 1, 1}, {5120, 2880, 0, 0},
    };
    for (const auto &m : modes) {
        const uint64_t bytes = static_cast<uint64_t>(m.pitch) * 4 * m.height, stride = rn_scanout_stride(m.pitch, m.height);
        check("the stride holds the surface on a 1 MB boundary", stride >= bytes && stride - bytes < 0x100000 && !(stride & 0xFFFFF));
        check("how many fit below the cursor", rn_scanout_packed(stride) == m.packed);
        check("how many there are", rn_scanout_surfaces(stride) == m.surfaces);
        check("the high range is used only where it is needed", rn_scanout_uses_high(stride) == (m.packed != m.surfaces));
        check("six surfaces for two screens where they fit, else the same as for one", rn_scanout_pool(stride) == (m.packed == 3 ? 6 : m.surfaces));
        check("surface 0 never moves", rn_scanout_offset(0, stride) == kRNScanoutVramOff);
        const Range taken[] = {
            {kRNCursorVramOff, kRNCursorVramOff + kRNCursorVramSize},
            {kRNCursorVramOff + kRNCursorVramSize, kRNKernelVramOff},                 // CPU-visible pool, lower range
            {kRNKernelVramOff, kRNHighVramOff},                                       // rings, page table, SMU tables, MES
            {kRNVisPoolHighOff, kRNApertureEnd},                                      // CPU-visible pool, upper range
        };
        for (uint32_t i = 0; i < rn_scanout_pool(stride); i++) {
            const uint64_t off = rn_scanout_offset(i, stride);
            const Range me = {off, off + stride};
            check("inside the aperture", me.from >= kRNScanoutVramOff && me.to <= kRNApertureEnd);
            for (const Range &t : taken) check("clear of the cursor, the pool and the kernel tables", apart(me, t));
            for (uint32_t k = 0; k < i; k++) { const uint64_t o = rn_scanout_offset(k, stride); check("clear of the other surfaces", apart(me, {o, o + stride})); }
        }
    }
    check("1080p stays packed", rn_scanout_offset(1, 0x00800000ull) == 0x08800000ull && rn_scanout_offset(2, 0x00800000ull) == 0x09000000ull);
    check("the second screen starts in the high range", rn_scanout_offset(3, 0x00800000ull) == 0x0D000000ull && rn_scanout_offset(5, 0x00800000ull) == 0x0E000000ull);
    check("3440x1440 is 19 MB a surface", rn_scanout_stride(3456, 1440) == 0x01300000ull);
    check("3440x1440 surface 1", rn_scanout_offset(1, 0x01300000ull) == 0x0D000000ull);
    check("3440x1440 surface 2", rn_scanout_offset(2, 0x01300000ull) == 0x0E300000ull);
    check("no mode, no surfaces", rn_scanout_surfaces(0) == 0);
    printf(failures ? "scanout_layout_test: %d failure(s)\n" : "scanout_layout_test: ok\n", failures);
    return failures != 0;
}
