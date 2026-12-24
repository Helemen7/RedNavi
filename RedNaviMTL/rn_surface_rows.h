// Copy only pixel payload. Callers validate the plane dimensions and pitches.
#pragma once
#include "rn_profile.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
#include <immintrin.h>
#define RN_SURFACE_HASH_CAN_AVX2 1
#else
#define RN_SURFACE_HASH_CAN_AVX2 0
#endif

typedef struct {
    uint64_t lo, hi;
} rn_surface_digest;

static inline int rn_surface_digest_equal(rn_surface_digest a, rn_surface_digest b) {
    return a.lo == b.lo && a.hi == b.hi;
}

static inline uint64_t rn_surface_rotl64(uint64_t x, unsigned r) {
    return (x << r) | (x >> (64u - r));
}

static inline uint64_t rn_surface_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

static inline rn_surface_digest rn_surface_content_hash_scalar(const uint8_t *src, size_t pitch,
                                                               size_t row, size_t rows) {
    uint64_t s0 = 0x9e3779b97f4a7c15ull ^ (uint64_t)row;
    uint64_t s1 = 0xbf58476d1ce4e5b9ull ^ (uint64_t)rows;
    uint64_t s2 = 0x94d049bb133111ebull ^ ((uint64_t)row * 0x517cc1b727220a95ull);
    uint64_t s3 = 0x2545f4914f6cdd1dull ^ ((uint64_t)rows * 0x9e3779b97f4a7c15ull);
    if (!src || !row || !rows || pitch < row)
        return (rn_surface_digest){rn_surface_mix64(s0 ^ s2), rn_surface_mix64(s1 ^ s3)};
    if (pitch == row) {
        row *= rows;
        rows = 1;
    }
    const uint64_t k0 = 0x9e3779b185ebca87ull;
    const uint64_t k1 = 0xc2b2ae3d27d4eb4full;
    const uint64_t k2 = 0x165667b19e3779f9ull;
    const uint64_t k3 = 0x85ebca77c2b2ae63ull;
    for (size_t y = 0; y < rows; y++) {
        const uint8_t *p = src + y * pitch;
        size_t n = row;
        while (n >= 32) {
            uint64_t v0, v1, v2, v3;
            memcpy(&v0, p, 8);
            memcpy(&v1, p + 8, 8);
            memcpy(&v2, p + 16, 8);
            memcpy(&v3, p + 24, 8);
            s0 = rn_surface_rotl64(s0 ^ (v0 * k0), 27) * k1;
            s1 = rn_surface_rotl64(s1 ^ (v1 * k1), 29) * k2;
            s2 = rn_surface_rotl64(s2 ^ (v2 * k2), 31) * k3;
            s3 = rn_surface_rotl64(s3 ^ (v3 * k3), 23) * k0;
            p += 32;
            n -= 32;
        }
        while (n >= 8) {
            uint64_t v;
            memcpy(&v, p, 8);
            s0 = rn_surface_rotl64(s0 ^ (v * k0), 27) * k1;
            p += 8;
            n -= 8;
        }
        if (n) {
            uint64_t tail = 0;
            memcpy(&tail, p, n);
            s1 = rn_surface_rotl64(s1 ^ ((tail ^ ((uint64_t)n << 56)) * k1), 29) * k2;
        }
        s2 = rn_surface_rotl64(s2 ^ s0, 19) * k2;
        s3 = rn_surface_rotl64(s3 ^ s1, 21) * k3;
    }
    const uint64_t lo = rn_surface_mix64(s0 ^ (s2 * k0) ^ (s1 >> 17));
    const uint64_t hi = rn_surface_mix64(s1 ^ (s3 * k1) ^ (s0 >> 19) ^ lo);
    return (rn_surface_digest){lo, hi};
}

#if RN_SURFACE_HASH_CAN_AVX2
__attribute__((noinline, target("avx2")))
static rn_surface_digest rn_surface_content_hash_avx2(const uint8_t *src, size_t pitch,
                                                      size_t row, size_t rows) {
    uint64_t s0 = 0x9e3779b97f4a7c15ull ^ (uint64_t)row;
    uint64_t s1 = 0xbf58476d1ce4e5b9ull ^ (uint64_t)rows;
    uint64_t s2 = 0x94d049bb133111ebull ^ ((uint64_t)row * 0x517cc1b727220a95ull);
    uint64_t s3 = 0x2545f4914f6cdd1dull ^ ((uint64_t)rows * 0x9e3779b97f4a7c15ull);
    if (!src || !row || !rows || pitch < row)
        return (rn_surface_digest){rn_surface_mix64(s0 ^ s2), rn_surface_mix64(s1 ^ s3)};
    if (pitch == row) {
        row *= rows;
        rows = 1;
    }
    const __m256i mulLo = _mm256_setr_epi64x(
        (long long)0x9e3779b1u, (long long)0xc2b2ae3du, (long long)0x165667b1u, (long long)0x85ebca77u);
    const __m256i mulHi = _mm256_setr_epi64x(
        (long long)0x85ebca87u, (long long)0x27d4eb4fu, (long long)0x9e3779f9u, (long long)0xc2b2ae63u);
    __m256i a0 = _mm256_setr_epi64x((long long)s0, (long long)s1, (long long)s2, (long long)s3);
    __m256i a1 = _mm256_setr_epi64x((long long)(s1 ^ 0x243f6a8885a308d3ull),
                                    (long long)(s2 ^ 0x13198a2e03707344ull),
                                    (long long)(s3 ^ 0xa4093822299f31d0ull),
                                    (long long)(s0 ^ 0x082efa98ec4e6c89ull));
    __m256i a2 = _mm256_setr_epi64x((long long)(s2 ^ 0x452821e638d01377ull),
                                    (long long)(s3 ^ 0xbe5466cf34e90c6cull),
                                    (long long)(s0 ^ 0xc0ac29b7c97c50ddull),
                                    (long long)(s1 ^ 0x3f84d5b5b5470917ull));
    __m256i a3 = _mm256_setr_epi64x((long long)(s3 ^ 0x9216d5d98979fb1bull),
                                    (long long)(s0 ^ 0xd1310ba698dfb5acull),
                                    (long long)(s1 ^ 0x2ffd72dbd01adfb7ull),
                                    (long long)(s2 ^ 0xb8e1afed6a267e96ull));
    const uint64_t k0 = 0x9e3779b185ebca87ull;
    const uint64_t k1 = 0xc2b2ae3d27d4eb4full;
    const uint64_t k2 = 0x165667b19e3779f9ull;
    const uint64_t k3 = 0x85ebca77c2b2ae63ull;
    for (size_t y = 0; y < rows; y++) {
        const uint8_t *p = src + y * pitch;
        size_t n = row;
        while (n >= 128) {
            __m256i x0 = _mm256_xor_si256(a0, _mm256_loadu_si256((const __m256i *)(p + 0)));
            __m256i x1 = _mm256_xor_si256(a1, _mm256_loadu_si256((const __m256i *)(p + 32)));
            __m256i x2 = _mm256_xor_si256(a2, _mm256_loadu_si256((const __m256i *)(p + 64)));
            __m256i x3 = _mm256_xor_si256(a3, _mm256_loadu_si256((const __m256i *)(p + 96)));
            __m256i lo0 = _mm256_mul_epu32(x0, mulLo);
            __m256i hi0 = _mm256_mul_epu32(_mm256_srli_epi64(x0, 32), mulHi);
            __m256i lo1 = _mm256_mul_epu32(x1, mulLo);
            __m256i hi1 = _mm256_mul_epu32(_mm256_srli_epi64(x1, 32), mulHi);
            __m256i lo2 = _mm256_mul_epu32(x2, mulLo);
            __m256i hi2 = _mm256_mul_epu32(_mm256_srli_epi64(x2, 32), mulHi);
            __m256i lo3 = _mm256_mul_epu32(x3, mulLo);
            __m256i hi3 = _mm256_mul_epu32(_mm256_srli_epi64(x3, 32), mulHi);
            a0 = _mm256_xor_si256(lo0, _mm256_or_si256(_mm256_slli_epi64(hi0, 17), _mm256_srli_epi64(hi0, 47)));
            a1 = _mm256_xor_si256(lo1, _mm256_or_si256(_mm256_slli_epi64(hi1, 19), _mm256_srli_epi64(hi1, 45)));
            a2 = _mm256_xor_si256(lo2, _mm256_or_si256(_mm256_slli_epi64(hi2, 23), _mm256_srli_epi64(hi2, 41)));
            a3 = _mm256_xor_si256(lo3, _mm256_or_si256(_mm256_slli_epi64(hi3, 29), _mm256_srli_epi64(hi3, 35)));
            p += 128;
            n -= 128;
        }
        while (n >= 32) {
            __m256i x0 = _mm256_xor_si256(a0, _mm256_loadu_si256((const __m256i *)p));
            __m256i lo0 = _mm256_mul_epu32(x0, mulLo);
            __m256i hi0 = _mm256_mul_epu32(_mm256_srli_epi64(x0, 32), mulHi);
            a0 = _mm256_xor_si256(lo0, _mm256_or_si256(_mm256_slli_epi64(hi0, 17), _mm256_srli_epi64(hi0, 47)));
            p += 32;
            n -= 32;
        }
        while (n >= 8) {
            uint64_t v;
            memcpy(&v, p, 8);
            s0 = rn_surface_rotl64(s0 ^ (v * k0), 27) * k1;
            p += 8;
            n -= 8;
        }
        if (n) {
            uint64_t tail = 0;
            memcpy(&tail, p, n);
            s1 = rn_surface_rotl64(s1 ^ ((tail ^ ((uint64_t)n << 56)) * k1), 29) * k2;
        }
        s2 = rn_surface_rotl64(s2 ^ s0, 19) * k2;
        s3 = rn_surface_rotl64(s3 ^ s1, 21) * k3;
        a0 = _mm256_add_epi64(a0, _mm256_permute4x64_epi64(a1, 0x39));
        a2 = _mm256_add_epi64(a2, _mm256_permute4x64_epi64(a3, 0x4e));
    }
    uint64_t lane0[4], lane1[4], lane2[4], lane3[4];
    _mm256_storeu_si256((__m256i *)lane0, a0);
    _mm256_storeu_si256((__m256i *)lane1, a1);
    _mm256_storeu_si256((__m256i *)lane2, a2);
    _mm256_storeu_si256((__m256i *)lane3, a3);
    for (int i = 0; i < 4; i++) {
        s0 = rn_surface_rotl64(s0 ^ (lane0[i] * k0), 27) * k1;
        s1 = rn_surface_rotl64(s1 ^ (lane1[i] * k1), 29) * k2;
        s2 = rn_surface_rotl64(s2 ^ (lane2[i] * k2), 31) * k3;
        s3 = rn_surface_rotl64(s3 ^ (lane3[i] * k3), 23) * k0;
    }
    const uint64_t lo = rn_surface_mix64(s0 ^ (s2 * k0) ^ (s1 >> 17));
    const uint64_t hi = rn_surface_mix64(s1 ^ (s3 * k1) ^ (s0 >> 19) ^ lo);
    return (rn_surface_digest){lo, hi};
}
#endif

static inline int rn_surface_cpu_has_avx2(void) {
#if RN_SURFACE_HASH_CAN_AVX2
    return __builtin_cpu_supports("avx2") != 0;
#else
    return 0;
#endif
}

// 128-bit content digest over only the active `row` payload bytes of each row,
// skipping row padding `[row, pitch)`. Used to verify whether an IOSurface's
// pixels changed when its seed remained equal during host-DMA warmup and audits.
static inline rn_surface_digest rn_surface_content_hash(const uint8_t *src, size_t pitch,
                                                        size_t row, size_t rows) {
#if RN_SURFACE_HASH_CAN_AVX2
    if (rn_surface_cpu_has_avx2()) return rn_surface_content_hash_avx2(src, pitch, row, rows);
#endif
    return rn_surface_content_hash_scalar(src, pitch, row, rows);
}

// Return the bytes remaining at the first differing block, or zero for a
// complete match. Damage tracking can reuse the verified prefix.
static inline size_t rn_surface_diff_tail_sse2(const uint8_t *a, const uint8_t *b, size_t n) {
#if defined(__SSE2__)
    while (n >= 64) {
        __m128i e0 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + 0)),
                                    _mm_loadu_si128((const __m128i *)(b + 0)));
        __m128i e1 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + 16)),
                                    _mm_loadu_si128((const __m128i *)(b + 16)));
        __m128i e2 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + 32)),
                                    _mm_loadu_si128((const __m128i *)(b + 32)));
        __m128i e3 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + 48)),
                                    _mm_loadu_si128((const __m128i *)(b + 48)));
        if (_mm_movemask_epi8(_mm_and_si128(_mm_and_si128(e0, e1), _mm_and_si128(e2, e3))) != 0xffff)
            return n;
        a += 64;
        b += 64;
        n -= 64;
    }
    while (n >= 16) {
        __m128i eq = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)a),
                                    _mm_loadu_si128((const __m128i *)b));
        if (_mm_movemask_epi8(eq) != 0xffff) return n;
        a += 16;
        b += 16;
        n -= 16;
    }
#else
    while (n >= 128) {
        if (memcmp(a, b, 128)) return n;
        a += 128;
        b += 128;
        n -= 128;
    }
#endif
    return n && memcmp(a, b, n) ? n : 0;
}

#if RN_SURFACE_HASH_CAN_AVX2
__attribute__((noinline, target("avx2")))
static size_t rn_surface_diff_tail_avx2(const uint8_t *a, const uint8_t *b, size_t n) {
    while (n >= 128) {
        __m256i e0 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(a + 0)),
                                       _mm256_loadu_si256((const __m256i *)(b + 0)));
        __m256i e1 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(a + 32)),
                                       _mm256_loadu_si256((const __m256i *)(b + 32)));
        __m256i e2 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(a + 64)),
                                       _mm256_loadu_si256((const __m256i *)(b + 64)));
        __m256i e3 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(a + 96)),
                                       _mm256_loadu_si256((const __m256i *)(b + 96)));
        __m256i all = _mm256_and_si256(_mm256_and_si256(e0, e1), _mm256_and_si256(e2, e3));
        if (_mm256_movemask_epi8(all) != -1) return n;
        a += 128;
        b += 128;
        n -= 128;
    }
    while (n >= 32) {
        __m256i eq = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)a),
                                       _mm256_loadu_si256((const __m256i *)b));
        if (_mm256_movemask_epi8(eq) != -1) return n;
        a += 32;
        b += 32;
        n -= 32;
    }
    return rn_surface_diff_tail_sse2(a, b, n);
}
#endif

static inline size_t rn_surface_diff_tail(const void *pa, const void *pb, size_t n) {
    if (!n || pa == pb) return 0;
    const uint8_t *a = (const uint8_t *)pa;
    const uint8_t *b = (const uint8_t *)pb;
#if RN_SURFACE_HASH_CAN_AVX2
    if (n >= 32 && rn_surface_cpu_has_avx2()) return rn_surface_diff_tail_avx2(a, b, n);
#endif
    return rn_surface_diff_tail_sse2(a, b, n);
}

static inline int rn_surface_bytes_differ(const void *a, const void *b, size_t n) {
    return rn_surface_diff_tail(a, b, n) != 0;
}

// Dense rows usually differ at both ends. Otherwise keep scanning forward
// from the first change, growing the copied span on repeated hits. Only a
// fully compared, equal suffix is excluded from the copy.
static inline size_t rn_surface_dirty_end(const uint8_t *a, const uint8_t *b, size_t row, size_t left) {
    const size_t edge = 64;
    if (row - left <= 128 || memcmp(a + row - edge, b + row - edge, edge)) return row;
    const size_t stop = row - edge;
    for (size_t span = 128; span < stop - left; span *= 2) {
        left += span;
        const size_t tail = rn_surface_diff_tail(a + left, b + left, stop - left);
        if (!tail) return left;
        left = stop - tail;
    }
    return stop;
}

typedef struct {
    uint64_t compare_ns, copy_ns;
} rn_row_times;

// Half-open byte columns and rows, independent of the plane's texel size.
typedef struct { size_t left, right, first, end; } rn_byte_rect;
enum { RN_ROW_DAMAGE_LIMIT = 32 };
typedef struct {
    size_t first, end;
    unsigned count;
    rn_byte_rect rects[RN_ROW_DAMAGE_LIMIT];
} rn_row_damage;

static inline void rn_row_damage_init(rn_row_damage *damage, size_t rows) {
    damage->first = rows;
    damage->end = damage->count = 0;
}

// Rows (including worker stripes) arrive in order. On overflow cover all
// changes so far with the row envelope, never a truncated rectangle list.
static inline void rn_row_damage_append(rn_row_damage *damage, size_t row, rn_byte_rect rect) {
    if (!damage->count) damage->first = rect.first;
    damage->end = rect.end;
    rn_byte_rect *last = damage->count ? &damage->rects[damage->count - 1] : NULL;
    if (last && last->end == rect.first && last->left == rect.left && last->right == rect.right) {
        last->end = rect.end;
    } else if (damage->count == RN_ROW_DAMAGE_LIMIT) {
        damage->rects[0] = (rn_byte_rect){0, row, damage->first, damage->end};
        damage->count = 1;
    } else damage->rects[damage->count++] = rect;
}

// Dense output is cheaper to copy in bulk. Sampling only chooses how to
// copy: a row is skipped solely after a complete equality comparison.
static inline int rn_surface_writeback_compare(const uint8_t *dst, size_t dst_pitch,
                                               const uint8_t *src, size_t src_pitch,
                                               size_t row, size_t rows) {
    if (rows < 3) return 1;
    const size_t mid = rows / 2, last = rows - 1;
    const int eq = (!rn_surface_bytes_differ(dst, src, row)) +
        (!rn_surface_bytes_differ(dst + mid * dst_pitch, src + mid * src_pitch, row)) +
        (!rn_surface_bytes_differ(dst + last * dst_pitch, src + last * src_pitch, row));
    return eq >= 2;
}

// Every step-th row is compared (phase picks the residue class this check covers) and the first
// difference ends it. step 0 compares every row. Returns 1 when all sampled rows are equal.
#define RN_CLIENT_SAMPLE_STEP 4u
static inline int rn_rows_sample_equal(const uint8_t *dst, size_t dst_pitch, const uint8_t *src,
                                       size_t src_pitch, size_t row, size_t rows, unsigned step, unsigned phase) {
    if (!step) step = 1;
    for (size_t y = phase % step; y < rows; y += step)
        if (rn_surface_bytes_differ(dst + y * dst_pitch, src + y * src_pitch, row)) return 0;
    return 1;
}

// Packed images without damage-range tracking scan row by row with SIMD until
// the first differing row and copy the remaining suffix in one contiguous
// memcpy. Padded or damage-tracked images compare and copy each row
// independently so [damage->first, damage->end) stays exact.
static inline size_t rn_copy_texture_rows(uint8_t *dst, size_t dst_pitch, const uint8_t *src,
                                          size_t src_pitch, size_t row, size_t rows, int compare,
                                          rn_row_times *times, rn_row_damage *damage) {
    if (damage) rn_row_damage_init(damage, rows);
    if (!row || !rows) return 0;
    if (!damage && src_pitch == row && dst_pitch == row) {
        if (!compare) {
            const uint64_t start = times ? rn_profile_now() : 0;
            const size_t total = row * rows;
            memcpy(dst, src, total);
            if (times) times->copy_ns += rn_profile_now() - start;
            return total;
        }
        for (size_t y = 0; y < rows; y++) {
            const uint64_t cstart = times ? rn_profile_now() : 0;
            const int differs = rn_surface_bytes_differ(dst + y * row, src + y * row, row);
            if (times) times->compare_ns += rn_profile_now() - cstart;
            if (!differs) continue;
            const size_t tail = (rows - y) * row;
            const uint64_t mstart = times ? rn_profile_now() : 0;
            memcpy(dst + y * row, src + y * row, tail);
            if (times) times->copy_ns += rn_profile_now() - mstart;
            return tail;
        }
        return 0;
    }
    size_t copied = 0;
    for (size_t y = 0; y < rows; y++) {
        const uint8_t *s = src + y * src_pitch;
        uint8_t *d = dst + y * dst_pitch;
        size_t left = 0, right = row;
        if (compare) {
            const uint64_t start = times ? rn_profile_now() : 0;
            const size_t tail = rn_surface_diff_tail(d, s, row);
            if (tail && damage && row >= 512) {
                left = row - tail;
                right = rn_surface_dirty_end(d, s, row, left);
            }
            if (times) times->compare_ns += rn_profile_now() - start;
            if (!tail) continue;
        }
        const uint64_t start = times ? rn_profile_now() : 0;
        memcpy(d + left, s + left, right - left);
        if (times) times->copy_ns += rn_profile_now() - start;
        copied += right - left;
        if (damage) rn_row_damage_append(damage, row, (rn_byte_rect){left, right, y, y + 1});
    }
    return copied;
}
