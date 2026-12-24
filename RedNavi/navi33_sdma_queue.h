// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Pure host-testable contract for Navi 33 (RX 7600) SDMA 6.0.2 MES queue
// bring-up, packet emission (CONST_FILL, COPY_LINEAR, FENCE, TRAP, IB),
// and GFX11 CP DMA (PKT3_DMA_DATA) VRAM zero-fill fallback.
//
// Register/MQD/packet layouts match Linux MIT-licensed headers:
//   - drivers/gpu/drm/amd/include/v11_structs.h (struct v11_sdma_mqd)
//   - drivers/gpu/drm/amd/amdgpu/sdma_v6_0_0_pkt_open.h
//   - drivers/gpu/drm/amd/amdgpu/sdma_v6_0.c
//   - drivers/gpu/drm/amd/amdgpu/nbio_v4_3.c (nbio_v4_3_sdma_doorbell_range)
//   - drivers/gpu/drm/amd/amdgpu/amdgpu_doorbell.h (AMDGPU_NAVI10_DOORBELL_sDMA_ENGINE0)
#ifndef REDNAVI_NAVI33_SDMA_QUEUE_H
#define REDNAVI_NAVI33_SDMA_QUEUE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rn_navi33 { namespace sdma {

// Doorbell layout from Linux soc21.c / amdgpu_doorbell.h:
//   AMDGPU_NAVI10_DOORBELL_sDMA_ENGINE0 = 0x100 (64-bit doorbell slot -> dword 0x200)
//   sdma_doorbell_range = 20 per instance (2 instances -> 40 slots on Navi 33)
constexpr uint32_t kDoorbellSlot = 0x100u;
constexpr uint32_t kDoorbellDword = kDoorbellSlot << 1; // 0x200
constexpr uint32_t kDoorbellRangeSlots = 20u;
constexpr uint32_t kDoorbellRangeTotal = kDoorbellRangeSlots * 2u; // 40 (SDMA0 + SDMA1)

// Dedicated GART-mapped workspace layout for the MES-managed SDMA0 legacy queue:
//   [0x0000 .. 0x3FFF] 16 KiB ring buffer (4096 dwords)
//   [0x4000 .. 0x4FFF] 4 KiB MQD (struct v11_sdma_mqd, 512 bytes used)
//   [0x5000 .. 0x5FFF] 4 KiB shadow pointers (rptr +0x00, wptr +0x08, fence +0x10)
//   [0x6000 .. 0x6FFF] 4 KiB CSA (context save area)
constexpr uint32_t kRingBytes = 0x4000u;
constexpr uint32_t kRingDwords = kRingBytes / 4u;
constexpr uint32_t kMqdOffset = 0x4000u;
constexpr uint32_t kShadowOffset = 0x5000u;
constexpr uint32_t kRptrOffset = kShadowOffset + 0x00u;
constexpr uint32_t kWptrOffset = kShadowOffset + 0x08u;
constexpr uint32_t kFenceOffset = kShadowOffset + 0x10u;
constexpr uint32_t kCsaOffset = 0x6000u;
constexpr uint32_t kTotalWorkspaceBytes = 0x7000u;

// SDMA 6.0 packet opcodes (sdma_v6_0_0_pkt_open.h).
constexpr uint32_t kOpNop = 0u;
constexpr uint32_t kOpCopy = 1u;
constexpr uint32_t kSubOpCopyLinear = 0u;
constexpr uint32_t kOpIndirectBuffer = 4u;
constexpr uint32_t kOpFence = 5u;
constexpr uint32_t kOpTrap = 6u;
constexpr uint32_t kOpConstFill = 11u;

// Max bytes per single SDMA 6.0 CONST_FILL / COPY_LINEAR packet (29-bit count + 1, capped at 512 MiB chunk).
constexpr uint32_t kMaxChunkBytes = 1u << 29; // 512 MiB per packet (count = bytes - 1 <= 0x1fffffff)
// Fill size encoding in SDMA_PKT_CONSTANT_FILL_HEADER.fillsize (bits 31:30): 2 = 32-bit dword fill.
constexpr uint32_t kFillSizeDword = 2u << 30;
// Fence MTYPE = 3 (Uncached UC, bits 18:16).
constexpr uint32_t kFenceMtypeUc = 3u << 16;

// NBIO 4.3 S2A_DOORBELL_ENTRY_2_CTRL bit layout (nbio_v4_3_sdma_doorbell_range):
//   bit 0      ENABLE = 1
//   bits 5:1   AWID = 0xe
//   bits 16:7  RANGE_OFFSET = doorbellIndex (dword index, 64-bit aligned)
//   bits 24:17 RANGE_SIZE = doorbellSize (dword count)
//   bits 31:28 AWADDR_31_28_VALUE = 0x3
inline uint32_t encodeS2aDoorbellEntry2(uint32_t existing, bool enable,
                                        uint32_t doorbellDwordIndex, uint32_t doorbellDwordSize) {
    constexpr uint32_t kClearMask = 0x00000001u | 0x0000003Eu | 0x0001FF80u | 0x01FE0000u | 0xF0000000u;
    uint32_t v = existing & ~kClearMask;
    if (!enable) return v;
    v |= 0x1u;
    v |= (0xEu << 1);
    v |= ((doorbellDwordIndex << 7) & 0x0001FF80u);
    v |= ((doorbellDwordSize << 17) & 0x01FE0000u);
    v |= (0x3u << 28);
    return v;
}

// Exact dword offsets inside struct v11_sdma_mqd (v11_structs.h).
struct MqdParams {
    uint64_t ringGpuVa = 0;
    uint32_t ringBytes = kRingBytes;
    uint64_t rptrGpuVa = 0;
    uint64_t wptrGpuVa = 0;
    uint64_t csaGpuVa = 0;
    uint64_t fenceGpuVa = 0;
    uint32_t doorbellDword = kDoorbellDword;
    uint32_t ibCntlDefault = 0x00000101u; // regSDMA0_QUEUE0_IB_CNTL_DEFAULT (0x100) | IB_ENABLE (bit 0)
};

// Populate the first 64 dwords (256 bytes) of struct v11_sdma_mqd matching sdma_v6_0_mqd_init.
inline bool buildMqd(uint32_t *mqdDwords, size_t maxDwords, const MqdParams &p) {
    if (!mqdDwords || maxDwords < 64u) return false;
    if (!p.ringGpuVa || (p.ringGpuVa & 255ull) != 0ull) return false;
    if (p.ringBytes < 256u || (p.ringBytes & (p.ringBytes - 1u)) != 0u) return false;
    if (!p.rptrGpuVa || !p.wptrGpuVa || (p.rptrGpuVa & 3ull) || (p.wptrGpuVa & 3ull)) return false;

    memset(mqdDwords, 0, 64u * sizeof(uint32_t));
    uint32_t rbOrder = 0;
    while ((4u << rbOrder) < p.ringBytes) rbOrder++;

    // SDMA0_QUEUE0_RB_CNTL (gc_11_0_0_sh_mask.h / gc_regs.h):
    //   RB_SIZE (bits 5:1) = order_base_2(ringBytes / 4)
    //   F32_WPTR_POLL_ENABLE (bit 11) = 1
    //   RPTR_WRITEBACK_ENABLE (bit 12) = 1
    //   RPTR_WRITEBACK_TIMER (bits 20:16) = 4
    const uint32_t rbCntl =
        ((rbOrder << 1) & 0x3Eu) |
        (1u << 11) |
        (1u << 12) |
        (4u << 16);

    mqdDwords[0]  = rbCntl;                                          // sdmax_rlcx_rb_cntl
    mqdDwords[1]  = static_cast<uint32_t>((p.ringGpuVa >> 8) & 0xffffffffu); // sdmax_rlcx_rb_base
    mqdDwords[2]  = static_cast<uint32_t>((p.ringGpuVa >> 40) & 0xffffffffu);// sdmax_rlcx_rb_base_hi
    mqdDwords[7]  = static_cast<uint32_t>(p.rptrGpuVa >> 32);        // sdmax_rlcx_rb_rptr_addr_hi
    mqdDwords[8]  = static_cast<uint32_t>(p.rptrGpuVa & 0xffffffffu);// sdmax_rlcx_rb_rptr_addr_lo
    mqdDwords[9]  = p.ibCntlDefault;                                 // sdmax_rlcx_ib_cntl
    mqdDwords[17] = (1u << 28);                                      // sdmax_rlcx_doorbell (ENABLE = bit 28)
    mqdDwords[19] = (p.doorbellDword & 0x03FFFFFFu) << 2;            // sdmax_rlcx_doorbell_offset
    mqdDwords[20] = static_cast<uint32_t>(p.csaGpuVa & 0xffffffffu); // sdmax_rlcx_csa_addr_lo
    mqdDwords[21] = static_cast<uint32_t>(p.csaGpuVa >> 32);         // sdmax_rlcx_csa_addr_hi
    mqdDwords[25] = 0x00000000u;                                     // sdmax_rlcx_dummy_reg
    mqdDwords[26] = static_cast<uint32_t>(p.wptrGpuVa >> 32);        // sdmax_rlcx_rb_wptr_poll_addr_hi
    mqdDwords[27] = static_cast<uint32_t>(p.wptrGpuVa & 0xffffffffu);// sdmax_rlcx_rb_wptr_poll_addr_lo
    mqdDwords[28] = 0x00004000u;                                     // sdmax_rlcx_rb_aql_cntl default
    mqdDwords[43] = static_cast<uint32_t>(p.fenceGpuVa & 0xffffffffu);// sdmax_rlcx_f32_dbg0
    mqdDwords[44] = static_cast<uint32_t>(p.fenceGpuVa >> 32);       // sdmax_rlcx_f32_dbg1
    return true;
}

// Emit SDMA 6.0 CONST_FILL packets to fill `byteCount` bytes at `dstGpuVa` with 32-bit `fillValue`.
// Splits large ranges into <= 512 MiB chunks. Returns dwords written (0 on error).
inline uint32_t buildConstFill(uint32_t *out, uint32_t maxDwords,
                               uint64_t dstGpuVa, uint32_t fillValue, uint64_t byteCount) {
    if (!out || !byteCount || (dstGpuVa & 3ull) || (byteCount & 3ull)) return 0u;
    uint32_t n = 0u;
    uint64_t off = 0ull;
    while (off < byteCount) {
        if (n + 5u > maxDwords) return 0u;
        const uint64_t rem = byteCount - off;
        const uint32_t chunk = rem > kMaxChunkBytes ? kMaxChunkBytes : static_cast<uint32_t>(rem);
        const uint64_t addr = dstGpuVa + off;
        out[n++] = kOpConstFill | kFillSizeDword;
        out[n++] = static_cast<uint32_t>(addr & 0xffffffffu);
        out[n++] = static_cast<uint32_t>(addr >> 32);
        out[n++] = fillValue;
        out[n++] = chunk - 1u;
        off += chunk;
    }
    return n;
}

// Emit SDMA 6.0 COPY_LINEAR packet (7 dwords per <= 512 MiB chunk).
inline uint32_t buildCopyLinear(uint32_t *out, uint32_t maxDwords,
                                uint64_t srcGpuVa, uint64_t dstGpuVa, uint64_t byteCount) {
    if (!out || !byteCount) return 0u;
    uint32_t n = 0u;
    uint64_t off = 0ull;
    while (off < byteCount) {
        if (n + 7u > maxDwords) return 0u;
        const uint64_t rem = byteCount - off;
        const uint32_t chunk = rem > kMaxChunkBytes ? kMaxChunkBytes : static_cast<uint32_t>(rem);
        const uint64_t sa = srcGpuVa + off;
        const uint64_t da = dstGpuVa + off;
        out[n++] = kOpCopy | (kSubOpCopyLinear << 8);
        out[n++] = chunk - 1u;
        out[n++] = 0u;
        out[n++] = static_cast<uint32_t>(sa & 0xffffffffu);
        out[n++] = static_cast<uint32_t>(sa >> 32);
        out[n++] = static_cast<uint32_t>(da & 0xffffffffu);
        out[n++] = static_cast<uint32_t>(da >> 32);
        off += chunk;
    }
    return n;
}

// SDMA 6.0 wptr/rptr shadows and doorbells count BYTES (dwords << 2), per sdma_v6_0_ring_{get_rptr,set_wptr}.
inline uint64_t wptrToBytes(uint64_t wptrDwords) { return wptrDwords << 2; }
inline uint64_t rptrFromBytes(uint64_t rptrBytes) { return rptrBytes >> 2; }

// SDMA 6.0 IB packets (6 dwords) must end on an 8-dword boundary (sdma_v6_0_ring_emit_ib).
inline uint32_t ibAlignNops(uint32_t currentWptrDwords) {
    return (2u - (currentWptrDwords & 7u)) & 7u;
}

// Emit SDMA 6.0 INDIRECT_BUFFER packet (6 dwords, carrying user VMID in header bits 19:16).
// Base address must be 32-byte aligned per sdma_v6_0_ring_emit_ib.
inline uint32_t buildIndirectBuffer(uint32_t *out, uint32_t maxDwords,
                                    uint32_t vmid, uint64_t ibGpuVa, uint32_t ibDwords,
                                    uint64_t csaGpuVa = 0ull) {
    if (!out || maxDwords < 6u || !ibGpuVa || (ibGpuVa & 31ull) || !ibDwords || vmid > 15u)
        return 0u;
    out[0] = kOpIndirectBuffer | ((vmid & 0xFu) << 16);
    out[1] = static_cast<uint32_t>(ibGpuVa & 0xffffffe0u);
    out[2] = static_cast<uint32_t>(ibGpuVa >> 32);
    out[3] = ibDwords;
    out[4] = static_cast<uint32_t>(csaGpuVa & 0xffffffffu);
    out[5] = static_cast<uint32_t>(csaGpuVa >> 32);
    return 6u;
}

// Emit SDMA 6.0 FENCE (4 dwords) + optional TRAP (2 dwords).
inline uint32_t buildFence(uint32_t *out, uint32_t maxDwords,
                           uint64_t fenceGpuVa, uint32_t seq, bool emitTrap = true) {
    const uint32_t need = emitTrap ? 6u : 4u;
    if (!out || maxDwords < need || !fenceGpuVa || (fenceGpuVa & 3ull)) return 0u;
    out[0] = kOpFence | kFenceMtypeUc;
    out[1] = static_cast<uint32_t>(fenceGpuVa & 0xffffffffu);
    out[2] = static_cast<uint32_t>(fenceGpuVa >> 32);
    out[3] = seq;
    if (emitTrap) {
        out[4] = kOpTrap;
        out[5] = 0u; // int_context
    }
    return need;
}

// GFX11 DMA_DATA: immediate source, L2 memory destination. In the command
// word bit 27 is DAS (register address space), not write confirmation.
// Keep DAS and DIS_WC clear; synchronize the last chunk before the fence.
constexpr uint32_t kPkt3DmaData = 0x50u;
constexpr uint32_t kCpDmaMaxChunk = 32u * 1024u * 1024u; // 32 MiB aligned chunks

inline uint32_t buildCpDmaFill(uint32_t *out, uint32_t maxDwords,
                               uint64_t dstGpuVa, uint32_t fillValue, uint64_t byteCount) {
    if (!out || !byteCount || (dstGpuVa & 3ull) || (byteCount & 3ull)) return 0u;
    uint32_t n = 0u;
    uint64_t off = 0ull;
    while (off < byteCount) {
        if (n + 7u > maxDwords) return 0u;
        const uint64_t rem = byteCount - off;
        const uint32_t chunk = rem > kCpDmaMaxChunk ? kCpDmaMaxChunk : static_cast<uint32_t>(rem);
        const uint64_t addr = dstGpuVa + off;
        const bool last = (off + chunk == byteCount);
        // PACKET3(0x50, 5): type 3 (3<<30), count 5 (5<<16), opcode 0x50 (0x50<<8)
        out[n++] = (3u << 30) | (5u << 16) | (kPkt3DmaData << 8);
        out[n++] = (last ? (1u << 31) : 0u) | (2u << 29) | (3u << 20);
        out[n++] = fillValue;
        out[n++] = 0u;
        out[n++] = static_cast<uint32_t>(addr & 0xffffffffu);
        out[n++] = static_cast<uint32_t>(addr >> 32);
        out[n++] = chunk;
        off += chunk;
    }
    return n;
}

}} // namespace rn_navi33::sdma
#endif
