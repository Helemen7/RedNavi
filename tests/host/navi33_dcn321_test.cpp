// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Host-only DCN 3.2.1 tests: a fake register window, no GPU is touched. The fixture is the Navi 33 (RX 7600) layout,
// the DMU base 0x34c0 dwords is from its IP discovery capture (docs/logs/navi33/rx7600-gigabyte/ip_discovery.txt).
#include "navi33_dcn321.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace dc = rn_navi33::dcn321;

struct FakeBar {
    std::vector<uint32_t> words;
    unsigned reads = 0;
    unsigned failAtRead = 0;
    FakeBar() : words(0x40000u, 0u) {}
};
static bool fakeRead(void *context, uint64_t byteOffset, uint32_t *value) {
    auto &f=*static_cast<FakeBar *>(context);
    ++f.reads;
    if (f.failAtRead && f.failAtRead == f.reads) return false;
    if (!value || (byteOffset & 3ull) ||
        byteOffset / 4u >= f.words.size()) return false;
    *value = f.words[static_cast<size_t>(byteOffset / 4u)];
    return true;
}
static void assign(FakeBar &bar, const dc::Device &d, const uint32_t *r,
                   unsigned pipe, uint32_t value) {
    const uint64_t i=d.segment2Dwords+r[pipe];
    assert(i < bar.words.size());
    bar.words[static_cast<size_t>(i)]=value;
}
static void dcnTests() {
    static_assert(!dc::kHardwareWritesEnabled, "P2 DCN cannot write hardware");
    assert(dc::frameAdvanced(0x00fffffeu, 0x00000002u));
    assert(!dc::frameAdvanced(400u, 400u));
    assert(dc::vblankDelayNs((50u << 16) | 19u, 100, 20, 18, 20000000) == 500000);
    assert(dc::vblankDelayNs(0, 100, 20, 18, 20000000) == 20000000);
    assert(dc::vblankDelayNs(20u, 100, 20, 18, 20000000) == 0);
    assert(dc::vblankDelayNs(100u << 16, 100, 20, 18, 20000000) == 0);
    FakeBar bar{};
    dc::Device d{};
    d.dcnVersion = dc::kDcnVersion;
    d.segment2Dwords = 0x34c0u; // from RX7600 IP Discovery capture
    d.barDwords = bar.words.size();
    d.livePipeKnown = true;
    d.safeReadConfirmed = true; // simulated fixture only
    dc::Snapshot output{};
    auto rd=dc::Reader{&bar,&fakeRead};
    const unsigned pipe=2u; // check non-constant per-pipe register offsets
    const uint64_t mc = 0x8000020000ull;
    assign(bar,d,dc::kOtgControl,pipe,1u);
    assign(bar,d,dc::kOtgClock,pipe,0x100u);
    assign(bar,d,dc::kOtgLock,pipe,0u);
    assign(bar,d,dc::kOtgFrame,pipe,0x00fffffdu);
    assign(bar,d,dc::kHubpSurface,pipe,8u);
    assign(bar,d,dc::kHubpTiling,pipe,0u);
    assign(bar,d,dc::kHubpViewport,pipe,(1080u << 16u) | 1920u);
    assign(bar,d,dc::kHubpreqPitch,pipe,1919u);
    assign(bar,d,dc::kHubpreqControl,pipe,0u);
    assign(bar,d,dc::kHubpreqFlip,pipe,0u);
    assign(bar,d,dc::kHubpreqHigh,pipe,static_cast<uint32_t>(mc >> 32u));
    assign(bar,d,dc::kHubpreqLow,pipe,static_cast<uint32_t>(mc));
    // The hardware has caught up with the programmed address: the earliest surface in use is the programmed one.
    assign(bar,d,dc::kHubpreqEarliest,pipe,static_cast<uint32_t>(mc));
    assign(bar,d,dc::kHubpreqEarliestHigh,pipe,static_cast<uint32_t>(mc >> 32u));
    // The timing of the pipe: the totals, the blanking and the sync, as the timing generator of this card holds them for 1920x1080 at 60 hertz. The totals are one less than the real one,
    // the line begins with the sync, then the back porch, then the picture and then the front porch.
    assign(bar,d,dc::kOtgHTotal,pipe,2199u);
    assign(bar,d,dc::kOtgHBlankStartEnd,pipe,(192u << 16u) | 2112u);
    assign(bar,d,dc::kOtgHSyncA,pipe,(44u << 16u) | 0u);
    assign(bar,d,dc::kOtgVTotal,pipe,1124u);
    assign(bar,d,dc::kOtgVBlankStartEnd,pipe,(41u << 16u) | 1121u);
    assign(bar,d,dc::kOtgVSyncA,pipe,(5u << 16u) | 0u);
    assign(bar,d,dc::kOtgHSyncCntl,pipe,0u);   // zero means the sync is positive
    assign(bar,d,dc::kOtgVSyncCntl,pipe,0u);
    assert(dc::snapshot(d,rd,pipe,output) == dc::Error::Ok);
    assert(bar.reads == 27u && output.pipe == pipe);
    assert(output.otgEnabled && output.clockOn && !output.flipPending);
    assert(output.frame == 0x00fffffdu);
    assert(output.pixelFormat == 8u && !output.swizzle);
    assert(output.pitchPixels == 1920u);
    assert(output.viewportWidth == 1920u && output.viewportHeight == 1080u);
    assert(output.surfaceMcAddress == mc);
    assert(output.earliestMcAddress == mc);
    assert(output.hTotal == 2200u && output.vTotal == 1125u);
    assert(output.hActive == 1920u && output.vActive == 1080u);
    assert(output.hFrontPorch == 88u && output.hSyncWidth == 44u && output.hBackPorch == 148u);
    assert(output.vFrontPorch == 4u && output.vSyncWidth == 5u && output.vBackPorch == 36u);
    assert(output.hSyncStart == 0u && output.hSyncEnd == 44u);
    assert(output.vSyncStart == 0u && output.vSyncEnd == 5u);
    assert(output.hSyncPositive && output.vSyncPositive);
    // The front porch, the picture, the back porch and the sync have to fill the line exactly: that is the check that the decode is the right one.
    assert(output.timingAgrees);
    assert(output.hFrontPorch + output.hActive + output.hBackPorch + output.hSyncWidth == output.hTotal);
    assert(output.vFrontPorch + output.vActive + output.vBackPorch + output.vSyncWidth == output.vTotal);
    // The frame counter alone, for the loop that waits for the next frame.
    uint32_t frame = 0;
    const unsigned readsBefore = bar.reads;
    assert(dc::readFrameCounter(d,rd,pipe,&frame) == dc::Error::Ok);
    assert(bar.reads == readsBefore + 1u && frame == 0x00fffffdu);
    // Upper 16 bits [31:16] of DCN *_HIGH registers are not address bits and must be masked in snapshot().
    assign(bar, d, dc::kHubpreqHigh, pipe, static_cast<uint32_t>(mc >> 32u) | 0xdead0000u);
    assign(bar, d, dc::kHubpreqEarliestHigh, pipe, static_cast<uint32_t>(mc >> 32u) | 0xbeef0000u);
    {
        dc::Snapshot masked{};
        assert(dc::snapshot(d,rd,pipe,masked) == dc::Error::Ok);
        assert(masked.surfaceMcAddress == mc && masked.earliestMcAddress == mc);
    }
    assign(bar, d, dc::kHubpreqHigh, pipe, static_cast<uint32_t>(mc >> 32u));
    assign(bar, d, dc::kHubpreqEarliestHigh, pipe, static_cast<uint32_t>(mc >> 32u));
    dc::Surface s{};
    s.mcAddress=mc+0x100000ull;
    s.ownedVramBegin=0x8000000000ull;
    s.ownedVramEnd=0x8001000000ull;
    s.pitchPixels=1920u;
    s.height=1080u;
    s.independentlyPinned=true; // simulated data, not hardware ownership
    auto flip=dc::planFlip(d,pipe,output,s);
    assert(flip.error == dc::Error::Ok && flip.wouldRequireHardwareWrite);
    assert(flip.high.barByteOffset == 4ull * (d.segment2Dwords+dc::kHubpreqHigh[pipe]));
    assert(flip.low.barByteOffset == 4ull * (d.segment2Dwords+dc::kHubpreqLow[pipe]));
    assert(flip.high.value == uint32_t(s.mcAddress >> 32u));
    assert(flip.low.value == uint32_t(s.mcAddress));
    s.independentlyPinned=false;
    assert(dc::planFlip(d,pipe,output,s).error == dc::Error::NoOwnership);
    s.independentlyPinned=true; s.mcAddress++;
    assert(dc::planFlip(d,pipe,output,s).error == dc::Error::BadAddress);
    s.mcAddress=mc+0x100000ull; s.ownedVramEnd=s.mcAddress+4096u;
    assert(dc::planFlip(d,pipe,output,s).error == dc::Error::OutOfVram);
    s.ownedVramEnd=0x8001000000ull;
    auto changed=output; changed.dccEnabled=true;
    assert(dc::planFlip(d,pipe,changed,s).error == dc::Error::UnsupportedLayout);
    changed=output; changed.flipPending=true;
    assert(dc::planFlip(d,pipe,changed,s).error == dc::Error::NotReady);
    // The earliest surface in use lags the programmed address: Linux treats that as a flip in flight (hubp2_is_flip_pending).
    changed=output; changed.earliestMcAddress=mc-0x100000ull;
    assert(dc::planFlip(d,pipe,changed,s).error == dc::Error::NotReady);
    changed=output; changed.earliestMcAddress=mc | (1ull<<48u);   // only the 48 address bits of the registers count
    assert(dc::planFlip(d,pipe,changed,s).error == dc::Error::Ok);
    // A snapshot whose timing decode fails its own self-check never produces a plan.
    changed=output; changed.timingAgrees=false;
    assert(dc::planFlip(d,pipe,changed,s).error == dc::Error::InconsistentTiming);
    assert(dc::planFlip(d,pipe+1u,output,s).error == dc::Error::BadAddress);
    // A raw read is forbidden unless the external caller separately proves
    // the target pipe is powered and safe to sample.
    const unsigned before=bar.reads;
    d.safeReadConfirmed=false;
    assert(dc::snapshot(d,rd,pipe,output) == dc::Error::NotKnownLive);
    assert(bar.reads == before);
    d.safeReadConfirmed=true;
    d.barDwords=d.segment2Dwords+dc::kHubpViewport[pipe];
    assert(dc::snapshot(d,rd,pipe,output) == dc::Error::OutOfBAR);
    d.barDwords=bar.words.size();
    bar.failAtRead=bar.reads+2u;
    assert(dc::snapshot(d,rd,pipe,output) == dc::Error::ReadFailure);
    d.dcnVersion = (3u << 16) | (0u << 8) | 0u;   // a different DCN generation is refused
    assert(dc::snapshot(d,rd,pipe,output) == dc::Error::UnsupportedDcn);
}
int main() {
    dcnTests();
    std::puts("Navi33 DCN 3.2.1 host tests passed (no GPU I/O)");
    return 0;
}
