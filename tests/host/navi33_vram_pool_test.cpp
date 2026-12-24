// SPDX-License-Identifier: BSD-3-Clause
// Host tests for rn_vram_pool::Pool overflow safety and fragmentation handling.
#include "rn_vram_pool.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <memory>

int main() {
    auto pool = std::make_unique<rn_vram_pool::Pool>();
    constexpr uint64_t kPage = 4096ull;
    // Allocate enough space for kMax alternating 1-page free holes + 1-page pinned spacers
    // plus one large 64-page block at the end.
    constexpr uint64_t kTotalPages = static_cast<uint64_t>(rn_vram_pool::Pool::kMax) * 2ull + 128ull;
    pool->init(kPage, kTotalPages * kPage);
    assert(pool->n == 1u && pool->freePages == kTotalPages);

    // Drain the entire pool in 1-page chunks up to 2*kMax + 64 pages, leaving 0 free segments.
    uint64_t off = 0;
    uint64_t holeOffs[rn_vram_pool::Pool::kMax];
    for (uint32_t i = 0; i < rn_vram_pool::Pool::kMax; i++) {
        assert(pool->alloc(kPage, &holeOffs[i]));
        assert(pool->alloc(kPage, &off)); // spacer stays allocated
    }
    uint64_t bigOff = 0;
    assert(pool->alloc(64ull * kPage, &bigOff));
    uint64_t smallExtra = 0;
    assert(pool->alloc(kPage, &smallExtra));
    // Consume remainder so the segment table is completely empty.
    uint64_t tailOff = 0;
    assert(pool->alloc(pool->freePages * kPage, &tailOff));
    assert(pool->n == 0u && pool->freePages == 0u);

    // Release all kMax non-adjacent 1-page holes to saturate seg[kMax].
    for (uint32_t i = 0; i < rn_vram_pool::Pool::kMax; i++) {
        pool->release(holeOffs[i], kPage);
    }
    assert(pool->n == rn_vram_pool::Pool::kMax);
    assert(pool->freePages == rn_vram_pool::Pool::kMax);
    assert(pool->droppedPages == 0u && pool->droppedRanges == 0u);

    // Releasing another 1-page unmergeable hole drops it without inflating freePages.
    pool->release(smallExtra, kPage);
    assert(pool->n == rn_vram_pool::Pool::kMax);
    assert(pool->freePages == rn_vram_pool::Pool::kMax);
    assert(pool->droppedPages == 1u && pool->droppedRanges == 1u);

    // Releasing a 64-page unmergeable block evicts one 1-page hole so the 64-page
    // run is preserved and allocatable.
    pool->release(bigOff, 64ull * kPage);
    assert(pool->n == rn_vram_pool::Pool::kMax);
    assert(pool->droppedPages == 2u && pool->droppedRanges == 2u);
    uint64_t sumPages = 0;
    for (uint32_t i = 0; i < pool->n; i++) {
        sumPages += pool->seg[i].pages;
        if (i > 0) assert(pool->seg[i - 1].first + pool->seg[i - 1].pages < pool->seg[i].first);
    }
    assert(sumPages == pool->freePages);
    assert(pool->largestPages() == 64ull);
    uint64_t reAlloc = 0;
    assert(pool->alloc(64ull * kPage, &reAlloc) && reAlloc == bigOff);

    std::printf("rn_vram_pool: ok\n");
    return 0;
}
