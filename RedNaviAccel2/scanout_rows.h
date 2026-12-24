// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace rn_scanout {
// Do not use the kernel's general-purpose memcpy on a write-combined BAR.
// Complete 64-byte lines with integer streaming stores, without reading the
// destination or borrowing userspace SIMD state. The presenter fences once.
inline bool copyPackedRows(uint8_t *dst, size_t dstPitch, const uint8_t *src, size_t srcPitch,
                           size_t bytes, size_t rows) {
#if defined(__x86_64__)
    if (!bytes || !rows || ((reinterpret_cast<uintptr_t>(dst) | dstPitch | bytes) & 63u) ||
        bytes > dstPitch || bytes > srcPitch) return false;
    for (size_t y = 0; y < rows; ++y) {
        uint64_t *out = reinterpret_cast<uint64_t *>(dst + y * dstPitch);
        const uint8_t *in = src + y * srcPitch;
        for (size_t i = 0; i < bytes; i += 64) {
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
            for (unsigned j = 0; j < 8; ++j) {
                uint64_t word;
                __builtin_memcpy(&word, in + i + 8 * j, sizeof(word));
                __asm__ volatile("movnti %1, %0" : "=m"(out[i / 8 + j]) : "r"(word));
            }
        }
    }
    return true;
#else
    (void)dst; (void)dstPitch; (void)src; (void)srcPitch; (void)bytes; (void)rows;
    return false;
#endif
}

static inline uint32_t packArgb2101010ToBgra8(uint32_t p) {
    return (p >> 30) * 0x55000000u | ((p >> 6) & 0x00ff0000u) |
           ((p >> 4) & 0x0000ff00u) | ((p >> 2) & 0x000000ffu);
}

// Streaming integer conversion for 'l10r' (ARGB2101010 -> BGRA8888) into a
// write-combined scanout BAR: packs pairs of pixels into 64-bit movnti stores
// completing full 64-byte write-combining lines without touching FPU/SIMD state.
inline bool copyL10rToBgraRows(uint8_t *dst, size_t dstPitch, const uint8_t *src, size_t srcPitch,
                               size_t width, size_t rows) {
#if defined(__x86_64__)
    const size_t bytes = width * 4u;
    if (!bytes || !rows || ((reinterpret_cast<uintptr_t>(dst) | dstPitch | bytes) & 63u) ||
        bytes > dstPitch || bytes > srcPitch) return false;
    for (size_t y = 0; y < rows; ++y) {
        uint64_t *out = reinterpret_cast<uint64_t *>(dst + y * dstPitch);
        const uint8_t *in = src + y * srcPitch;
        for (size_t i = 0; i < bytes; i += 64u) {
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
            for (unsigned j = 0; j < 8u; ++j) {
                uint32_t p0, p1;
                __builtin_memcpy(&p0, in + i + 8u * j, sizeof(p0));
                __builtin_memcpy(&p1, in + i + 8u * j + 4u, sizeof(p1));
                const uint64_t word = static_cast<uint64_t>(packArgb2101010ToBgra8(p0)) |
                                      (static_cast<uint64_t>(packArgb2101010ToBgra8(p1)) << 32);
                __asm__ volatile("movnti %1, %0" : "=m"(out[i / 8u + j]) : "r"(word));
            }
        }
    }
    return true;
#else
    (void)dst; (void)dstPitch; (void)src; (void)srcPitch; (void)width; (void)rows;
    return false;
#endif
}
}
