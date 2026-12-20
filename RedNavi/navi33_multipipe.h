// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Navi 33 DCN 3.2.1 multi-pipe / multi-monitor topology planner (up to 4 pipes).
// Maps live DCN pipes (OTG0..3 / HUBP0..3 / DIG0..4) to scanout VRAM partitions
// and macOS IOFramebuffer / AppleGraphicsDeviceControl RNGpuCaps records.
#ifndef REDNAVI_NAVI33_MULTIPIPE_H
#define REDNAVI_NAVI33_MULTIPIPE_H

#include <stdint.h>
#include <string.h>

namespace rn_navi33 {
namespace multipipe {

constexpr uint32_t kMaxPipes = 4u;
constexpr uint32_t kMaxDigs = 5u;
constexpr uint64_t kScanoutWindowBytes = 0x0A200000ull; // [0, kRNCursorVramOff)
constexpr uint64_t kSlotAlignBytes = 0x00100000ull;     // 1 MiB scanout slot alignment

struct PipeDescriptor {
    bool active {false};
    uint8_t pipeIndex {0};        // DCN OTG/HUBP/MPCC index (0..3)
    uint8_t dig {0};              // DIG link encoder (0..4)
    uint8_t fe {0};               // DIG stream encoder (0..4)
    uint8_t hpdSel {0};           // HPD pin (0..4)
    uint8_t digMode {0};          // 0=DP, 2=DVI, 3=HDMI
    uint32_t width {0};
    uint32_t height {0};
    uint32_t pitchBytes {0};
    uint32_t refreshHz {60};
    uint64_t scanoutVramOffset {0};
    uint64_t scanoutSlotBytes {0};
};

struct Topology {
    uint32_t activeCount {0};
    PipeDescriptor pipes[kMaxPipes] {};
};

// Decode which OTG pipe (0..3) a DIG stream encoder (FE_CNTL) selects.
// Returns -1 if the register is unreadable or selects an invalid pipe.
inline int otgPipeForFeCntl(uint32_t feCntl) {
    if (feCntl == 0xffffffffu) return -1;
    const uint32_t src = feCntl & 0x7u;
    return src < kMaxPipes ? static_cast<int>(src) : -1;
}

// Partition the CPU-visible scanout window [baseOffset, limitOffset) into
// `pipeCount` aligned per-pipe scanout slots (each holding up to 3 surfaces if
// room permits, or at least one full surface). Returns bytes per pipe slot.
inline uint64_t partitionScanoutWindow(uint64_t baseOffset, uint64_t limitOffset,
                                       uint32_t pipeCount, uint64_t outOffsets[kMaxPipes]) {
    if (!pipeCount || pipeCount > kMaxPipes || baseOffset >= limitOffset || !outOffsets) return 0ull;
    const uint64_t alignedBase = (baseOffset + kSlotAlignBytes - 1ull) & ~(kSlotAlignBytes - 1ull);
    if (alignedBase >= limitOffset) return 0ull;
    const uint64_t avail = limitOffset - alignedBase;
    const uint64_t perPipe = (avail / pipeCount) & ~(kSlotAlignBytes - 1ull);
    if (perPipe < kSlotAlignBytes) return 0ull;
    for (uint32_t i = 0u; i < pipeCount; i++)
        outOffsets[i] = alignedBase + static_cast<uint64_t>(i) * perPipe;
    return perPipe;
}

// Build the AppleGraphicsDeviceControl RNGpuCaps multi-head fields from
// `fbCount` attached IOFramebuffer pointers (`1..kMaxPipes`).
struct AgdcCapsFields {
    uint64_t portMask {0};
    uint32_t count[4] {};
    uint32_t maxFramebuffers {0};
    uint64_t framebuffers[kMaxPipes] {};
};

inline AgdcCapsFields buildAgdcCaps(const uint64_t *fbPtrs, uint32_t fbCount) {
    AgdcCapsFields c {};
    const uint32_t n = fbCount > kMaxPipes ? kMaxPipes : fbCount;
    for (uint32_t i = 0u; i < n; i++) {
        if (!fbPtrs || !fbPtrs[i]) continue;
        c.portMask |= (1ull << (1u + i)); // Head i maps to port bit (1 + i)
        c.framebuffers[c.maxFramebuffers++] = fbPtrs[i];
    }
    if (c.maxFramebuffers == 0u) return c;
    c.count[0] = c.count[1] = c.count[2] = c.count[3] = c.maxFramebuffers;
    return c;
}

// Per-head configuration published on secondary display head nubs when
// multi-pipe mode (rednavi_navi33_multipipe=1) is enabled.
struct HeadConfig {
    bool valid {false};
    uint8_t pipeIndex {0};
    uint8_t dig {0};
    uint8_t fe {0};
    uint8_t hpdSel {0};
    uint8_t digMode {0};
    uint32_t width {0};
    uint32_t height {0};
    uint32_t pitchBytes {0};
    uint32_t refreshHz {60};
    uint64_t scanoutPhys {0};
    uint64_t scanoutSlotBytes {0};
};

// Resolve a requested pipe index (0..3) to an active pipe descriptor in `topo`,
// or nullptr if out of range / inactive.
inline const PipeDescriptor *resolvePipe(const Topology &topo, uint32_t pipeIndex) {
    if (pipeIndex >= kMaxPipes) return nullptr;
    if (!topo.pipes[pipeIndex].active) return nullptr;
    return &topo.pipes[pipeIndex];
}

// Build a HeadConfig for secondary display pipe `pipeIndex` (1..3) given BAR0 base.
inline HeadConfig buildSecondaryHeadConfig(const Topology &topo, uint32_t pipeIndex,
                                           uint64_t bar0Phys, uint32_t fallbackWidth,
                                           uint32_t fallbackHeight, uint32_t fallbackPitchBytes,
                                           uint32_t fallbackRefreshHz) {
    HeadConfig hc {};
    if (pipeIndex == 0u || pipeIndex >= kMaxPipes || !bar0Phys) return hc;
    const PipeDescriptor *pd = resolvePipe(topo, pipeIndex);
    if (!pd || pd->scanoutSlotBytes < kSlotAlignBytes) return hc;
    hc.valid = true;
    hc.pipeIndex = pd->pipeIndex;
    hc.dig = pd->dig;
    hc.fe = pd->fe;
    hc.hpdSel = pd->hpdSel;
    hc.digMode = pd->digMode;
    hc.width = pd->width ? pd->width : fallbackWidth;
    hc.height = pd->height ? pd->height : fallbackHeight;
    hc.pitchBytes = pd->pitchBytes ? pd->pitchBytes : fallbackPitchBytes;
    hc.refreshHz = (pd->width && pd->refreshHz) ? pd->refreshHz : (fallbackRefreshHz ? fallbackRefreshHz : 60u);
    hc.scanoutPhys = bar0Phys + pd->scanoutVramOffset;
    hc.scanoutSlotBytes = pd->scanoutSlotBytes;
    return hc;
}

} // namespace multipipe
} // namespace rn_navi33

#endif
