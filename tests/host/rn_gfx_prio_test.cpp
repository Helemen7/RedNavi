// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdio.h>
#include "rn_gfx_prio.h"

static void test_inflight_seq_math() {
    using namespace rn_gfx_prio;
    assert(inFlightGfxSeqs(0u, 0u) == 0u);
    assert(inFlightGfxSeqs(0x80000005u, 0x80000005u) == 0u);
    assert(inFlightGfxSeqs(0x80000005u, 0x80000003u) == 2u);
    // Completed ahead of submitted (e.g., reset jump) must read as 0.
    assert(inFlightGfxSeqs(0x80000003u, 0x80000005u) == 0u);
    // 30-bit wraparound across 0x3fffffff -> 1 (with bit 31 tag 0x80000000).
    assert(inFlightGfxSeqs(0x80000002u, 0xbfffffffu) == 3u);
    assert(inFlightGfxSeqs(0xbfffffffu, 0x80000002u) == 0u);
}

static void test_display_activity_window() {
    using namespace rn_gfx_prio;
    assert(!isDisplayRecentlyActive(1000ull, 0ull));
    assert(isDisplayRecentlyActive(1000ull, 1000ull));
    assert(isDisplayRecentlyActive(1000ull + kDisplayActiveWindowNs, 1000ull));
    assert(!isDisplayRecentlyActive(1000ull + kDisplayActiveWindowNs + 1ull, 1000ull));
    // Clock monotonicity guard.
    assert(!isDisplayRecentlyActive(500ull, 1000ull));
}

static void test_admission_policy() {
    using namespace rn_gfx_prio;

    // Disabled policy always proceeds.
    assert(decideSubmitAdmission(false, false, true, 1u, 8u, 8u) == AdmissionAction::Proceed);

    // Display owner NEVER yields or throttles even under heavy load.
    assert(decideSubmitAdmission(true, true, true, 2u, 8u, 8u) == AdmissionAction::Proceed);

    // Non-display client yields immediately whenever display owner is waiting.
    assert(decideSubmitAdmission(true, false, false, 1u, 0u, 0u) == AdmissionAction::YieldForDisplay);
    assert(decideSubmitAdmission(true, false, true, 1u, 4u, 4u) == AdmissionAction::YieldForDisplay);

    // Display idle (e.g., headless compute/render benchmark): no artificial throttle.
    assert(decideSubmitAdmission(true, false, false, 0u, 8u, 8u) == AdmissionAction::Proceed);

    // Display active: up to kNonDisplayMaxInFlight-1 local and kGlobalNonDisplayMaxInFlight-1 global proceeds.
    assert(decideSubmitAdmission(true, false, true, 0u, 0u, 0u) == AdmissionAction::Proceed);
    assert(decideSubmitAdmission(true, false, true, 0u, kNonDisplayMaxInFlight - 1u, kGlobalNonDisplayMaxInFlight - 1u) == AdmissionAction::Proceed);

    // Display active: reaching local OR global non-display in-flight cap throttles.
    assert(decideSubmitAdmission(true, false, true, 0u, kNonDisplayMaxInFlight, kNonDisplayMaxInFlight) == AdmissionAction::ThrottleInFlight);
    assert(decideSubmitAdmission(true, false, true, 0u, 1u, kGlobalNonDisplayMaxInFlight) == AdmissionAction::ThrottleInFlight);
    assert(decideSubmitAdmission(true, false, true, 0u, kNonDisplayMaxInFlight, 1u) == AdmissionAction::ThrottleInFlight);
}

int main() {
    test_inflight_seq_math();
    test_display_activity_window();
    test_admission_policy();
    printf("rn_gfx_prio_test: PASS\n");
    return 0;
}
