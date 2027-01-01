// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// The VRAM range allocator (RedNavi/vram_pool.h) against a map of pages: nothing handed out twice, nothing lost, free ranges merged.
#include "vram_pool.h"
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static std::vector<VramPool::Seg> store(VramPool::kMax);
static VramPool fresh() { VramPool p; p.seg = store.data(); return p; }

static void check(const VramPool &p) {
    uint64_t sum = 0;
    for (uint32_t i = 0; i < p.n; i++) {
        CHECK(p.seg[i].pages > 0);
        if (i) CHECK(p.seg[i - 1].first + p.seg[i - 1].pages < p.seg[i].first);     // sorted, and touching ranges are one
        sum += p.seg[i].pages;
    }
    CHECK(sum == p.freePages);
}

int main() {
    constexpr uint64_t MB = 1ull << 20;
    uint64_t off = 0;

    VramPool none;
    none.add(0, MB);
    CHECK(!none.alloc(4096, &off) && none.totalPages == 0 && none.usedBytes() == 0 && none.freeBytes() == 0);

    VramPool p = fresh();                                 // ranges added in any order, touching ones merge
    p.add(64 * MB, 64 * MB); p.add(0, 16 * MB); p.add(128 * MB, 64 * MB);
    check(p);
    CHECK(p.n == 2 && p.totalPages == 144 * MB / 4096);
    CHECK(p.usedBytes() == 0 && p.freeBytes() == 144 * MB);
    CHECK(p.alloc(128 * MB, &off) && off == 64 * MB);
    CHECK(p.usedBytes() == 128 * MB && p.freeBytes() == 16 * MB);
    p.release(off, 128 * MB);
    CHECK(p.usedBytes() == 0 && p.freeBytes() == 144 * MB);

    p = fresh();                                          // 2 MB alignment keeps the skipped pages; without an aligned place the plain first fit serves
    p.add(4096, 8 * MB);
    CHECK(p.alloc(2 * MB, &off) && off == 2 * MB);
    CHECK(p.alloc(4096, &off) && off == 4096);
    check(p);
    p = fresh();
    p.add(4096, 2 * MB);
    CHECK(p.alloc(2 * MB, &off) && off == 4096 && p.n == 0 && p.freePages == 0);

    // More separate free ranges than the 256 entries of the old list: all of it comes back.
    p = fresh();
    p.add(0, 256 * MB);
    std::vector<uint64_t> held;
    while (p.alloc(4096, &off)) held.push_back(off);
    CHECK(held.size() == 65536);
    for (size_t i = 0; i < held.size(); i += 2) p.release(held[i], 4096);
    check(p);
    CHECK(p.n == 32768);
    for (size_t i = 1; i < held.size(); i += 2) p.release(held[i], 4096);
    CHECK(p.n == 1 && p.alloc(256 * MB, &off) && off == 0);

    // Random use against a page map.
    p = fresh();
    p.add(3 * 4096, 40 * MB); p.add(100 * MB, 60 * MB);
    const uint64_t total = p.totalPages;
    std::vector<char> used(160 * MB / 4096, 0);
    struct Buf { uint64_t off, pages; };
    std::vector<Buf> bufs;
    std::mt19937 rng(1);
    for (int step = 0; step < 200000; step++) {
        if (bufs.empty() || rng() % 100 < 52) {
            const uint64_t pages = rng() % 8 ? 1 + rng() % 64 : 512 + rng() % 2048;
            if (p.alloc(pages * 4096, &off)) {
                for (uint64_t k = 0; k < pages; k++) { CHECK(!used[off / 4096 + k]); used[off / 4096 + k] = 1; }
                bufs.push_back({off, pages});
            }
        } else {
            const size_t i = rng() % bufs.size();
            for (uint64_t k = 0; k < bufs[i].pages; k++) used[bufs[i].off / 4096 + k] = 0;
            p.release(bufs[i].off, bufs[i].pages * 4096);
            bufs[i] = bufs.back(); bufs.pop_back();
        }
        if (step % 1000 == 0) check(p);
    }
    for (const Buf &b : bufs) p.release(b.off, b.pages * 4096);
    check(p);
    CHECK(p.n == 2 && p.freePages == total);

    // The FRAGMENT of a page table entry.
    CHECK(rn_vm_fragment(0, 0, 1) == 0 && rn_vm_fragment(0, 0, 2) == 1 && rn_vm_fragment(0, 0, 3) == 1);
    CHECK(rn_vm_fragment(512, 1024, 512) == 9 && rn_vm_fragment(0, 0, 1u << 18) == 9);                 // no more than 2 MB
    CHECK(rn_vm_fragment(512, 1024, 511) == 8);                                                        // the mapping ends before the block would
    CHECK(rn_vm_fragment(512, 1025, 512) == 0 && rn_vm_fragment(16, 512, 512) == 4 && rn_vm_fragment(512, 16, 512) == 4);
    // As vmMap walks a mapping: the blocks cover it without a gap, each is aligned on both sides, inside the mapping and inside one page table.
    for (int i = 0; i < 20000; i++) {
        const uint64_t va = rng() % 4096 * (rng() % 2 ? 1 : 512), pa = rng() % 4096 * (rng() % 2 ? 1 : 512);
        const uint32_t pages = 1 + rng() % 3000;
        uint32_t at = 0;
        while (at < pages) {
            const uint64_t block = 1ull << rn_vm_fragment(va + at, pa + at, pages - at);
            CHECK((va + at) % block == 0 && (pa + at) % block == 0 && block <= pages - at && (va + at) / 512 == (va + at + block - 1) / 512);
            at += static_cast<uint32_t>(block);
        }
        CHECK(at == pages);
    }
    printf("vram_pool_test: ok\n");
}
