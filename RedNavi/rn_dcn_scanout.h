#pragma once
#include <stdint.h>

namespace rn_dcn_scanout {

// Surface numbers 1 to kMaxSlots name the reserved VRAM buffers. Surface 0 is
// owned by the framebuffer. The caller serializes changes with DCN flips.
//
// With the flip of the display not waited for (Phase 3), two of our surfaces can
// belong to the display at the same time: the one it scans out now and the one
// latched for the next vertical blank. The caller passes them as a mask of busy
// surfaces (bit s for surface s), and a third surface is what keeps the renderer
// from waiting for either of them.
class Queue {
public:
    static constexpr unsigned kMaxSlots = 3;

private:
    static constexpr unsigned kDestinations = 32;
    struct Slot {
        uint32_t id, seed;
        uint64_t token;
        bool complete;
        uint32_t fenceOwner;
        uint32_t fenceSeq;
    };
    Slot slots[kMaxSlots] {};
    unsigned count = 2;
    uint32_t known[kDestinations] {};
    uint64_t knownTick[kDestinations] {};
    uint64_t nextKnownTick = 0;
    uint64_t nextToken = 0;
    uint32_t presentedId = 0;
    uint32_t presentedSeed = 0;
    uint32_t presentedSurface = 0;

public:
    // How many surfaces exist (1 to kMaxSlots). Leases on a surface that no
    // longer exists are dropped.
    void setCount(unsigned n) {
        if (n < 1) n = 1;
        if (n > kMaxSlots) n = kMaxSlots;
        for (unsigned i = n; i < kMaxSlots; i++) slots[i] = {};
        if (presentedSurface > n) presentedSurface = 0;
        count = n;
    }
    unsigned slotCount() const { return count; }

    void observe(uint32_t id) {
        if (!id) return;
        unsigned victim = 0;
        uint64_t oldest = UINT64_MAX;
        for (unsigned i = 0; i < kDestinations; i++) {
            if (known[i] == id) {
                knownTick[i] = ++nextKnownTick;
                return;
            }
            if (known[i] == 0) {
                known[i] = id;
                knownTick[i] = ++nextKnownTick;
                return;
            }
            if (knownTick[i] < oldest) {
                oldest = knownTick[i];
                victim = i;
            }
        }
        known[victim] = id;
        knownTick[victim] = ++nextKnownTick;
    }
    bool knows(uint32_t id) const {
        if (id)
            for (uint32_t value : known) if (value == id) return true;
        return false;
    }

    // busy: bit s set when surface s belongs to the display (scanned out now or
    // latched for the next vertical blank) and must not be written.
    uint32_t acquire(uint32_t id, uint32_t busy, uint64_t &token) {
        // A new render may change the pixels even if its lease is refused.
        if (presentedId == id) presentedSurface = 0;
        bool found = false;
        if (id) {
            for (unsigned i = 0; i < kDestinations; i++) {
                if (known[i] == id) {
                    knownTick[i] = ++nextKnownTick;
                    found = true;
                    break;
                }
            }
        }
        if (!found) return 0;
        // A completed but superseded frame can be evicted. An in-flight
        // transfer and a surface the display owns are never available for reuse.
        unsigned best = kMaxSlots;
        for (unsigned i = 0; i < count; i++) {
            if ((busy & (1u << (i + 1))) || (slots[i].token && !slots[i].complete)) continue;
            if (best == kMaxSlots || slots[i].token < slots[best].token) best = i;
        }
        if (best == kMaxSlots) return 0;
        token = ++nextToken;
        if (!token) token = ++nextToken;
        slots[best] = {id, 0, token, false, 0, 0};
        return best + 1;
    }

    bool finish(uint32_t surface, uint64_t token, uint32_t seed, bool success) {
        if (surface < 1 || surface > count || !token) return false;
        Slot &slot = slots[surface - 1];
        if (slot.token != token || slot.complete) return false;
        if (success) {
            slot.seed = seed;
            slot.complete = true;
            slot.fenceOwner = 0;
            slot.fenceSeq = 0;
        } else {
            slot = {};
        }
        return true;
    }

    // Mark a scanout lease as submitted on the GPU with hardware fence
    // (fenceOwner, fenceSeq). The display may arm a flip for this surface and
    // latch it once the EOP fence is reached without blocking the compositor.
    bool finishPending(uint32_t surface, uint64_t token, uint32_t seed,
                       uint32_t fenceOwner, uint32_t fenceSeq) {
        if (surface < 1 || surface > count || !token || !fenceOwner || !fenceSeq) return false;
        Slot &slot = slots[surface - 1];
        if (slot.token != token || slot.complete) return false;
        slot.seed = seed;
        slot.complete = true;
        slot.fenceOwner = fenceOwner;
        slot.fenceSeq = fenceSeq;
        return true;
    }

    // Returns true and writes (owner, seq) when `surface` holds a pending GPU fence.
    bool slotFence(uint32_t surface, uint32_t &owner, uint32_t &seq) const {
        owner = 0;
        seq = 0;
        if (surface < 1 || surface > count) return false;
        const Slot &slot = slots[surface - 1];
        if (!slot.complete || !slot.fenceSeq) return false;
        owner = slot.fenceOwner;
        seq = slot.fenceSeq;
        return true;
    }

    uint32_t take(uint32_t id, uint32_t seed, uint32_t *outFenceOwner = nullptr, uint32_t *outFenceSeq = nullptr) {
        if (outFenceOwner) *outFenceOwner = 0;
        if (outFenceSeq) *outFenceSeq = 0;
        observe(id);
        if (!id) return 0;
        uint32_t best = 0;
        for (unsigned i = 0; i < count; i++) {
            const Slot &slot = slots[i];
            if (slot.complete && slot.id == id && slot.seed == seed &&
                (!best || slot.token > slots[best - 1].token))
                best = i + 1;
        }
        if (best) {
            if (outFenceOwner) *outFenceOwner = slots[best - 1].fenceOwner;
            if (outFenceSeq) *outFenceSeq = slots[best - 1].fenceSeq;
            const uint64_t consumed = slots[best - 1].token;
            // CoreDisplay can present another IOSurface out of lease order.
            // Retire only older completed copies of this destination.
            for (unsigned i = 0; i < count; i++)
                if (slots[i].complete && slots[i].id == id && slots[i].token <= consumed) slots[i] = {};
        }
        return best;
    }

    void didPresent(uint32_t id, uint32_t seed, uint32_t surface) {
        presentedId = id;
        presentedSeed = seed;
        presentedSurface = surface;
    }

    bool alreadyPresented(uint32_t id, uint32_t seed, uint32_t target) const {
        if (!target || target != presentedSurface || id != presentedId || seed != presentedSeed) return false;
        for (const Slot &slot : slots) if (slot.token && slot.id == id) return false;
        return true;
    }

    void clear() {
        for (Slot &slot : slots) slot = {};
        for (uint32_t &id : known) id = 0;
        for (uint64_t &t : knownTick) t = 0;
        nextKnownTick = 0;
        presentedSurface = 0;
    }
};

struct ArmedFlip {
    bool valid = false;
    uint32_t surface = 0;
    uint32_t id = 0;
    uint32_t seed = 0;
    uint32_t fenceOwner = 0;
    uint32_t fenceSeq = 0;
};

// What the display owns, worked out from the registers of the HUBP (Phase 3).
// inUse is the surface whose address is the earliest in use (0 when it is the
// system's surface or unknown); pending is the surface last written when the
// flip of it is not yet confirmed; armed is a surface waiting on GPU EOP before
// its flip address is written. Returns the busy mask for Queue::acquire.
inline uint32_t busyMask(uint32_t inUse, uint32_t pending, uint32_t armed = 0) {
    uint32_t mask = 0;
    if (inUse) mask |= 1u << inUse;
    if (pending) mask |= 1u << pending;
    if (armed) mask |= 1u << armed;
    return mask;
}

// A known GPU destination may have stale host pixels after skipped readback.
// Hold only while a reserved scanout surface is still owned by the display.
inline bool holdLastFrame(bool knownDestination, uint32_t target) {
    return knownDestination && target >= 1 && target <= Queue::kMaxSlots;
}

// True when the presented IOSurface represents the full display surface
// (either 1:1 native or full-surface HiDPI scaling with no sub-rectangle crop).
inline bool isFullSurfaceDirectEligible(uint32_t sw, uint32_t sh,
                                        uint64_t sx, uint64_t sy, uint64_t rw, uint64_t rh,
                                        uint64_t dstW, uint64_t dstH) {
    if (!sw || !sh || !dstW || !dstH) return false;
    if (sw == dstW && sh == dstH) return true;
    return sx == 0 && sy == 0 && rw == sw && rh == sh;
}

// Sanity bounds for RN_UC_DCN_ACQUIRE source IOSurface dimensions when the
// Metal driver scales or converts on the GPU into the active DCN surface.
inline bool validAcquireDims(uint32_t w, uint32_t h) {
    return w >= 64u && h >= 64u && w <= 16384u && h <= 16384u;
}

class AsyncHealth {
    static constexpr unsigned kWindow = 32;
    static constexpr unsigned kInitialRecoverStreak = 64;
    static constexpr unsigned kMaxRecoverStreak = 512;
    unsigned attempts = 0;
    unsigned misses = 0;
    unsigned cleanStreak = 0;
    unsigned recoverThreshold = kInitialRecoverStreak;
public:
    void reset() {
        attempts = 0;
        misses = 0;
        cleanStreak = 0;
        recoverThreshold = kInitialRecoverStreak;
    }
    // Count display transactions. Requests for intermediate render targets
    // often fail because those IOSurfaces are never shown.
    bool shouldFallBack(bool presented) {
        if (!presented) misses++;
        if (++attempts < kWindow) return false;
        const bool copyingOften = misses >= kWindow / 2;
        attempts = 0;
        misses = 0;
        if (copyingOften) cleanStreak = 0;
        return copyingOften;
    }
    // While in synchronous fallback, a sustained run of clean direct
    // presentations confirms the transient burst (such as a modeset or
    // session transition) has settled and async flips can safely resume.
    // Repeated fallbacks back off the required streak (64..512).
    bool shouldRecover(bool presented) {
        if (!presented) {
            cleanStreak = 0;
            return false;
        }
        if (++cleanStreak < recoverThreshold) return false;
        cleanStreak = 0;
        attempts = 0;
        misses = 0;
        if (recoverThreshold < kMaxRecoverStreak) {
            recoverThreshold *= 2;
            if (recoverThreshold > kMaxRecoverStreak) recoverThreshold = kMaxRecoverStreak;
        }
        return true;
    }
};

// All times use the caller's clock units. Once a timer has fired, a nearby
// measured blank can be the edge it just reported. Schedule the following edge.
inline uint64_t nextVBlankDeadline(uint64_t now, uint64_t previous, uint64_t period,
                                  uint64_t measuredDelay, uint64_t correction) {
    const uint64_t nominal = previous ? previous + period : now + period;
    const uint64_t halfPeriod = period / 2;
    if (!measuredDelay) return nominal > now + halfPeriod ? nominal : now + period;
    const uint64_t measured = now + measuredDelay +
        (previous && measuredDelay < halfPeriod ? period : 0);
    if (!previous || nominal <= now + halfPeriod ||
        nominal > measured + halfPeriod || measured > nominal + halfPeriod)
        return measured;
    if (measured + correction < nominal) return nominal - correction;
    if (measured > nominal + correction) return nominal + correction;
    return measured;
}

}
