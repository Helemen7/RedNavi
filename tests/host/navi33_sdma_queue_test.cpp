// SPDX-License-Identifier: BSD-3-Clause
// Host test for Navi 33 SDMA 6.0.2 MES queue contract and CP DMA VRAM zero-fill.
#include "navi33_sdma_queue.h"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace rn_navi33::sdma;

int main() {
    // 1. NBIO S2A_DOORBELL_ENTRY_2_CTRL encoding.
    const uint32_t s2a = encodeS2aDoorbellEntry2(0x00000000u, true, kDoorbellDword, kDoorbellRangeTotal * 2u);
    assert((s2a & 0x1u) == 1u);
    assert(((s2a >> 1) & 0x1Fu) == 0xEu);
    assert(((s2a >> 7) & 0x3FFu) == kDoorbellDword);
    assert(((s2a >> 17) & 0xFFu) == (kDoorbellRangeTotal * 2u));
    assert(((s2a >> 28) & 0xFu) == 0x3u);
    assert((encodeS2aDoorbellEntry2(s2a, false, 0, 0) & 0x1u) == 0u);

    // 2. struct v11_sdma_mqd layout verification.
    uint32_t mqd[64];
    MqdParams mp{};
    mp.ringGpuVa = 0x7fff00400000ull;
    mp.ringBytes = kRingBytes;
    mp.rptrGpuVa = mp.ringGpuVa + kRptrOffset;
    mp.wptrGpuVa = mp.ringGpuVa + kWptrOffset;
    mp.csaGpuVa = mp.ringGpuVa + kCsaOffset;
    mp.fenceGpuVa = mp.ringGpuVa + kFenceOffset;
    mp.doorbellDword = kDoorbellDword;
    assert(buildMqd(mqd, 64, mp));
    // RB_SIZE = log2(16384/4) = 12 in bits 5:1, F32_WPTR_POLL (1<<11), RPTR_WB (1<<12), TIMER=4 (4<<16).
    assert(((mqd[0] >> 1) & 0x1Fu) == 12u);
    assert((mqd[0] & (1u << 11)) != 0u);
    assert((mqd[0] & (1u << 12)) != 0u);
    assert(((mqd[0] >> 16) & 0x1Fu) == 4u);
    assert(mqd[1] == static_cast<uint32_t>(mp.ringGpuVa >> 8));
    assert(mqd[2] == static_cast<uint32_t>(mp.ringGpuVa >> 40));
    assert(mqd[7] == static_cast<uint32_t>(mp.rptrGpuVa >> 32));
    assert(mqd[8] == static_cast<uint32_t>(mp.rptrGpuVa & 0xffffffffu));
    assert(mqd[17] == (1u << 28));
    assert(mqd[19] == (kDoorbellDword << 2));
    assert(mqd[26] == static_cast<uint32_t>(mp.wptrGpuVa >> 32));
    assert(mqd[27] == static_cast<uint32_t>(mp.wptrGpuVa & 0xffffffffu));
    assert(mqd[43] == static_cast<uint32_t>(mp.fenceGpuVa & 0xffffffffu));
    assert(mqd[44] == static_cast<uint32_t>(mp.fenceGpuVa >> 32));

    // Reject misaligned ring / bad size.
    MqdParams bad = mp;
    bad.ringGpuVa = 0x123u;
    assert(!buildMqd(mqd, 64, bad));

    // 3. Multi-chunk SDMA CONST_FILL (> 512 MiB split).
    uint32_t pkt[64];
    const uint64_t fillBytes = (1ull << 30) + 4096ull; // 1 GiB + 4 KiB -> 3 chunks
    const uint32_t nFill = buildConstFill(pkt, 64, 0x8000100000ull, 0u, fillBytes);
    assert(nFill == 15u);
    assert(pkt[0] == (kOpConstFill | kFillSizeDword));
    assert(pkt[4] == (kMaxChunkBytes - 1u));
    assert(pkt[14] == 4095u);

    // 4. SDMA COPY_LINEAR, IB alignment & fence + trap.
    assert(buildCopyLinear(pkt, 64, 0x10000ull, 0x20000ull, 8192u) == 7u);
    assert(wptrToBytes(16u) == 64u && rptrFromBytes(64u) == 16u);
    for (uint32_t w = 0; w < 16u; w++) {
        assert(((w + ibAlignNops(w) + 6u) & 7u) == 0u);
    }
    assert(buildIndirectBuffer(pkt, 64, 3u, 0x100000ull, 64u, 0x200000ull) == 6u);
    assert(pkt[0] == (kOpIndirectBuffer | (3u << 16)));
    assert(buildIndirectBuffer(pkt, 64, 3u, 0x100004ull, 64u) == 0u); // must be 32-byte aligned
    assert(buildFence(pkt, 64, 0x7fff00001000ull, 0x42u, true) == 6u);
    assert(pkt[0] == (kOpFence | kFenceMtypeUc));
    assert(pkt[3] == 0x42u && pkt[4] == kOpTrap);

    // 5. GFX11 CP DMA (PKT3_DMA_DATA) VRAM zeroing fallback for 2 GiB (64 * 32 MiB = 448 dwords).
    uint32_t cpBuf[512];
    const uint32_t cpN = buildCpDmaFill(cpBuf, 512, 0x8000000000ull, 0u, 2ull << 30);
    assert(cpN == 64u * 7u);
    assert((cpBuf[1] & (1u << 31)) == 0u);             // intermediate chunk has no CP_SYNC
    assert((cpBuf[cpN - 6u] & (1u << 31)) != 0u);      // final chunk sets CP_SYNC
    for (uint32_t i = 0; i < 64; ++i) {
        const uint32_t *p = cpBuf + 7 * i;
        assert(p[0] == 0xc0055000u);
        assert(p[1] == (i == 63 ? 0xc0300000u : 0x40300000u));
        assert(p[4] == i * 0x02000000u && p[5] == 0x80u);
        assert(p[6] == 0x02000000u);
    }
    assert(buildCpDmaFill(cpBuf, 7, 0x8010000000ull, 0u, 4096) == 7);
    assert(cpBuf[1] == 0xc0300000u && cpBuf[6] == 4096u);
    assert(buildCpDmaFill(cpBuf, 14, 0x80ff000000ull, 0u, (32ull << 20) + 4096) == 14);
    assert(cpBuf[11] == 0x01000000u && cpBuf[12] == 0x81u && cpBuf[13] == 4096u);

    std::puts("navi33_sdma_queue_test: ok");
    return 0;
}
