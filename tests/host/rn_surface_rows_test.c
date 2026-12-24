// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#include "rn_surface_rows.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

uint64_t rn_profile_now(void) { return 0; }

static void test_bytes_differ_exhaustive(void) {
    static const size_t lengths[] = {
        0, 1, 2, 7, 15, 16, 17, 31, 32, 33, 48, 63, 64, 65,
        95, 96, 127, 128, 129, 191, 192, 255, 256, 257, 513, 4096
    };
    uint8_t a[4128], b[4128];
    for (size_t i = 0; i < sizeof(a); i++) a[i] = b[i] = (uint8_t)((i * 73u + 19u) & 0xffu);

    for (size_t li = 0; li < sizeof(lengths) / sizeof(lengths[0]); li++) {
        const size_t n = lengths[li];
        // Test aligned and unaligned pointers.
        for (size_t off = 0; off < 4; off++) {
            uint8_t *pa = a + off;
            uint8_t *pb = b + off + 1;
            memcpy(pb, pa, n);
            assert(rn_surface_bytes_differ(pa, pb, n) == 0);
            assert(!rn_surface_diff_tail_sse2(pa, pb, n));
#if RN_SURFACE_HASH_CAN_AVX2
            if (rn_surface_cpu_has_avx2())
                assert(!rn_surface_diff_tail_avx2(pa, pb, n));
#endif
            if (!n) continue;
            const size_t probes[] = {
                0, n / 2, n - 1,
                15, 16, 31, 32, 63, 64, 95, 96, 127, 128, 255, 256
            };
            for (size_t pi = 0; pi < sizeof(probes) / sizeof(probes[0]); pi++) {
                const size_t pos = probes[pi];
                if (pos >= n) continue;
                pb[pos] ^= 0x5au;
                assert(rn_surface_bytes_differ(pa, pb, n) == 1);
                const size_t sse = rn_surface_diff_tail_sse2(pa, pb, n);
                assert(sse <= n && n - sse <= pos && pos - (n - sse) < 128);
#if RN_SURFACE_HASH_CAN_AVX2
                if (rn_surface_cpu_has_avx2()) {
                    const size_t avx = rn_surface_diff_tail_avx2(pa, pb, n);
                    assert(avx <= n && n - avx <= pos && pos - (n - avx) < 128);
                }
#endif
                const size_t left = n - rn_surface_diff_tail(pa, pb, n);
                const size_t end = rn_surface_dirty_end(pa, pb, n, left);
                assert(left <= pos && pos < end && end <= n);
                pb[pos] ^= 0x5au;
            }
        }
    }
}

static void test_packed_single_copy_and_damage(void) {
    const size_t row = 280; // exercises AVX2 128B, 32B, SSE2 16B, and scalar tail
    const size_t rows = 16;
    uint8_t src[280 * 16], dst[280 * 16];
    for (size_t i = 0; i < sizeof(src); i++) src[i] = dst[i] = (uint8_t)(i * 13u + 7u);

    // 1. Packed equal buffer copies 0 bytes.
    assert(rn_copy_texture_rows(dst, row, src, row, row, rows, 1, NULL, NULL) == 0);

    // 2. Packed non-damage copy starts at first differing row (y=5) and copies tail [5..15] in one memcpy.
    src[5 * row + 173] ^= 0xffu;
    src[14 * row + 1] ^= 0x33u;
    const size_t copied = rn_copy_texture_rows(dst, row, src, row, row, rows, 1, NULL, NULL);
    assert(copied == (rows - 5) * row);
    assert(memcmp(dst, src, sizeof(src)) == 0);

    // 3. Packed damage-tracked copy still tracks exact [first, end) and copies only differing rows.
    src[3 * row + 4] ^= 0x11u;
    src[7 * row + 279] ^= 0x22u;
    rn_row_damage dmg = {0};
    const size_t dmgCopied = rn_copy_texture_rows(dst, row, src, row, row, rows, 1, NULL, &dmg);
    assert(dmgCopied == 2 * row);
    assert(dmg.first == 3 && dmg.end == 8);
    assert(memcmp(dst, src, sizeof(src)) == 0);

    // 4. Sampled equality detects change on matching residue phase.
    src[6 * row + 129] ^= 0x44u;
    assert(rn_rows_sample_equal(dst, row, src, row, row, rows, 4, 0) == 1);
    assert(rn_rows_sample_equal(dst, row, src, row, row, rows, 4, 2) == 0);
}

static void test_sparse_external_damage(void) {
    enum { rows = RN_ROW_DAMAGE_LIMIT * 2 + 9, pitch = 1040 };
    uint8_t src[rows][pitch], dst[rows][pitch], replay[rows][pitch];
    const size_t widths[] = {511, 512, 513, 1023, 1024};
    for (size_t i = 0; i < sizeof(widths) / sizeof(*widths); i++) {
        const size_t row = widths[i];
        for (int mode = 0; mode < 3; mode++) {
            memset(src, 0, sizeof(src));
            memset(dst, 0xa5, sizeof(dst));
            for (size_t y = 0; y < rows; y++) {
                memset(dst[y], 0, row);
                if (mode == 1 && !(y % 2)) src[y][y * 97 % row] = 0x21; // overflow the list
                if (mode == 2) memset(src[y], 0x42, row);
            }
            src[0][0] = src[1][0] = 1;
            src[3][127] = src[3][128] = src[3][row - 129] = 2;
            src[rows - 1][row - 1] = 3;
            memcpy(replay, dst, sizeof(dst));
            rn_row_damage dmg;
            const size_t copied = rn_copy_texture_rows(&dst[0][0], pitch, &src[0][0], pitch, row, rows, 1, NULL, &dmg);
            assert(dmg.first == 0 && dmg.end == rows && dmg.count && dmg.count <= RN_ROW_DAMAGE_LIMIT);
            if (!mode) {
                assert(dmg.count == 3 && dmg.rects[0].end == 2);
                if (row >= 512) assert(copied < 4 * row);
            }
            if (mode == 2) assert(copied == rows * row && dmg.count == 1);
            // A consumer that sees only the reported boxes must reconstruct
            // the exact plane, including changes before and after overflow.
            for (unsigned j = 0; j < dmg.count; j++) {
                const rn_byte_rect r = dmg.rects[j];
                assert(r.left < r.right && r.right <= row && r.first < r.end && r.end <= rows);
                for (size_t y = r.first; y < r.end; y++)
                    memcpy(replay[y] + r.left, dst[y] + r.left, r.right - r.left);
            }
            for (size_t y = 0; y < rows; y++) {
                assert(!memcmp(dst[y], src[y], row) && !memcmp(replay[y], src[y], row));
                for (size_t x = row; x < pitch; x++) assert(dst[y][x] == 0xa5);
            }
            assert(!rn_copy_texture_rows(&dst[0][0], pitch, &src[0][0], pitch, row, rows, 1, NULL, &dmg));
            assert(!dmg.count && !dmg.end);
        }
    }
}

int main(void) {
    test_bytes_differ_exhaustive();
    test_packed_single_copy_and_damage();
    test_sparse_external_damage();
    puts("rn_surface_rows_test: PASS");
    return 0;
}
