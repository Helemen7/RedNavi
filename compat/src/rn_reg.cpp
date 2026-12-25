// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <amd/rn_device.h>
#include <string.h>

extern "C" {

void rn_device_init(struct rn_device *adev, const char *name, volatile void *rmmio, size_t rmmio_size) {
    memset(adev, 0, sizeof(*adev));
    adev->dev.name = name;
    adev->rmmio = static_cast<volatile u8 *>(rmmio);
    adev->rmmio_size = rmmio_size;
    spin_lock_init(&adev->mmio_idx_lock);
}

// Registers inside the mapped BAR are read directly. Anything past its end goes through the RSMU index/data pair of the NBIO
// (the indirect register path amdgpu uses for these ASICs); the index is the register's byte address.
u32 rn_rreg32(struct rn_device *adev, u32 reg) {
    size_t off = (size_t)reg * 4;
    if (off + 4 <= adev->rmmio_size) return readl(adev->rmmio + off);
    spin_lock(&adev->mmio_idx_lock);
    writel((u32)off, adev->rmmio + RN_RSMU_INDEX);
    (void)readl(adev->rmmio + RN_RSMU_INDEX);
    u32 v = readl(adev->rmmio + RN_RSMU_DATA);
    spin_unlock(&adev->mmio_idx_lock);
    return v;
}

void rn_wreg32(struct rn_device *adev, u32 reg, u32 v) {
    size_t off = (size_t)reg * 4;
    if (off + 4 <= adev->rmmio_size) { writel(v, adev->rmmio + off); return; }
    spin_lock(&adev->mmio_idx_lock);
    writel((u32)off, adev->rmmio + RN_RSMU_INDEX);
    (void)readl(adev->rmmio + RN_RSMU_INDEX);
    writel(v, adev->rmmio + RN_RSMU_DATA);
    spin_unlock(&adev->mmio_idx_lock);
}


u32 rn_vram_rd32(struct rn_device *adev, u64 off) {
    spin_lock(&adev->mmio_idx_lock);
    writel((u32)off | 0x80000000u, adev->rmmio + RN_MM_INDEX);
    writel((u32)(off >> 31), adev->rmmio + RN_MM_INDEX_HI);
    u32 v = readl(adev->rmmio + RN_MM_DATA);
    spin_unlock(&adev->mmio_idx_lock);
    return v;
}

void rn_vram_wr32(struct rn_device *adev, u64 off, u32 v) {
    spin_lock(&adev->mmio_idx_lock);
    writel((u32)off | 0x80000000u, adev->rmmio + RN_MM_INDEX);
    writel((u32)(off >> 31), adev->rmmio + RN_MM_INDEX_HI);
    writel(v, adev->rmmio + RN_MM_DATA);
    spin_unlock(&adev->mmio_idx_lock);
}

// Batched PTE / zero writes into VRAM via MM_INDEX/MM_DATA. Holds mmio_idx_lock for at most 64 PTEs (128 dwords)
// per chunk so concurrent MMIO/DMCUB callers are never starved, and only writes MM_INDEX_HI when the 2 GB bank changes.
void rn_vram_wr_ptes(struct rn_device *adev, u64 off, const u64 *ptes, u32 count) {
    u32 i = 0;
    while (i < count) {
        const u32 n = (count - i > 64u) ? 64u : (count - i);
        u64 cur = off + (u64)i * 8u;
        u32 hi = (u32)(cur >> 31);
        spin_lock(&adev->mmio_idx_lock);
        writel(hi, adev->rmmio + RN_MM_INDEX_HI);
        for (u32 j = 0; j < n; j++, cur += 8u) {
            const u64 pte = ptes[i + j];
            const u32 hiLo = (u32)(cur >> 31);
            if (hiLo != hi) { hi = hiLo; writel(hi, adev->rmmio + RN_MM_INDEX_HI); }
            writel((u32)cur | 0x80000000u, adev->rmmio + RN_MM_INDEX);
            writel((u32)pte, adev->rmmio + RN_MM_DATA);
            const u64 curHi = cur + 4u;
            const u32 hiHi = (u32)(curHi >> 31);
            if (hiHi != hi) { hi = hiHi; writel(hi, adev->rmmio + RN_MM_INDEX_HI); }
            writel((u32)curHi | 0x80000000u, adev->rmmio + RN_MM_INDEX);
            writel((u32)(pte >> 32), adev->rmmio + RN_MM_DATA);
        }
        spin_unlock(&adev->mmio_idx_lock);
        i += n;
    }
}

void rn_vram_zero_dwords(struct rn_device *adev, u64 off, u32 dwords) {
    u32 i = 0;
    while (i < dwords) {
        const u32 n = (dwords - i > 128u) ? 128u : (dwords - i);
        u64 cur = off + (u64)i * 4u;
        u32 hi = (u32)(cur >> 31);
        spin_lock(&adev->mmio_idx_lock);
        writel(hi, adev->rmmio + RN_MM_INDEX_HI);
        for (u32 j = 0; j < n; j++, cur += 4u) {
            const u32 hiCur = (u32)(cur >> 31);
            if (hiCur != hi) { hi = hiCur; writel(hi, adev->rmmio + RN_MM_INDEX_HI); }
            writel((u32)cur | 0x80000000u, adev->rmmio + RN_MM_INDEX);
            writel(0u, adev->rmmio + RN_MM_DATA);
        }
        spin_unlock(&adev->mmio_idx_lock);
        i += n;
    }
}

}
