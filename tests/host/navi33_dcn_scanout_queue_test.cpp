#include "rn_dcn_scanout.h"
#include <cassert>
#include <cstdio>

using rn_dcn_scanout::busyMask;

static void twoSlots() {
    rn_dcn_scanout::Queue queue;
    uint64_t firstToken = 0, secondToken = 0, thirdToken = 0;
    assert(queue.acquire(12, 0, firstToken) == 0);
    assert(queue.take(12, 4) == 0);
    const uint32_t first = queue.acquire(12, 0, firstToken);
    const uint32_t second = queue.acquire(12, 0, secondToken);
    assert(first == 1 && second == 2);
    assert(queue.acquire(12, 0, thirdToken) == 0);
    assert(queue.take(12, 4) == 0);
    assert(!queue.finish(first, secondToken, 4, true));
    assert(queue.finish(first, firstToken, 4, true));
    assert(queue.take(12, 3) == 0);
    assert(queue.take(12, 4) == first);
    assert(queue.take(12, 4) == 0);
    assert(queue.acquire(12, busyMask(first, 0), thirdToken) == 0);
    assert(queue.finish(second, secondToken, 5, false));
    assert(queue.acquire(12, busyMask(first, 0), thirdToken) == second);
    assert(!queue.finish(second, secondToken, 5, true));
    assert(queue.finish(second, thirdToken, 5, true));
    assert(queue.take(12, 5) == second);
    queue.clear();
    assert(queue.acquire(12, busyMask(second, 0), firstToken) == 0);
    assert(!queue.finish(2, thirdToken, 5, true));
    assert(!queue.finish(3, thirdToken, 5, true));      // no third surface with two slots
}

static void threeSlots() {
    rn_dcn_scanout::Queue queue;
    queue.setCount(3);
    assert(queue.slotCount() == 3);
    queue.observe(7);
    uint64_t t1 = 0, t2 = 0, t3 = 0, t4 = 0;
    // Frame 1 on surface 1: rendered, presented (pending), then scanned.
    assert(queue.acquire(7, 0, t1) == 1);
    assert(queue.finish(1, t1, 10, true));
    assert(queue.take(7, 10) == 1);
    // Surface 1 is latched (pending); the next frame gets surface 2 at once.
    assert(queue.acquire(7, busyMask(0, 1), t2) == 2);
    assert(queue.finish(2, t2, 11, true));
    assert(queue.take(7, 11) == 2);
    // Surface 1 is scanned, 2 is pending: the renderer still has surface 3.
    assert(queue.acquire(7, busyMask(1, 2), t3) == 3);
    // Nothing else is free while 3 is in flight.
    assert(queue.acquire(7, busyMask(1, 2), t4) == 0);
    assert(queue.finish(3, t3, 12, true));
    assert(queue.take(7, 12) == 3);
    // 2 is scanned, 3 pending: surface 1 is free again.
    assert(queue.acquire(7, busyMask(2, 3), t4) == 1);
    // A superseded completed frame is evicted before an older one.
    assert(queue.finish(1, t4, 13, true));
    uint64_t t5 = 0;
    assert(queue.acquire(7, busyMask(2, 3), t5) == 1);   // surface 1 completed but not taken: reusable
    assert(!queue.finish(1, t4, 13, true));              // the old lease is stale
    // Shrinking drops leases on surfaces that no longer exist.
    queue.setCount(2);
    assert(!queue.finish(3, t3, 12, true));
    std::puts("DCN scanout queue: two-slot and three-slot (scanned + pending + free) checks passed");
}

static void interleavedDestinations() {
    rn_dcn_scanout::Queue queue;
    queue.setCount(3);
    queue.observe(7);
    queue.observe(8);
    uint64_t a = 0, b = 0;
    const uint32_t early = queue.acquire(7, 0, a);
    const uint32_t late = queue.acquire(8, 0, b);
    assert(queue.finish(early, a, 10, true));
    assert(queue.finish(late, b, 20, true));
    assert(queue.take(8, 20) == late);
    queue.didPresent(8, 20, late);
    assert(queue.alreadyPresented(8, 20, late));
    assert(!queue.alreadyPresented(8, 20, early));
    assert(!queue.alreadyPresented(8, 21, late));
    assert(!queue.alreadyPresented(8, 20, 0));
    assert(queue.take(7, 10) == early);

    // A denied render request invalidates the repeated presentation too.
    uint64_t denied = 0;
    assert(queue.acquire(8, busyMask(early, late) | (1u << 3), denied) == 0);
    assert(!queue.alreadyPresented(8, 20, late));
    const uint32_t newer = queue.acquire(8, busyMask(early, late), b);
    assert(newer == 3);
    queue.didPresent(8, 20, late);
    assert(!queue.alreadyPresented(8, 20, late));
    assert(queue.finish(newer, b, 21, true));
    assert(queue.take(8, 21) == newer);

    // 32-slot LRU keeps actively presented destinations alive across rotating swapchains.
    rn_dcn_scanout::Queue lru;
    lru.observe(100);
    for (uint32_t id = 101; id <= 131; id++) lru.observe(id);
    assert(lru.knows(100));
    lru.observe(100); // touch 100 so 101 becomes the LRU victim
    lru.observe(200);
    assert(lru.knows(100) && lru.knows(200) && !lru.knows(101));
}

static void asyncPendingFenceSlots() {
    rn_dcn_scanout::Queue queue;
    queue.setCount(3);
    queue.observe(42);
    uint64_t t1 = 0, t2 = 0;
    const uint32_t s1 = queue.acquire(42, 0, t1);
    assert(s1 == 1);
    // Reject invalid fence owner/seq.
    assert(!queue.finishPending(s1, t1, 7, 0, 0x80000001u));
    assert(!queue.finishPending(s1, t1, 7, 3, 0));
    // Valid pending GPU fence attaches owner+seq to the completed lease.
    assert(queue.finishPending(s1, t1, 7, 3, 0x80000005u));
    uint32_t owner = 0, seq = 0;
    assert(queue.slotFence(s1, owner, seq) && owner == 3 && seq == 0x80000005u);
    // Busy mask with armed surface keeps the armed slot protected.
    const uint32_t s2 = queue.acquire(42, busyMask(0, 0, s1), t2);
    assert(s2 == 2);
    assert(queue.finish(s2, t2, 8, true));
    assert(!queue.slotFence(s2, owner, seq));
    // Taking s1 returns its attached fence (owner, seq) and clears the slot.
    owner = seq = 0;
    assert(queue.take(42, 7, &owner, &seq) == s1);
    assert(owner == 3 && seq == 0x80000005u);
    assert(!queue.slotFence(s1, owner, seq));
}

int main() {
    assert(!rn_dcn_scanout::holdLastFrame(false, 1));
    assert(!rn_dcn_scanout::holdLastFrame(true, 0));
    assert(!rn_dcn_scanout::holdLastFrame(true, 4));
    for (uint32_t target = 1; target <= 3; ++target)
        assert(rn_dcn_scanout::holdLastFrame(true, target));
    twoSlots();
    threeSlots();
    interleavedDestinations();
    asyncPendingFenceSlots();
    rn_dcn_scanout::AsyncHealth health;
    // A few startup misses should not affect the next measurement window.
    for (unsigned i = 0; i < 32; i++) assert(!health.shouldFallBack(i >= 15));
    for (unsigned i = 0; i < 31; i++) assert(!health.shouldFallBack(i < 16));
    assert(health.shouldFallBack(false));
    // Recovery requires 64 consecutive clean presentations; a miss resets the streak.
    for (unsigned i = 0; i < 40; i++) assert(!health.shouldRecover(true));
    assert(!health.shouldRecover(false));
    for (unsigned i = 0; i < 63; i++) assert(!health.shouldRecover(true));
    assert(health.shouldRecover(true));
    // Subsequent fallback backs off recovery threshold to 128 clean presentations.
    for (unsigned i = 0; i < 31; i++) assert(!health.shouldFallBack(false));
    assert(health.shouldFallBack(false));
    for (unsigned i = 0; i < 127; i++) assert(!health.shouldRecover(true));
    assert(health.shouldRecover(true));
    // Explicit reset (e.g. after a live modeset) restores initial 64-frame recovery streak.
    health.reset();
    for (unsigned i = 0; i < 63; i++) assert(!health.shouldRecover(true));
    assert(health.shouldRecover(true));
    using rn_dcn_scanout::nextVBlankDeadline;
    assert(nextVBlankDeadline(100, 0, 16, 1, 2) == 101);
    assert(nextVBlankDeadline(100, 100, 16, 1, 2) == 117);
    assert(nextVBlankDeadline(100, 100, 16, 15, 2) == 115);
    assert(nextVBlankDeadline(100, 98, 16, 10, 2) == 112);
    assert(nextVBlankDeadline(112, 100, 16, 0, 2) == 128);
    assert(nextVBlankDeadline(120, 100, 16, 0, 2) == 136);
    using rn_dcn_scanout::isFullSurfaceDirectEligible;
    using rn_dcn_scanout::validAcquireDims;
    assert(isFullSurfaceDirectEligible(1920, 1080, 0, 0, 1920, 1080, 1920, 1080));
    assert(isFullSurfaceDirectEligible(3200, 1800, 0, 0, 3200, 1800, 1920, 1080));
    assert(!isFullSurfaceDirectEligible(8192, 4320, 0, 0, 1920, 1080, 1920, 1080));
    assert(!isFullSurfaceDirectEligible(3840, 2160, 100, 0, 3740, 2160, 1920, 1080));
    assert(!isFullSurfaceDirectEligible(0, 1080, 0, 0, 0, 1080, 1920, 1080));
    assert(validAcquireDims(1920, 1080));
    assert(validAcquireDims(3200, 1800));
    assert(validAcquireDims(7680, 4320));
    assert(!validAcquireDims(32, 32));
    assert(!validAcquireDims(20000, 1080));
    std::puts("DCN scanout queue: destination, seed, exclusive slot, GPU completion and stale lease checks passed");
}
