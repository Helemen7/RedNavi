// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace rn_client_teardown {

// Bounded wait during clientClose() for in-flight GPU work to finish before
// tearing down page tables and freeing BO backing pages (ADA-049).
constexpr uint64_t kCloseDrainTimeoutNs = 250000000ull; // 250 ms
constexpr uint32_t kCloseDrainPollMs = 1u;

struct Decision {
    bool quarantineBos;
    bool holdVmTables;
    bool taintHwVmid;
};

// Decide whether a closing client's BOs and VM page tables can be safely
// returned to their pools or must be quarantined against live DMA.
constexpr Decision decide(bool gpuIdleAtClose, bool unmapsAcked, bool vmGiveAcked) {
    if (!gpuIdleAtClose) {
        return {true, true, true};
    }
    if (!unmapsAcked || !vmGiveAcked) {
        return {true, true, !vmGiveAcked};
    }
    return {false, false, false};
}

// Individual BO release gate: physical pages and DMA mappings may be returned
// only when the owning client is GPU-idle and all relevant TLB/GART flushes
// have been acknowledged by the hardware.
constexpr bool mayReleaseBo(bool gpuIdle, bool vmInvalidationAcked, bool gartFlushAcked) {
    return gpuIdle && vmInvalidationAcked && gartFlushAcked;
}

} // namespace rn_client_teardown
