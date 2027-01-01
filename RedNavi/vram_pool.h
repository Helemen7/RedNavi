// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#pragma once
#include <stdint.h>

// The FRAGMENT of a page table entry for local VRAM: log2 of the number of 4 KB pages, from this one on, that the TLB may hold as one. The block has to start on a multiple of its
// size both in the address space and in VRAM, and to lie inside the mapping: `left` pages, this one included. At most 2 MB, which is one page table (512 entries).
static constexpr uint32_t kVmMaxFragment = 9;
static inline uint32_t rn_vm_fragment(uint64_t vaPage, uint64_t vramPage, uint32_t left) {
    uint32_t f = 0;
    while (f < kVmMaxFragment && !((vaPage | vramPage) & (1ull << f)) && (2ull << f) <= left) f++;
    return f;
}

// VRAM that no one else in the kext uses, handed out in 4 KB pages by first fit from a sorted list of free ranges that merge when they touch. A range allocator, not a buddy
// system: buffers come in any size up to 2 GB, a buddy system would round a 640 MB buffer up to 1 GB, and the list stays short because a buffer's neighbours are merged on free.
// No locking: the caller holds the buffer table's lock. The host test is tests/host/vram_pool_test.cpp.
struct VramPool {
    struct Seg { uint64_t first, pages; };
    // Free ranges are separated by what is allocated, so there are never more of them than allocations plus the ranges the pool starts with. A list of this size (65536
    // buffers, 8192 pieces of 2 MB in 16 GB, the ranges at start) never drops a freed range. The 256 entries of before filled up after a day of llama.cpp tests and dropped
    // every range that touched no other: the pages still counted as free but could not be handed out, and a 1 GB buffer failed with 13 GB "free" until a reboot (2026-12-08).
    static constexpr uint32_t kMax = 65536 + 8192 + 16;
    Seg *seg {nullptr};                                   // kMax entries, the caller's memory; without it the pool hands out nothing
    uint32_t n {0};
    uint64_t totalPages {0}, freePages {0};

    uint64_t freeBytes() const { return freePages * 4096; }
    uint64_t usedBytes() const { return (totalPages - freePages) * 4096; }

    void add(uint64_t base, uint64_t bytes) {
        if (!seg || !bytes) return;
        totalPages += bytes / 4096;
        release(base, bytes);
    }

    // An allocation of 2 MB or more starts on a 2 MB boundary of VRAM when a free range has room for that: RADV puts such buffers at 2 MB aligned addresses
    // (pte_fragment_size), and vmMap can give a page the 2 MB FRAGMENT (rednavi_vm_fragments) only when its VRAM offset is aligned like its address. The pages skipped in front stay free.
    bool alloc(uint64_t bytes, uint64_t *off) {
        const uint64_t pages = bytes / 4096;
        if (!pages) return false;
        for (uint64_t align = pages >= 512 ? 512 : 1;; align = 1) {
            for (uint32_t i = 0; i < n; i++) {
                const uint64_t at = (seg[i].first + align - 1) & ~(align - 1), lead = at - seg[i].first;
                if (seg[i].pages < lead + pages) continue;
                const uint64_t tail = seg[i].pages - lead - pages;
                if (lead && tail) {
                    if (n >= kMax) continue;
                    insert(i + 1, {at + pages, tail});
                    seg[i].pages = lead;
                } else if (lead) seg[i].pages = lead;
                else if (tail) seg[i] = {at + pages, tail};
                else erase(i);
                freePages -= pages;
                *off = at * 4096;
                return true;
            }
            if (align == 1) return false;                 // the second pass is the plain first fit
        }
    }

    void release(uint64_t off, uint64_t bytes) {
        const uint64_t first = off / 4096, pages = bytes / 4096;
        uint32_t i = 0;
        while (i < n && seg[i].first < first) i++;
        const bool joinPrev = i > 0 && seg[i - 1].first + seg[i - 1].pages == first;
        const bool joinNext = i < n && first + pages == seg[i].first;
        if (joinPrev && joinNext) { seg[i - 1].pages += pages + seg[i].pages; erase(i); }
        else if (joinPrev) seg[i - 1].pages += pages;
        else if (joinNext) { seg[i].first = first; seg[i].pages += pages; }
        else if (n < kMax) insert(i, {first, pages});
        freePages += pages;
    }

private:
    void insert(uint32_t at, Seg s) { for (uint32_t k = n; k > at; k--) seg[k] = seg[k - 1]; seg[at] = s; n++; }
    void erase(uint32_t at) { for (uint32_t k = at + 1; k < n; k++) seg[k - 1] = seg[k]; n--; }
};
