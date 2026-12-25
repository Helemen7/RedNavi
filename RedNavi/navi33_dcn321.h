#ifndef REDNAVI_NAVI33_DCN321_H
#define REDNAVI_NAVI33_DCN321_H
// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// DCN 3.2.1 (Navi 33): host-portable, read-only inventory of a lit display pipe, and a flip preflight that only plans.
// Offsets are from Linux dcn_3_2_1_offset.h (DCN segment BASE_IDX 2, MIT) and were cross-checked against the
// Cobalt64 DCN321 offsets and host tests (MIT; Cobalt64 is darrenintr's own RX 7600 work).
// No MMIO write callback exists: Reader only reads.
// Reading a power-gated DCN register can still hang hardware: the caller MUST independently identify a live,
// clocked pipe before invoking snapshot (Device::livePipeKnown and Device::safeReadConfirmed).
// The board is not checked here: the caller selects this header from the ASIC row, and the DCN version from the IP
// discovery table is the only identity this code looks at.
#include <stdint.h>

namespace rn_navi33 { namespace dcn321 {

constexpr unsigned kPipes = 4u;
constexpr uint32_t kDcnVersion = (3u << 16u) | (2u << 8u) | 1u;
constexpr bool kHardwareWritesEnabled = false;
constexpr uint32_t kFrameMask = 0x00ffffffu;

// Exact per-pipe dword offsets (no guessed common stride).
constexpr uint32_t kOtgControl[4] = {0x1b41u,0x1bc1u,0x1c41u,0x1cc1u};
constexpr uint32_t kOtgClock[4] = {0x1b85u,0x1c05u,0x1c85u,0x1d05u};
constexpr uint32_t kOtgLock[4] = {0x1b8au,0x1c0au,0x1c8au,0x1d0au};
constexpr uint32_t kOtgFrame[4] = {0x1b4cu,0x1bccu,0x1c4cu,0x1cccu};
// The timing of the pipe: what the display engine is told to scan out, in the layout of the
// register of the timing generator. The offsets are the same in dcn_3_0_0_offset.h and dcn_3_2_1_offset.h
// (regOTG0_OTG_H_TOTAL 0x1b2a, V_TOTAL 0x1b2f, H_BLANK_START_END 0x1b2b, V_BLANK_START_END 0x1b36,
// H_SYNC_A 0x1b2c, V_SYNC_A 0x1b37), checked against both headers.
constexpr uint32_t kOtgHTotal[4] = {0x1b2au,0x1baau,0x1c2au,0x1caau};
constexpr uint32_t kOtgHBlankStartEnd[4] = {0x1b2bu,0x1babu,0x1c2bu,0x1cabu};
constexpr uint32_t kOtgHSyncA[4] = {0x1b2cu,0x1bacu,0x1c2cu,0x1cacu};
constexpr uint32_t kOtgVTotal[4] = {0x1b2fu,0x1bafu,0x1c2fu,0x1cafu};
constexpr uint32_t kOtgVBlankStartEnd[4] = {0x1b36u,0x1bb6u,0x1c36u,0x1cb6u};
constexpr uint32_t kOtgVSyncA[4] = {0x1b37u,0x1bb7u,0x1c37u,0x1cb7u};
constexpr uint32_t kOtgHSyncCntl[4] = {0x1b2du,0x1badu,0x1c2du,0x1cadu};
constexpr uint32_t kOtgVSyncCntl[4] = {0x1b38u,0x1bb8u,0x1c38u,0x1cb8u};
constexpr uint32_t kHubpSurface[4] = {0x05e5u,0x06c1u,0x079du,0x0879u};
constexpr uint32_t kHubpTiling[4] = {0x05e7u,0x06c3u,0x079fu,0x087bu};
constexpr uint32_t kHubpViewport[4] = {0x05eau,0x06c6u,0x07a2u,0x087eu};
constexpr uint32_t kHubpreqPitch[4] = {0x0607u,0x06e3u,0x07bfu,0x089bu};
constexpr uint32_t kHubpreqControl[4] = {0x061au,0x06f6u,0x07d2u,0x08aeu};
constexpr uint32_t kHubpreqFlip[4] = {0x061bu,0x06f7u,0x07d3u,0x08afu};
constexpr uint32_t kHubpreqHigh[4] = {0x060bu,0x06e7u,0x07c3u,0x089fu};
constexpr uint32_t kHubpreqLow[4] = {0x060au,0x06e6u,0x07c2u,0x089eu};
// The registers that say which surface the hardware reads the picture from: the address of the
// surface, the address the hardware has in use, and the address of the metadata of the surface.
constexpr uint32_t kHubpreqEarliest[4] = {0x0624u,0x0700u,0x07dcu,0x08b8u};
constexpr uint32_t kHubpreqEarliestHigh[4] = {0x0625u,0x0701u,0x07ddu,0x08b9u};
constexpr uint32_t kHubpreqInuse[4] = {0x0620u,0x06fcu,0x07d8u,0x08b4u};
constexpr uint32_t kHubpreqInuseHigh[4] = {0x0621u,0x06fdu,0x07d9u,0x08b5u};
constexpr uint32_t kHubpreqMeta[4] = {0x0612u,0x06eeu,0x07cau,0x08a6u};
constexpr uint32_t kHubpreqMetaHigh[4] = {0x0613u,0x06efu,0x07cbu,0x08a7u};
constexpr uint32_t kHubpreqFlip2[4] = {0x061cu,0x06f8u,0x07d4u,0x08b0u};

enum class Error : uint8_t {
    Ok, UnsupportedDcn, NotKnownLive, BadAddress, OutOfBAR,
    ReadFailure, NotReady, NoOwnership, UnsupportedLayout, OutOfVram,
    InconsistentTiming
};
struct Device {
    uint32_t dcnVersion = 0;
    uint64_t segment2Dwords = 0, barDwords = 0;
    bool livePipeKnown = false, safeReadConfirmed = false;
};
struct Reader {
    void *context = nullptr;
    bool (*read32)(void *, uint64_t barByteOffset, uint32_t *) = nullptr;
};
struct Snapshot {
    unsigned pipe = 0;
    uint32_t frame = 0, pitchPixels = 0, pixelFormat = 0, swizzle = 0;
    uint32_t viewportWidth = 0, viewportHeight = 0;
    uint64_t surfaceMcAddress = 0;
    // The surface the hardware has in use, the address of its metadata and the second flip control
    // register of the pipe.
    uint64_t earliestMcAddress = 0;
    uint64_t inuseMcAddress = 0;
    uint64_t metaMcAddress = 0;
    uint32_t flipControl2 = 0;
    bool tripleBuffer = false;
    bool otgEnabled = false, clockOn = false, updateLocked = false,
         flipPending = false, dccEnabled = false, tmzEnabled = false,
         rotated = false;
    // The timing of the pipe, worked out from the timing generator of the pipe. The register of
    // the total holds the total one less than the real one (amdgpu reads the largest total it can program as
    // OTG_H_TOTAL + 1). The line of the timing generator does not begin with the picture: it begins with the sync pulse,
    // then comes the back porch, then the picture and then the front porch. The low half of the blanking is the first
    // pixel of the front porch and the high half is the first pixel of the picture; the sync runs from its start up to
    // its end, the end being the first pixel after it.
    uint32_t hTotal = 0, vTotal = 0;
    uint32_t hActive = 0, vActive = 0;
    uint32_t hFrontPorch = 0, hSyncWidth = 0, hBackPorch = 0;
    uint32_t vFrontPorch = 0, vSyncWidth = 0, vBackPorch = 0;
    uint32_t hSyncStart = 0, hSyncEnd = 0, vSyncStart = 0, vSyncEnd = 0;
    bool hSyncPositive = false, vSyncPositive = false;
    // Whether the porch, the sync and the picture fill the line exactly, which is the check that the decode is right.
    bool timingAgrees = false;
    // The registers as they stand, for the record.
    uint32_t hTotalReg = 0, hBlankReg = 0, hSyncReg = 0, vTotalReg = 0, vBlankReg = 0, vSyncReg = 0;
};

// OTG0_STATUS_POSITION contains the vertical count in bits 14:0 and
// the horizontal count in bits 30:16 (dcn_3_2_1_sh_mask.h).
constexpr uint32_t kOtg0Position = 0x1b4au;
constexpr uint64_t vblankDelayNs(uint32_t position, uint32_t hTotal, uint32_t vTotal,
                                 uint32_t vBlankStart, uint64_t periodNs) {
    const uint32_t v = position & 0x7fffu, h = (position >> 16) & 0x7fffu;
    if (h >= hTotal || v >= vTotal || vBlankStart >= vTotal || !periodNs || periodNs > 100000000ull)
        return 0;
    const uint64_t framePixels = uint64_t(hTotal) * vTotal;
    const uint64_t current = uint64_t(hTotal) * v + h;
    // Deliver two lines after the blank begins to allow the update to latch.
    const uint64_t edge = uint64_t(hTotal) * ((vBlankStart + 2) % vTotal);
    const uint64_t remaining = edge > current ? edge - current : framePixels - current + edge;
    return (remaining * periodNs + framePixels - 1) / framePixels;
}

constexpr bool frameAdvanced(uint32_t earlier, uint32_t later) {
    return ((later - earlier) & kFrameMask) != 0u;
}

inline Error offset(const Device &d, unsigned pipe, const uint32_t *regs,
                    uint64_t &byteOffset) {
    if (d.dcnVersion != kDcnVersion)
        return Error::UnsupportedDcn;
    if (pipe >= kPipes || !d.segment2Dwords || !d.barDwords)
        return Error::BadAddress;
    if (d.segment2Dwords > d.barDwords ||
        regs[pipe] >= d.barDwords - d.segment2Dwords)
        return Error::OutOfBAR;
    byteOffset = (d.segment2Dwords + regs[pipe]) * 4ull;
    return Error::Ok;
}

// The frame counter of the pipe, read alone. A loop that waits for the next frame reads
// this and nothing else: the whole snapshot is too slow to sit in.
inline Error readFrameCounter(const Device &d, const Reader &reader,
                               unsigned pipe, uint32_t *frame) {
    if (d.dcnVersion != kDcnVersion)
        return Error::UnsupportedDcn;
    if (!d.safeReadConfirmed || !d.livePipeKnown)
        return Error::NotKnownLive;
    if (!reader.read32) return Error::ReadFailure;
    if (pipe >= kPipes) return Error::BadAddress;
    uint64_t at = 0;
    const Error e = offset(d, pipe, kOtgFrame, at);
    if (e != Error::Ok) return e;
    if (!reader.read32(reader.context, at, frame)) return Error::ReadFailure;
    *frame &= kFrameMask;
    return Error::Ok;
}

inline Error snapshot(const Device &d, const Reader &reader,
                      unsigned pipe, Snapshot &out) {
    if (d.dcnVersion != kDcnVersion)
        return Error::UnsupportedDcn;
    if (!d.safeReadConfirmed || !d.livePipeKnown)
        return Error::NotKnownLive;
    if (!reader.read32) return Error::ReadFailure;
    if (pipe >= kPipes) return Error::BadAddress;
    Snapshot s{}; s.pipe = pipe;
    uint32_t ctl=0, clock=0, lock=0, flip=0, surface=0, tiling=0,
             viewport=0, pitch=0, extra=0, lo=0, hi=0;
    uint32_t earliest=0, earliestHi=0, inuse=0, inuseHi=0, meta=0, metaHi=0, flip2=0;
    uint32_t hTotal=0, hBlank=0, hSync=0, vTotal=0, vBlank=0, vSync=0, hSyncCntl=0, vSyncCntl=0;
    // Explicitly read *only* the small set for an independently verified
    // live pipe. No broad DCN scan or automatic retries.
    struct ReadOne { const uint32_t *regs; uint32_t *value; };
    ReadOne regs[] = {
        {kOtgControl, &ctl}, {kOtgClock, &clock}, {kOtgLock, &lock},
        {kOtgFrame, &s.frame}, {kHubpSurface, &surface},
        {kHubpTiling, &tiling}, {kHubpViewport, &viewport},
        {kHubpreqPitch, &pitch}, {kHubpreqControl, &extra},
        {kHubpreqFlip, &flip}, {kHubpreqHigh, &hi},
        {kHubpreqLow, &lo}, {kHubpreqEarliest, &earliest},
        {kHubpreqEarliestHigh, &earliestHi}, {kHubpreqInuse, &inuse},
        {kHubpreqInuseHigh, &inuseHi}, {kHubpreqMeta, &meta},
        {kHubpreqMetaHigh, &metaHi}, {kHubpreqFlip2, &flip2},
        {kOtgHTotal, &hTotal}, {kOtgHBlankStartEnd, &hBlank},
        {kOtgHSyncA, &hSync}, {kOtgVTotal, &vTotal},
        {kOtgVBlankStartEnd, &vBlank}, {kOtgVSyncA, &vSync},
        {kOtgHSyncCntl, &hSyncCntl}, {kOtgVSyncCntl, &vSyncCntl}
    };
    for (const ReadOne &r : regs) {
        uint64_t at=0;
        const Error e = offset(d, pipe, r.regs, at);
        if (e != Error::Ok) return e;
        if (!reader.read32(reader.context, at, r.value)) return Error::ReadFailure;
    }
    s.frame &= kFrameMask;
    s.otgEnabled = (ctl & 1u) != 0u;
    s.clockOn = (clock & 0x100u) != 0u;
    s.updateLocked = (lock & 0x101u) != 0u;
    s.flipPending = (flip & 0x101u) != 0u;
    s.pixelFormat = surface & 0x7fu;
    s.rotated = (surface & 0x700u) != 0u;
    s.swizzle = tiling & 0x1fu;
    s.viewportWidth = viewport & 0x3fffu;
    s.viewportHeight = (viewport >> 16u) & 0x3fffu;
    s.pitchPixels = (pitch & 0x3fffu) + 1u;
    s.dccEnabled = (extra & 2u) != 0u;
    s.tmzEnabled = (extra & 1u) != 0u;
    s.surfaceMcAddress = (uint64_t(hi & 0xffffu) << 32u) | lo;
    s.earliestMcAddress = (uint64_t(earliestHi & 0xffffu) << 32u) | earliest;
    s.inuseMcAddress = (uint64_t(inuseHi & 0xffffu) << 32u) | inuse;
    s.metaMcAddress = (uint64_t(metaHi & 0xffffu) << 32u) | meta;
    s.flipControl2 = flip2;
    s.tripleBuffer = (flip2 & (1u << 10)) != 0u;
    // The timing of the pipe, worked out from the registers of the timing generator. The total of a line and of a frame
    // is one more than the register holds. The line of the timing generator begins with the sync pulse, then comes the
    // back porch, then the picture and then the front porch: the low half of the blanking is the first pixel of the
    // front porch and the high half is the first pixel of the picture. The sync carries its start in the low half and
    // the first pixel after it in the high half. The polarity bit of the control register is zero when the sync is
    // positive, which is how amdgpu programs it.
    s.hTotalReg = hTotal & 0x7fffu;
    s.vTotalReg = vTotal & 0x7fffu;
    s.hTotal = s.hTotalReg + 1u;
    s.vTotal = s.vTotalReg + 1u;
    s.hBlankReg = hBlank; s.hSyncReg = hSync; s.vBlankReg = vBlank; s.vSyncReg = vSync;
    const uint32_t hFrontStart = hBlank & 0x7fffu;            // the first pixel of the front porch
    const uint32_t hPictureStart = (hBlank >> 16) & 0x7fffu;  // the first pixel of the picture
    const uint32_t hSyncStart = hSync & 0x7fffu;
    const uint32_t hSyncEnd = (hSync >> 16) & 0x7fffu;
    const uint32_t vFrontStart = vBlank & 0x7fffu;
    const uint32_t vPictureStart = (vBlank >> 16) & 0x7fffu;
    const uint32_t vSyncStart = vSync & 0x7fffu;
    const uint32_t vSyncEnd = (vSync >> 16) & 0x7fffu;
    s.hSyncWidth = hSyncEnd > hSyncStart ? hSyncEnd - hSyncStart : 0u;
    s.hBackPorch = hPictureStart > hSyncEnd ? hPictureStart - hSyncEnd : 0u;
    s.hActive = hFrontStart > hPictureStart ? hFrontStart - hPictureStart : 0u;
    s.hFrontPorch = s.hTotal > hFrontStart ? s.hTotal - hFrontStart : 0u;
    s.hSyncStart = hSyncStart; s.hSyncEnd = hSyncEnd;
    s.vSyncWidth = vSyncEnd > vSyncStart ? vSyncEnd - vSyncStart : 0u;
    s.vBackPorch = vPictureStart > vSyncEnd ? vPictureStart - vSyncEnd : 0u;
    s.vActive = vFrontStart > vPictureStart ? vFrontStart - vPictureStart : 0u;
    s.vFrontPorch = s.vTotal > vFrontStart ? s.vTotal - vFrontStart : 0u;
    s.vSyncStart = vSyncStart; s.vSyncEnd = vSyncEnd;
    s.hSyncPositive = (hSyncCntl & 1u) == 0u;
    s.vSyncPositive = (vSyncCntl & 1u) == 0u;
    // The front porch, the picture, the back porch and the sync have to fill the line exactly. That is the check that the
    // decode is the right one, and the card has to pass it.
    s.timingAgrees = (s.hFrontPorch + s.hActive + s.hBackPorch + s.hSyncWidth == s.hTotal) &&
                      (s.vFrontPorch + s.vActive + s.vBackPorch + s.vSyncWidth == s.vTotal);
    out=s;
    return Error::Ok;
}

struct Surface {
    uint64_t mcAddress = 0;            // GPU-visible MC address
    uint64_t ownedVramBegin = 0, ownedVramEnd = 0;
    uint32_t pitchPixels = 0, height = 0;
    bool independentlyPinned = false; // caller-provided; not a hardware proof
};
struct PlannedWrite {
    uint64_t barByteOffset = 0;
    uint32_t value = 0;
};
struct FlipPlan {
    Error error = Error::NotReady;
    PlannedWrite high{}, low{};
    bool wouldRequireHardwareWrite = false; // never authorizes a write
};

inline FlipPlan planFlip(const Device &d, unsigned pipe,
                        const Snapshot &s, const Surface &surface) {
    FlipPlan plan{};
    if (d.dcnVersion != kDcnVersion)
        { plan.error = Error::UnsupportedDcn; return plan; }
    if (pipe >= kPipes || pipe != s.pipe)
        { plan.error = Error::BadAddress; return plan; }
    if (!s.otgEnabled || !s.clockOn || s.updateLocked || s.flipPending)
        { plan.error = Error::NotReady; return plan; }
    // Linux's hubp2_is_flip_pending (dcn20_hubp.c) also counts a flip as pending while SURFACE_EARLIEST_INUSE has not
    // caught up with the address that was programmed (the primary surface address). The registers hold 16 bits of high
    // address, so only 48 bits are compared.
    constexpr uint64_t kSurfaceAddressMask = 0x0000ffffffffffffull;
    if ((s.earliestMcAddress & kSurfaceAddressMask) != (s.surfaceMcAddress & kSurfaceAddressMask))
        { plan.error = Error::NotReady; return plan; }
    // A snapshot that fails its own timing self-check never produces a write plan.
    if (!s.timingAgrees)
        { plan.error = Error::InconsistentTiming; return plan; }
    if ((s.pixelFormat != 8u && s.pixelFormat != 10u) || s.swizzle || s.rotated ||
        s.dccEnabled || s.tmzEnabled || !s.viewportWidth ||
        !s.viewportHeight || s.viewportWidth > s.pitchPixels)
        { plan.error = Error::UnsupportedLayout; return plan; }
    if (!surface.independentlyPinned)
        { plan.error = Error::NoOwnership; return plan; }
    if (!surface.mcAddress || (surface.mcAddress & 255ull) ||
        !surface.pitchPixels || surface.pitchPixels > 16384u ||
        surface.pitchPixels != s.pitchPixels ||
        surface.height < s.viewportHeight || surface.height > 16383u)
        { plan.error = Error::BadAddress; return plan; }
    const uint64_t length = uint64_t(surface.pitchPixels) * surface.height * 4ull;
    if (!surface.ownedVramBegin || surface.ownedVramBegin >= surface.ownedVramEnd ||
        surface.mcAddress < surface.ownedVramBegin ||
        surface.mcAddress >= surface.ownedVramEnd ||
        length > surface.ownedVramEnd - surface.mcAddress)
        { plan.error = Error::OutOfVram; return plan; }
    uint64_t high=0, low=0;
    Error e=offset(d,pipe,kHubpreqHigh,high);
    if (e != Error::Ok) { plan.error=e; return plan; }
    e=offset(d,pipe,kHubpreqLow,low);
    if (e != Error::Ok) { plan.error=e; return plan; }
    // High-before-low latch as on DCN3.2.1; caller MUST NOT execute this
    // on an active/sole display GPU without independent reset/recovery.
    plan.high = {high, uint32_t(surface.mcAddress >> 32u)};
    plan.low = {low, uint32_t(surface.mcAddress)};
    plan.wouldRequireHardwareWrite = true;
    plan.error=Error::Ok;
    return plan;
}
}} // namespace rn_navi33::dcn321
#endif
