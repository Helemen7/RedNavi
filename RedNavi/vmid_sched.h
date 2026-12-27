// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#pragma once
#include <stdint.h>

// Which address space gets one of the card's few user VMIDs. A space keeps its VMID until another one needs it, and a VMID can change hands only while its space has nothing in
// flight. A program that always has work in flight would keep its VMID for ever, and seven of those left WindowServer without one until its submit failed (issue #99). So a space
// that has waited a moment reserves the VMID used longest ago: the owner may not submit again until the reserving space has had it, its work drains, and the VMID changes hands.
// No locking: the caller holds the buffer table's lock. The host test is tests/host/vmid_sched_test.cpp.
struct VmSlot { int space; uint32_t pins; uint64_t lastUse; int heir; };   // space: bound to it, 0 none; pins: submits being made with it; heir: the space it is reserved for, 0 none

static inline void vmidUnreserve(VmSlot *slot, uint32_t n, int space) {
    for (uint32_t i = 1; i <= n; i++) if (slot[i].heir == space) slot[i].heir = 0;
}

// The slot (1 to n) `space` may submit with now, or -1: ask again later. bound: the slot it has, 0 for none. reserve: it has waited long enough to reserve one.
// idle(space): nothing of that space is in flight. A slot returned that is not `bound` has to be bound to the space by the caller.
template <typename Idle> static inline int vmidPick(VmSlot *slot, uint32_t n, int space, int bound, bool reserve, Idle idle) {
    if (bound > 0) return slot[bound].heir ? -1 : bound;                     // not to another slot: the work in flight still uses this one
    int best = -1, oldest = -1;
    bool reserved = false;
    for (uint32_t i = 1; i <= n; i++) {
        const VmSlot &s = slot[i];
        if (s.heir == space) reserved = true;
        else if (s.heir) continue;
        else if (oldest < 0 || s.lastUse < slot[oldest].lastUse) oldest = static_cast<int>(i);
        if (s.space && (s.pins || !idle(s.space))) continue;
        if (best < 0 || (s.space == 0) > (slot[best].space == 0) || ((s.space == 0) == (slot[best].space == 0) && s.lastUse < slot[best].lastUse)) best = static_cast<int>(i);
    }
    if (best > 0) vmidUnreserve(slot, n, space);
    else if (reserve && !reserved && oldest > 0) slot[oldest].heir = space;
    return best;
}
