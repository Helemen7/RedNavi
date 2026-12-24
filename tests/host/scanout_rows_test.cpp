// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 darrenintr and RedNavi contributors
#include "../../RedNaviAccel2/scanout_rows.h"
#include <cassert>
#include <cstring>

int main() {
    alignas(64) uint8_t out[5 * 192], expected[sizeof(out)], source[5 * 151];
    for (size_t i = 0; i < sizeof(source); ++i) source[i] = static_cast<uint8_t>(i * 73 + i / 67);
    std::memset(out, 0xa5, sizeof(out));
    std::memcpy(expected, out, sizeof(out));
#if defined(__x86_64__)
    // Odd source pitch and crop, two WC lines per row, one untouched line of padding.
    assert(rn_scanout::copyPackedRows(out, 192, source + 3, 151, 128, 5));
    __asm__ volatile("sfence" ::: "memory");
    for (size_t y = 0; y < 5; ++y) std::memcpy(expected + y * 192, source + 3 + y * 151, 128);
#endif
    assert(!rn_scanout::copyPackedRows(out + 4, 192, source, 151, 128, 5));
    assert(!rn_scanout::copyPackedRows(out, 192, source, 151, 132, 5));
    assert(!rn_scanout::copyPackedRows(out, 192, source, 60, 128, 5));
    assert(!std::memcmp(expected, out, sizeof(out)));
}
