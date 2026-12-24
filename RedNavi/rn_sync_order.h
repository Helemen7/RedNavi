// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_RN_SYNC_ORDER_H
#define REDNAVI_RN_SYNC_ORDER_H

// Pure host-testable input syncobj wait policy for RN_UC_SUBMIT.
//
// Each hardware engine (ring 0 compute, ring 1 graphics, ring 2 VCN unified,
// ring 3 SDMA) has a single strict FIFO ring whose submissions terminate with a
// full cache flush + invalidate RELEASE_MEM (or engine completion fence). When an input
// syncobj is already attached to work on the exact same target ring, the GPU
// FIFO enforces ordering without blocking the submitting CPU thread.
// Unsubmitted points must still wait for submission (forSubmit/availOnly), and
// cross-ring dependencies must still wait for completion on the CPU until GPU
// cross-ring WAIT_REG_MEM scheduling exists.

#include <stdint.h>

namespace rn_sync_order {

constexpr uint32_t kRingCompute = 0u;
constexpr uint32_t kRingGfx     = 1u;
constexpr uint32_t kRingVcn     = 2u;
constexpr uint32_t kRingSdma    = 3u;

enum class SubmitWaitAction : uint8_t {
    Done = 0,            // already signaled/completed; no wait needed
    WaitForAttach,       // not yet submitted; wait for submit (availOnly), then re-evaluate
    SameRingOrdered,     // attached to the exact same FIFO ring; hardware FIFO orders it
    WaitForCompletion,   // attached to a different ring; CPU must wait for completion
};

struct PendingEntry {
    uint64_t point;
    uint32_t seq;
};

inline uint32_t seqRing(uint32_t seq) {
    const uint32_t tag = seq >> 30u;
    if (tag == 0u) return kRingCompute;
    if (tag == 1u) return kRingSdma;
    return tag == 2u ? kRingGfx : kRingVcn;
}

inline SubmitWaitAction decideBinaryWait(bool done, uint32_t binSeq, uint32_t targetRing) {
    if (done) return SubmitWaitAction::Done;
    if (binSeq == 0u) return SubmitWaitAction::WaitForAttach;
    return seqRing(binSeq) == targetRing ? SubmitWaitAction::SameRingOrdered
                                         : SubmitWaitAction::WaitForCompletion;
}

inline SubmitWaitAction decideTimelineWait(bool done, uint64_t waitPoint,
                                           const PendingEntry *pend, uint32_t npend,
                                           uint32_t targetRing) {
    if (done) return SubmitWaitAction::Done;
    if (!pend || npend == 0u) return SubmitWaitAction::WaitForAttach;
    // A timeline wait on `waitPoint` is satisfied by the earliest attached
    // point >= waitPoint. Only skip the CPU wait if that triggering entry is
    // strictly on the same FIFO ring.
    bool found = false;
    uint64_t bestPoint = 0u;
    uint32_t bestSeq = 0u;
    for (uint32_t i = 0u; i < npend; i++) {
        if (pend[i].seq == 0u || pend[i].point < waitPoint) continue;
        if (!found || pend[i].point < bestPoint) {
            found = true;
            bestPoint = pend[i].point;
            bestSeq = pend[i].seq;
        }
    }
    if (!found) return SubmitWaitAction::WaitForAttach;
    return seqRing(bestSeq) == targetRing ? SubmitWaitAction::SameRingOrdered
                                          : SubmitWaitAction::WaitForCompletion;
}

} // namespace rn_sync_order

#endif
