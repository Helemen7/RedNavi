// Watchdog policy for a queue that stopped making progress.
#include "rn_queue_hang_policy.h"
#include "rn_wait_policy.h"
#include <cassert>
using namespace rn_queue_hang;

int main() {
    assert(inspect({Card::Navi32}) == Action::ResetLegacyQueue);
    assert(inspect({}) == Action::ResetLegacyQueue);
    // A timeout establishes neither DMA quiescence nor that work was dropped.
    assert(inspect({Card::Navi33}) == Action::ReportTimeout);
    assert(inspect({Card::Navi33, true}) == Action::ResetLegacyQueue);

    // SyncStallTracker: tracks stuck RN_UC_SYNCOBJ_WAIT fences across wait slices (e.g. 8s + 1s).
    {
        SyncStallTracker st{};
        const uint64_t t0 = 10000000000ull;
        const PendingWork none{};
        assert(!st.checkStalled(none, t0, 8000u));
        assert(!st.active);

        PendingWork w{};
        w.ring = 1u;
        w.seq = 0x80000005u;
        w.owner = 7u;
        w.fence = 0x80000004u;
        w.hasWork = true;
        w.hasFence = true;

        // First observation arms the timer.
        assert(!st.checkStalled(w, t0, 8000u));
        assert(st.active && !st.reported);

        // 7999 ms into the first 8s vkWaitForFences slice: still below hangMs, stays armed.
        assert(!st.checkStalled(w, t0 + 7999000000ull, 8000u));
        assert(st.active && !st.reported);

        // Next call (recovery_wait) crosses 8000 ms on the same (ring, seq, owner, fence): fires once.
        assert(st.checkStalled(w, t0 + 8000000000ull, 8000u));
        assert(st.reported);

        // Subsequent polls on the exact same wedged fence do not re-fire.
        assert(!st.checkStalled(w, t0 + 9000000000ull, 8000u));

        // If the hardware fence advances, progress resets the stall window.
        w.fence = 0x80000005u;
        assert(!st.checkStalled(w, t0 + 9001000000ull, 8000u));
        assert(st.active && !st.reported);

        // Explicit reset after queue recovery allows a later hang to trigger again.
        st.reset();
        assert(!st.checkStalled(w, t0 + 10000000000ull, 8000u));
        assert(st.checkStalled(w, t0 + 18000000000ull, 8000u));
    }

    // Hybrid fence wait policy (rn_wait_policy.h):
    // 1. Zero timeout always returns DoneTimeout immediately.
    {
        const rn_wait::Step s0 = rn_wait::nextStep(0, 0, true);
        assert(s0.action == rn_wait::Action::DoneTimeout && s0.durationUs == 0);
        const rn_wait::Step s1 = rn_wait::nextStep(0, 0, false);
        assert(s1.action == rn_wait::Action::DoneTimeout && s1.durationUs == 0);
    }
    // 2. fastWait=false reverts to 1 ms steps until elapsedNs >= timeoutNs.
    {
        const rn_wait::Step s0 = rn_wait::nextStep(0, 5000000ull, false);
        assert(s0.action == rn_wait::Action::SleepMs1 && s0.durationUs == rn_wait::kFallbackStepUs);
        const rn_wait::Step s1 = rn_wait::nextStep(100000ull, 5000000ull, false);
        assert(s1.action == rn_wait::Action::SleepMs1);
        const rn_wait::Step s2 = rn_wait::nextStep(5000000ull, 5000000ull, false);
        assert(s2.action == rn_wait::Action::DoneTimeout);
    }
    // 3. fastWait=true: 0..kSpinCutoffNs spins in 10 us bursts, clamped to remaining time.
    {
        const rn_wait::Step s0 = rn_wait::nextStep(0, 10000000ull, true);
        assert(s0.action == rn_wait::Action::SpinUs && s0.durationUs == rn_wait::kSpinStepUs);
        const rn_wait::Step s1 = rn_wait::nextStep(rn_wait::kSpinCutoffNs - 1ull, 10000000ull, true);
        assert(s1.action == rn_wait::Action::SpinUs && s1.durationUs == rn_wait::kSpinStepUs);
        // Sub-10us remaining time clamps the spin duration.
        const rn_wait::Step s2 = rn_wait::nextStep(5000ull, 8500ull, true);
        assert(s2.action == rn_wait::Action::SpinUs && s2.durationUs == 4u);
    }
    // 4. fastWait=true: kSpinCutoffNs..kSubMsCutoffNs uses sub-ms sleep steps, clamped to remaining time.
    {
        const rn_wait::Step s0 = rn_wait::nextStep(rn_wait::kSpinCutoffNs, 10000000ull, true);
        assert(s0.action == rn_wait::Action::SleepUs && s0.durationUs == rn_wait::kSubMsStepUs);
        const rn_wait::Step s1 = rn_wait::nextStep(rn_wait::kSubMsCutoffNs - 1ull, rn_wait::kSubMsCutoffNs + 2000000ull, true);
        assert(s1.action == rn_wait::Action::SleepUs && s1.durationUs == rn_wait::kSubMsStepUs);
        const rn_wait::Step s2 = rn_wait::nextStep(rn_wait::kSpinCutoffNs + 100000ull, rn_wait::kSpinCutoffNs + 150000ull, true);
        assert(s2.action == rn_wait::Action::SleepUs && s2.durationUs == 50u);
    }
    // 5. fastWait=true: >= kSubMsCutoffNs falls back to 1 ms sleeps until timeout.
    {
        const rn_wait::Step s0 = rn_wait::nextStep(rn_wait::kSubMsCutoffNs, 10000000ull, true);
        assert(s0.action == rn_wait::Action::SleepMs1 && s0.durationUs == rn_wait::kFallbackStepUs);
        const rn_wait::Step s1 = rn_wait::nextStep(10000000ull, 10000000ull, true);
        assert(s1.action == rn_wait::Action::DoneTimeout && s1.durationUs == 0);
        const rn_wait::Step s2 = rn_wait::nextStep(12000000ull, 10000000ull, true);
        assert(s2.action == rn_wait::Action::DoneTimeout && s2.durationUs == 0);
    }

    return 0;
}
