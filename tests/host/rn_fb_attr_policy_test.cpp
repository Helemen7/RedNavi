// SPDX-License-Identifier: BSD-3-Clause
// Pure host tests for RedNaviFB kIOWindowServerActiveAttribute state transitions (ADA-043).
#include "rn_fb_attr_policy.h"
#include <cassert>

int main() {
    rn_fb_attr::State st;
    // Before WindowServer activates, reported state is inactive (0), not hardcoded 1.
    assert(!st.wsActiveSet);
    assert(st.windowServerActiveValue() == 0u);

    // Valid active transitions: DriverOpen (5), To_Accelerated (3), Accelerated (1) + flags.
    assert(st.setWindowServerActive(5u));
    assert(st.wsActiveSet && st.windowServerActiveValue() == 1u);
    assert(st.setWindowServerActive(3u | 0x10u | 0x100u));
    assert(st.windowServerActiveValue() == 1u);
    assert(st.setWindowServerActive(1u | 0x10u | 0x200u));
    assert(st.windowServerActiveValue() == 1u);

    // Transition to Sleep (4) or Unaccelerated (0) reflects inactive state.
    assert(st.setWindowServerActive(4u));
    assert(st.windowServerActiveValue() == 0u);
    assert(st.setWindowServerActive(1u));
    assert(st.windowServerActiveValue() == 1u);
    assert(st.setWindowServerActive(0u));
    assert(st.windowServerActiveValue() == 0u);

    // Power-off clears active state; subsequent activation while powered off stays 0
    // until display power returns and WindowServer re-activates.
    assert(st.setWindowServerActive(1u));
    assert(st.windowServerActiveValue() == 1u);
    st.setPower(false);
    assert(st.windowServerActiveValue() == 0u);
    assert(st.setWindowServerActive(1u));
    assert(st.windowServerActiveValue() == 0u);
    st.setPower(true);
    assert(st.windowServerActiveValue() == 0u);
    assert(st.setWindowServerActive(1u));
    assert(st.windowServerActiveValue() == 1u);

    // Invalid state (> 5) and unknown flag bits are rejected without mutating state.
    assert(!st.setWindowServerActive(6u));
    assert(!st.setWindowServerActive(0x20u | 1u));
    assert(!st.setWindowServerActive(0x100000000ull));
    assert(st.windowServerActiveValue() == 1u);
    return 0;
}
