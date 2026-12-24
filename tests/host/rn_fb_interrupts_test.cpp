// The interrupt table of the framebuffer kext: every registration keeps its own handle, its removal and state
// changes reach only that registration, and a handle of a slot that was given out again is stale. The bug this
// fixes is that the second registration of a type used to replace the first, so IOFramebuffer::handleVBL was
// never called and the shared memory of the framebuffer kept vblCount 0.

#include "rn_fb_interrupts.h"

#include <cstdint>
#include <cstdio>

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        failures++;
    }
}

static void procA(void *target, void *ref) { (void)target; (void)ref; }
static void procB(void *target, void *ref) { (void)target; (void)ref; }

int main() {
    using Proc = void (*)(void *, void *);
    using Table = rn_fb::InterruptTable<Proc, void *>;
    const uint32_t vbl = 0x76626c20;      // 'vbl '
    const uint32_t dci = 0x64636920;      // 'dci '
    int ta, tb, ra, rb;
    void *targetA = &ta, *targetB = &tb, *refA = &ra, *refB = &rb;

    {   // two registrations of the same type must both survive: that was the bug
        Table t;
        void *h1 = t.add(vbl, procA, targetA, refA);
        void *h2 = t.add(vbl, procB, targetB, refB);
        check(h1 && h2 && h1 != h2, "two registrations of one type get distinct handles");
        Table::Entry out[Table::kCapacity];
        const unsigned n = t.snapshot(vbl, out);
        check(n == 2, "the snapshot returns both registrations");
        bool sawA = false, sawB = false;
        for (unsigned i = 0; i < n; i++) {
            sawA |= out[i].proc == procA && out[i].target == targetA && out[i].ref == refA && out[i].enabled;
            sawB |= out[i].proc == procB && out[i].target == targetB && out[i].ref == refB && out[i].enabled;
        }
        check(sawA, "the first registration keeps its own procedure, target and ref");
        check(sawB, "the second registration keeps its own procedure, target and ref");
        check(t.count(vbl) == 2 && t.enabledCount(vbl) == 2, "both start enabled");

        check(t.remove(h1), "the first registration is removed");
        check(t.count(vbl) == 1, "one registration remains");
        check(t.snapshot(vbl, out) == 1 && out[0].proc == procB && out[0].target == targetB && out[0].ref == refB,
              "the second registration is the one left");
        check(!t.remove(h1), "removing the same handle twice fails");
    }

    {   // a handle of a slot that was removed and given out again is stale
        Table t;
        void *h1 = t.add(vbl, procA, targetA, refA);
        check(t.remove(h1), "the registration is removed");
        void *h2 = t.add(vbl, procB, targetB, refB);
        check(h2 && h2 != h1, "the reused slot gets a new handle");
        check(!t.remove(h1) && !t.setEnabled(h1, false), "the stale handle is rejected");
        Table::Entry out[Table::kCapacity];
        check(t.snapshot(vbl, out) == 1 && out[0].proc == procB && out[0].enabled,
              "the new registration survives the stale handle");
    }

    {   // the enabled state belongs to the registration, not to the type
        Table t;
        void *h = t.add(vbl, procA, targetA, refA);
        check(t.setEnabled(h, false), "the state of a known handle is set");
        Table::Entry out[Table::kCapacity];
        check(t.snapshot(vbl, out) == 1 && !out[0].enabled, "the snapshot shows the disabled state");
        check(t.count(vbl) == 1 && t.enabledCount(vbl) == 0, "count ignores the state, enabledCount does not");
        check(t.setEnabled(h, true) && t.enabledCount(vbl) == 1, "it can be enabled again");
    }

    {   // the types do not see each other
        Table t;
        void *hv = t.add(vbl, procA, targetA, refA);
        void *hd = t.add(dci, procB, targetB, refB);
        check(hv && hd, "both types register");
        check(t.count(vbl) == 1 && t.count(dci) == 1, "each type counts its own");
        Table::Entry out[Table::kCapacity];
        check(t.snapshot(vbl, out) == 1 && out[0].proc == procA,
              "the vbl snapshot ignores the connect registration");
        check(t.snapshot(dci, out) == 1 && out[0].proc == procB,
              "the connect snapshot ignores the vbl registration");
    }

    {   // a null procedure and a full table; one procedure under different types fills it
        using Small = rn_fb::InterruptTable<Proc, void *, 4>;
        Small s;
        check(s.add(vbl, nullptr, targetA, refA) == nullptr, "a null procedure is refused");
        const uint32_t types[4] = {vbl, dci, 0x68626c20, 0x6672616d};   // 'vbl ', 'dci ', 'hbl ', 'fram '
        void *hs[4];
        for (unsigned i = 0; i < 4; i++) hs[i] = s.add(types[i], procA, targetA, refA);
        check(hs[0] && hs[1] && hs[2] && hs[3], "four registrations fill the table");
        check(s.add(0x63686e67, procA, targetA, refA) == nullptr, "a full table refuses another");   // 'chng '
        check(s.remove(hs[0]), "a registration is removed");
        check(s.add(types[0], procA, targetA, refA) != nullptr, "there is room again after a remove");
    }

    {   // handles that were never given out
        Table t;
        void *h = t.add(vbl, procA, targetA, refA);
        check(!t.remove(nullptr), "a null handle is refused");
        check(!t.setEnabled(nullptr, false), "a null handle cannot be enabled or disabled");
        void *bogus = reinterpret_cast<void *>(static_cast<uintptr_t>(0x1234));
        check(!t.remove(bogus), "an unknown handle is refused");
        check(!t.setEnabled(bogus, true), "an unknown handle cannot be enabled");
        check(t.remove(h), "the real handle still works");
    }

    {   // a new registration of the same procedure takes the place of the older one
        Table t;
        void *h1 = t.add(vbl, procA, targetA, refA);
        check(t.setEnabled(h1, false), "the first registration is disabled");
        void *h2 = t.add(vbl, procA, targetB, refB);
        check(h2 && h2 != h1, "the same procedure again gets a new handle");
        check(t.count(vbl) == 1 && t.enabledCount(vbl) == 1, "the replacement keeps one registration, enabled");
        Table::Entry out[Table::kCapacity];
        check(t.snapshot(vbl, out) == 1 && out[0].proc == procA && out[0].target == targetB && out[0].ref == refB && out[0].enabled,
              "the snapshot shows the new target and ref, enabled");
        check(!t.remove(h1) && !t.setEnabled(h1, false), "the old handle is stale");
        check(t.remove(h2), "the new handle is accepted");
    }

    {   // the same procedure under two types is two registrations
        Table t;
        void *hv = t.add(vbl, procA, targetA, refA);
        void *hd = t.add(dci, procA, targetB, refB);
        check(hv && hd && hv != hd, "the same procedure under two types gives two registrations");
        check(t.count(vbl) == 1 && t.count(dci) == 1, "each type counts its own");
        Table::Entry out[Table::kCapacity];
        check(t.snapshot(vbl, out) == 1 && out[0].target == targetA, "the vbl registration kept its own target");
        check(t.snapshot(dci, out) == 1 && out[0].target == targetB, "the connect registration kept its own target");
    }

    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("rn_fb_interrupts_test: ok\n");
    return 0;
}
