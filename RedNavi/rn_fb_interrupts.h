// The interrupt registrations of the framebuffer kext (RedNaviFB). IOFramebuffer::registerForInterruptType can be
// called by more than one client for the same interrupt type - the family itself installs a vertical blank
// procedure when it opens the framebuffer, and the accelerator's display pipe installs another - so the kext keeps
// a small table of registrations instead of the single slot an earlier version had, in which the second
// registration silently replaced the first. Registrations of different procedures coexist; a new registration of a
// procedure that already has one takes its place, because the display pipe is rebuilt on display changes and there
// is no evidence it unregisters its procedure before it goes away - without the replacement a dead pipe would leave
// an entry whose target is freed, and enough of them would fill the table. Pure data, no kernel includes: the kext
// guards the table with its own lock, the host test (tests/host/rn_fb_interrupts_test.cpp) checks the rules.

#ifndef RN_FB_INTERRUPTS_H
#define RN_FB_INTERRUPTS_H

#include <stdint.h>

namespace rn_fb {

// A handle is (generation << 8) | (slot index + 1), cast through uintptr_t: never null, because the low byte is
// at least 1. The generation is a per-table counter that every add bumps, and each slot remembers the handle it
// gave out, so the handle of a slot that was removed and given out again does not match the new one.
template <typename Proc, typename Target, unsigned N = 8>
class InterruptTable {
    static_assert(N < 256, "a handle packs the slot index into its low eight bits");

    struct Slot {
        uintptr_t handle;   // 0 while the slot is free
        Proc proc;
        Target target;
        void *ref;
        uint32_t type;
        bool enabled;
    };

    Slot slots[N] {};
    uint32_t generation {0};

    static uintptr_t makeHandle(uint32_t gen, unsigned index) {
        return (static_cast<uintptr_t>(gen) << 8) | static_cast<uintptr_t>(index + 1);
    }

    Slot *find(void *handle) {
        const uintptr_t h = reinterpret_cast<uintptr_t>(handle);
        const unsigned index = static_cast<unsigned>(h & 0xffu);
        if (index == 0 || index > N) return nullptr;
        Slot &slot = slots[index - 1];
        return slot.handle == h ? &slot : nullptr;
    }

public:
    static constexpr unsigned kCapacity = N;

    struct Entry {
        Proc proc;
        Target target;
        void *ref;
        uint32_t type;
        bool enabled;
    };

    // nullptr when proc is null or the table is full; a new registration starts enabled. A registration of a
    // procedure that already has one of the same type takes the older one's slot: new target, new ref, enabled,
    // and a new handle, so the handle of the replaced registration is stale.
    void *add(uint32_t type, Proc proc, Target target, void *ref) {
        if (!proc) return nullptr;
        const uint32_t gen = ++generation;
        for (unsigned i = 0; i < N; i++) {
            Slot &slot = slots[i];
            if (!slot.handle || slot.type != type || slot.proc != proc) continue;
            const uintptr_t h = makeHandle(gen, i);
            slot.handle = h;
            slot.target = target;
            slot.ref = ref;
            slot.enabled = true;
            return reinterpret_cast<void *>(h);
        }
        for (unsigned i = 0; i < N; i++) {
            if (slots[i].handle) continue;
            const uintptr_t h = makeHandle(gen, i);
            slots[i].handle = h;
            slots[i].proc = proc;
            slots[i].target = target;
            slots[i].ref = ref;
            slots[i].type = type;
            slots[i].enabled = true;
            return reinterpret_cast<void *>(h);
        }
        return nullptr;
    }

    // False for a handle that is not (or no longer) registered.
    bool remove(void *handle) {
        Slot *slot = find(handle);
        if (!slot) return false;
        *slot = Slot();
        return true;
    }

    // False for an unknown handle.
    bool setEnabled(void *handle, bool enabled) {
        Slot *slot = find(handle);
        if (!slot) return false;
        slot->enabled = enabled;
        return true;
    }

    unsigned count(uint32_t type) const {
        unsigned n = 0;
        for (const Slot &slot : slots)
            if (slot.handle && slot.type == type) n++;
        return n;
    }

    unsigned enabledCount(uint32_t type) const {
        unsigned n = 0;
        for (const Slot &slot : slots)
            if (slot.handle && slot.type == type && slot.enabled) n++;
        return n;
    }

    // Copies every registration of this type, enabled or not, into out, which has room for kCapacity entries;
    // returns how many were copied.
    unsigned snapshot(uint32_t type, Entry out[N]) const {
        unsigned n = 0;
        for (const Slot &slot : slots) {
            if (!slot.handle || slot.type != type) continue;
            out[n].proc = slot.proc;
            out[n].target = slot.target;
            out[n].ref = slot.ref;
            out[n].type = slot.type;
            out[n].enabled = slot.enabled;
            n++;
        }
        return n;
    }
};

} // namespace rn_fb

#endif
