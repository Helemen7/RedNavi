// SPDX-License-Identifier: BSD-3-Clause
// Pure host tests for client close DMA teardown and BO quarantine policy.
#include "rn_client_teardown.h"
#include <cassert>

int main() {
    // Clean close: GPU idle and both unmap and VM teardown acknowledged.
    const auto clean = rn_client_teardown::decide(true, true, true);
    assert(!clean.quarantineBos && !clean.holdVmTables && !clean.taintHwVmid);
    assert(rn_client_teardown::mayReleaseBo(true, true, true));

    // Close with DMA still in flight: quarantine BOs, hold VM tables, taint VMID.
    const auto busy = rn_client_teardown::decide(false, true, true);
    assert(busy.quarantineBos && busy.holdVmTables && busy.taintHwVmid);
    assert(!rn_client_teardown::mayReleaseBo(false, true, true));

    // GPU idle but unmap TLB invalidation failed: quarantine BOs and hold tables.
    const auto badUnmap = rn_client_teardown::decide(true, false, true);
    assert(badUnmap.quarantineBos && badUnmap.holdVmTables && !badUnmap.taintHwVmid);
    assert(!rn_client_teardown::mayReleaseBo(true, false, true));

    // GPU idle but VM unbind failed: quarantine BOs, hold tables, taint VMID.
    const auto badGive = rn_client_teardown::decide(true, true, false);
    assert(badGive.quarantineBos && badGive.holdVmTables && badGive.taintHwVmid);
    assert(!rn_client_teardown::mayReleaseBo(true, true, false));
    return 0;
}
