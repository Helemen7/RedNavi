#ifndef REDNAVI_VRAM_POOL_H
#define REDNAVI_VRAM_POOL_H
// SPDX-License-Identifier: BSD-3-Clause
//
// Pure 4 KiB page-range allocator for device-local VRAM, CPU-visible VRAM,
// and Navi 33 GART windows. Sorted free-range list with neighbor coalescing
// and overflow protection that retains larger free runs and keeps freePages
// strictly equal to the sum of tracked segments.

#include <stdint.h>

namespace rn_vram_pool {

struct Pool {
    struct Seg {
        uint64_t first;
        uint64_t pages;
    };
    static constexpr uint32_t kMax = 4096;
    Seg seg[kMax]{};
    uint32_t n {0};
    uint64_t totalPages {0};
    uint64_t freePages {0};
    uint64_t droppedPages {0};
    uint32_t droppedRanges {0};

    void init(uint64_t base, uint64_t bytes) {
        n = 1;
        seg[0] = {base / 4096, bytes / 4096};
        totalPages = freePages = bytes / 4096;
        droppedPages = 0;
        droppedRanges = 0;
    }

    void add(uint64_t base, uint64_t bytes) {
        if (n < kMax) {
            seg[n++] = {base / 4096, bytes / 4096};
            totalPages += bytes / 4096;
            freePages += bytes / 4096;
        }
    }

    bool alloc(uint64_t bytes, uint64_t *off) {
        const uint64_t pages = bytes / 4096;
        if (!pages) return false;
        for (uint32_t i = 0; i < n; i++) {
            if (seg[i].pages < pages) continue;
            *off = seg[i].first * 4096;
            seg[i].first += pages;
            seg[i].pages -= pages;
            if (seg[i].pages == 0) {
                for (uint32_t k = i + 1; k < n; k++) seg[k - 1] = seg[k];
                n--;
            }
            freePages -= pages;
            return true;
        }
        return false;
    }

    bool allocAligned(uint64_t bytes, uint64_t alignPages, uint64_t *off) {
        if (alignPages <= 1ull || (alignPages & (alignPages - 1ull)) != 0ull)
            return alloc(bytes, off);
        const uint64_t pages = bytes / 4096;
        if (!pages) return false;
        const uint64_t mask = alignPages - 1ull;
        for (uint32_t i = 0; i < n; i++) {
            const uint64_t alignedFirst = (seg[i].first + mask) & ~mask;
            const uint64_t lead = alignedFirst - seg[i].first;
            if (seg[i].pages < lead + pages) continue;
            const uint64_t tail = seg[i].pages - lead - pages;
            if (lead > 0 && tail > 0 && n >= kMax) continue;
            *off = alignedFirst * 4096;
            if (lead == 0 && tail == 0) {
                for (uint32_t k = i + 1; k < n; k++) seg[k - 1] = seg[k];
                n--;
            } else if (lead == 0) {
                seg[i].first = alignedFirst + pages;
                seg[i].pages = tail;
            } else if (tail == 0) {
                seg[i].pages = lead;
            } else {
                for (uint32_t k = n; k > i + 1; k--) seg[k] = seg[k - 1];
                seg[i].pages = lead;
                seg[i + 1] = {alignedFirst + pages, tail};
                n++;
            }
            freePages -= pages;
            return true;
        }
        return alloc(bytes, off);
    }

    uint64_t largestPages() const {
        uint64_t best = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (seg[i].pages > best) best = seg[i].pages;
        }
        return best;
    }

    void release(uint64_t off, uint64_t bytes) {
        const uint64_t first = off / 4096;
        const uint64_t pages = bytes / 4096;
        if (!pages) return;
        uint32_t i = 0;
        while (i < n && seg[i].first < first) i++;
        const bool joinPrev = i > 0 && seg[i - 1].first + seg[i - 1].pages == first;
        const bool joinNext = i < n && first + pages == seg[i].first;
        if (joinPrev && joinNext) {
            seg[i - 1].pages += pages + seg[i].pages;
            for (uint32_t k = i + 1; k < n; k++) seg[k - 1] = seg[k];
            n--;
            freePages += pages;
        } else if (joinPrev) {
            seg[i - 1].pages += pages;
            freePages += pages;
        } else if (joinNext) {
            seg[i].first = first;
            seg[i].pages += pages;
            freePages += pages;
        } else if (n < kMax) {
            for (uint32_t k = n; k > i; k--) seg[k] = seg[k - 1];
            seg[i] = {first, pages};
            n++;
            freePages += pages;
        } else {
            // Segment table is full and unmergeable: retain the larger free run
            // by evicting the smallest tracked segment if `pages` is larger, and
            // keep `freePages` strictly equal to the sum of tracked segments.
            uint32_t minIdx = 0;
            for (uint32_t k = 1; k < n; k++) {
                if (seg[k].pages < seg[minIdx].pages) minIdx = k;
            }
            if (pages > seg[minIdx].pages) {
                const uint64_t victimPages = seg[minIdx].pages;
                droppedPages += victimPages;
                droppedRanges++;
                freePages = (freePages >= victimPages) ? (freePages - victimPages) : 0ull;
                for (uint32_t k = minIdx + 1; k < n; k++) seg[k - 1] = seg[k];
                n--;
                uint32_t ins = 0;
                while (ins < n && seg[ins].first < first) ins++;
                for (uint32_t k = n; k > ins; k--) seg[k] = seg[k - 1];
                seg[ins] = {first, pages};
                n++;
                freePages += pages;
            } else {
                droppedPages += pages;
                droppedRanges++;
            }
        }
    }
};

} // namespace rn_vram_pool

#endif
