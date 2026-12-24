// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdio.h>

#include "rn_sync_order.h"

namespace {

using namespace rn_sync_order;

void testRingDecoding() {
    assert(seqRing(1u) == kRingCompute);
    assert(seqRing(0x3fffffffu) == kRingCompute);
    assert(seqRing(0x40000001u) == kRingSdma);
    assert(seqRing(0x7fffffffu) == kRingSdma);
    assert(seqRing(0x80000001u) == kRingGfx);
    assert(seqRing(0xbfffffffu) == kRingGfx);
    assert(seqRing(0xc0000001u) == kRingVcn);
    assert(seqRing(0xffffffffu) == kRingVcn);
}

void testBinaryDecisions() {
    // Already signaled/done -> Done regardless of ring.
    assert(decideBinaryWait(true, 0u, kRingGfx) == SubmitWaitAction::Done);
    assert(decideBinaryWait(true, 0xc0000005u, kRingGfx) == SubmitWaitAction::Done);

    // Unattached binary syncobj -> WaitForAttach.
    assert(decideBinaryWait(false, 0u, kRingGfx) == SubmitWaitAction::WaitForAttach);

    // Same-ring attached -> SameRingOrdered (zero CPU wait).
    assert(decideBinaryWait(false, 7u, kRingCompute) == SubmitWaitAction::SameRingOrdered);
    assert(decideBinaryWait(false, 0x40000005u, kRingSdma) == SubmitWaitAction::SameRingOrdered);
    assert(decideBinaryWait(false, 0x80000009u, kRingGfx) == SubmitWaitAction::SameRingOrdered);
    assert(decideBinaryWait(false, 0xc0000003u, kRingVcn) == SubmitWaitAction::SameRingOrdered);

    // Cross-ring attached -> WaitForCompletion (must wait on CPU).
    assert(decideBinaryWait(false, 0x80000009u, kRingCompute) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 0x40000005u, kRingCompute) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 0x40000005u, kRingGfx) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 0x80000009u, kRingSdma) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 7u, kRingGfx) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 0xc0000003u, kRingGfx) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 0x80000009u, kRingVcn) == SubmitWaitAction::WaitForCompletion);
}

void testTimelineDecisions() {
    // Already satisfied.
    assert(decideTimelineWait(true, 5u, nullptr, 0u, kRingGfx) == SubmitWaitAction::Done);

    // Empty / only lower points attached -> WaitForAttach.
    const PendingEntry low[] = {{2u, 0x80000001u}, {4u, 0x80000002u}};
    assert(decideTimelineWait(false, 5u, nullptr, 0u, kRingGfx) == SubmitWaitAction::WaitForAttach);
    assert(decideTimelineWait(false, 5u, low, 2u, kRingGfx) == SubmitWaitAction::WaitForAttach);

    // Exact point on same ring -> SameRingOrdered.
    const PendingEntry mixed[] = {
        {3u, 0xc0000001u}, // VCN
        {5u, 0x80000010u}, // GFX (earliest >= 5)
        {8u, 0xc0000002u}, // VCN (later than 5)
    };
    assert(decideTimelineWait(false, 5u, mixed, 3u, kRingGfx) == SubmitWaitAction::SameRingOrdered);
    assert(decideTimelineWait(false, 5u, mixed, 3u, kRingVcn) == SubmitWaitAction::WaitForCompletion);

    // Waiting for 6 picks earliest >= 6, which is 8 on VCN.
    assert(decideTimelineWait(false, 6u, mixed, 3u, kRingGfx) == SubmitWaitAction::WaitForCompletion);
    assert(decideTimelineWait(false, 6u, mixed, 3u, kRingVcn) == SubmitWaitAction::SameRingOrdered);

    // Waiting for 4 picks earliest >= 4, which is 5 on GFX (unsorted input order).
    const PendingEntry unsorted[] = {
        {9u, 0xc0000003u},
        {5u, 0x80000020u},
    };
    assert(decideTimelineWait(false, 4u, unsorted, 2u, kRingGfx) == SubmitWaitAction::SameRingOrdered);
    assert(decideTimelineWait(false, 4u, unsorted, 2u, kRingCompute) == SubmitWaitAction::WaitForCompletion);

    // Zero-seq entries are ignored.
    const PendingEntry zeroSeq[] = {{5u, 0u}};
    assert(decideTimelineWait(false, 5u, zeroSeq, 1u, kRingGfx) == SubmitWaitAction::WaitForAttach);
}

} // namespace

int main() {
    testRingDecoding();
    testBinaryDecisions();
    testTimelineDecisions();
    puts("rn_sync_order_test: PASS");
    return 0;
}
