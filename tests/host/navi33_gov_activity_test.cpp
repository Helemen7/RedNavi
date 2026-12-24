// SPDX-License-Identifier: BSD-3-Clause
#include <assert.h>
#include "navi33_gov_activity.h"

using namespace rn_navi33::smu_governor;
using rn_navi33::power::GfxOffAction;
static_assert(tracksCp(rn_sync_order::kRingCompute) && tracksCp(rn_sync_order::kRingGfx));
static_assert(!tracksCp(rn_sync_order::kRingVcn) && !tracksCp(rn_sync_order::kRingSdma));
static constexpr uint64_t ms = 1000000ull;
static constexpr uint64_t start = 1000 * ms;

static void post(Activity &a, uint64_t t, int pid = 1) {
    a.begin(t);
    a.finish(true, 32, pid, "test", t, t);
}

static void idle(const Activity &a) {
    assert(a.inFlight == 0 && a.usage.fifoCount == 0 && a.gfxOff.activeRefs == 0);
}

// An EOP in the doorbell-to-return gap used to leave one job behind forever
// when the desktop kept submitting every 10 ms (no 1.5 s quiet interval).
static void desktopAfterEarlyEop() {
    Activity a{};
    a.lastTickNs = start;
    a.begin(start);
    a.complete(1, start + 1000);
    a.finish(true, 32, 1, "test", start + 2000, start + 2000);
    idle(a);
    rn_accel_stats::UtilWindow window{};
    Config cfg{};
    cfg.startEnabled = true;
    State state{};
    init(state, cfg);
    Sample full{};
    full.dtNs = full.busyNs = 20 * ms;
    for (int i = 0; i < 10; ++i) step(state, full);
    assert(state.lastTargetMhz == 2900);
    for (int i = 0; i < 200; ++i) {
        const uint64_t t = start + (i * 10 + 1) * ms;
        post(a, t);
        a.complete(1, t + ms / 10);
        idle(a);
        if (i % 2) {
            const uint64_t end = t + 9 * ms;
            const Sample s = a.sample(end);
            assert(s.submits == s.eops && s.submits == (i == 1 ? 3u : 2u));
            assert(s.busyNs == ms / 5 + (i == 1 ? 1000 : 0));
            window.record(s.dtNs, s.busyNs, end);
            step(state, s);
        }
    }
    assert(window.percent() == 1 && state.lastTargetMhz < 2900);
}

static void overlappingAndFailedPosts() {
    Activity a{};
    a.lastTickNs = start;
    a.gfxOff.init(true);
    post(a, start);
    a.begin(start + ms);
    a.complete(1, start + 2 * ms); // only the older job completed
    a.finish(true, 64, 2, "second", start + 3 * ms, start + 3 * ms);
    assert(a.inFlight == 1 && a.gfxOff.activeRefs == 1 && a.usage.fifoCount == 1);
    a.begin(start + 4 * ms);
    a.complete(2, start + 5 * ms); // coalesced, includes the posting job
    a.finish(true, 32, 3, "third", start + 6 * ms, start + 6 * ms);
    idle(a);
    a.begin(start + 7 * ms);
    a.complete(1, start + 8 * ms);
    a.finish(false, 128, 4, "failed", start + 9 * ms, start + 9 * ms);
    idle(a);
    assert(a.usage.findSlot(4) < 0);
    const Sample s = a.sample(start + 10 * ms);
    assert(s.submits == 3 && s.eops == 3 && s.submitDwords == 128 && s.busyNs == 5 * ms);
    a.complete(1, start + 11 * ms); // unrelated IRQ cannot pay for the next post
    post(a, start + 12 * ms);
    a.begin(start + 13 * ms);
    a.finish(false, 32, 4, "failed", start + 14 * ms, start + 14 * ms);
    assert(a.inFlight == 1 && a.gfxOff.activeRefs == 1);
    a.complete(1, start + 15 * ms);
    idle(a);
}

static void missingEop() {
    Activity a{};
    a.lastTickNs = start;
    a.gfxOff.init(true);
    post(a, start);
    // A real long job must survive even beyond the old stale timeout.
    assert(!a.needsFenceCheck(start + ms));
    assert(a.needsFenceCheck(start + 2000 * ms));
    assert(a.sample(start + 2000 * ms).busyNs == 2000 * ms);
    assert(a.inFlight == 1 && a.usage.fifoCount == 1 && a.gfxOff.activeRefs == 1);
    for (int i = 1; i <= 10; ++i) {
        const uint64_t t = start + (2000 + i * 10) * ms;
        post(a, t);
        a.complete(1, t + ms);
    }
    const uint64_t t = start + 2120 * ms;
    assert(a.needsFenceCheck(t));
    a.reconcileIdle(t);
    idle(a);
    assert(a.idleCorrections == 1 && a.earlyEops == 0);
    const Sample s = a.sample(t);
    assert(s.eops == 10 && s.busyNs == s.dtNs); // no fabricated interrupts
    assert(a.sample(t + 20 * ms).busyNs == 0);
    assert(a.gfxOff.tick(t + 99 * ms) == GfxOffAction::None);
    assert(a.gfxOff.tick(t + 100 * ms) == GfxOffAction::SendAllow);
    assert(a.begin(t + 101 * ms) == GfxOffAction::SendDisallow);
    a.finish(false, 0, 1, "failed", t + 102 * ms, t + 102 * ms);
    idle(a);
}

static void tickDuringPost() {
    Activity a{};
    a.lastTickNs = start;
    post(a, start);
    a.begin(start + ms);
    assert(a.sample(start + 20 * ms).busyNs == 20 * ms);
    a.complete(1, start + 25 * ms);
    a.reconcileIdle(start + 26 * ms); // cannot discard the reservation
    assert(a.gfxOff.activeRefs == 1);
    a.complete(1, start + 27 * ms);
    a.finish(true, 32, 1, "test", start + 28 * ms, start + 28 * ms);
    idle(a);
    assert(a.sample(start + 40 * ms).busyNs == 7 * ms);
    assert(a.usage.entries[0].accumulatedGPUTimeNs == 27 * ms);
    assert(a.earlyEops == 1 && a.idleCorrections == 0);
}

int main() {
    tickDuringPost();
    desktopAfterEarlyEop();
    overlappingAndFailedPosts();
    missingEop();
}
