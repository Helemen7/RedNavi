// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 darrenintr and RedNavi contributors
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
}
