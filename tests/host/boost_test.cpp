// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// RedNavi/rn_boost.h: which loads raise the clock, how fast, and that it is let go again.
#include "rn_boost.h"
#include <cstdio>
#include <cstdlib>

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
using namespace rn_boost;

struct Run { int first = -1, switches = 0, boosted = 0; Boost b; };

// `busyAt(us)` over `ms` milliseconds, one sample each, as the kext does it: a change is taken at once.
template <class F> static Run run(int ms, F busyAt, Boost b = {}) {
    Run r; r.b = b;
    for (int t = 0; t < ms; t++) {
        const uint64_t now = static_cast<uint64_t>(t + 1000) * 1000000ull;
        const Profile want = r.b.sample(busyAt(t * 1000L), now);
        if ((want == Profile::Compute) != r.b.on) { r.b.sent(want, now); r.switches++; if (r.b.on && r.first < 0) r.first = t; }
        r.boosted += r.b.on;
    }
    return r;
}

int main() {
    Run r = run(1000, [](long) { return true; });                                  // full load
    CHECK(r.first == 7 && r.switches == 1);
    r = run(1000, [](long us) { return us % 6944 < 1000; });                       // a desktop at 144 Hz, 1 ms a frame
    CHECK(r.boosted == 0);
    r = run(5000, [](long us) { return us % 6944 < 3500; });                       // an application at 144 Hz, half the time
    CHECK(r.boosted == 0);
    r = run(5000, [](long us) { return us % 6944 < 5600; });                       // and four fifths of it
    CHECK(r.boosted == 0);
    r = run(5000, [](long us) { return us % 16667 < 12000; });                     // a game at 60 fps that needs 12 ms: on, and not switched every frame
    CHECK(r.first >= 0 && r.first < 10 && r.switches == 1);
    r = run(1000, [](long us) { return us < 50000; });                             // one burst of 50 ms, then nothing
    CHECK(r.switches == 2 && !r.b.on && r.boosted > 300 && r.boosted < 360 && r.b.done());
    // Too much for the automatic clock at 144 Hz and easy at the high one: held longer and longer, and a later burst starts again with the short hold.
    Boost game; int switches = 0;
    for (int ms = 1; ms < 60000; ms++) {
        const uint64_t now = static_cast<uint64_t>(ms) * 1000000ull;
        const Profile want = game.sample(game.on ? ms % 7 < 4 : true, now);
        if ((want == Profile::Compute) != game.on) { game.sent(want, now); switches++; }
    }
    CHECK(switches < 40 && game.holdNs == kHoldMaxNs);
    game.sent(Profile::Automatic, 70000000000ull); game.sent(Profile::Compute, 71000000000ull);
    CHECK(game.holdNs == kHoldNs);
    Boost idle; (void)idle.sample(true, 1); CHECK(!idle.done());
    (void)idle.sample(false, 2); CHECK(!idle.done());
    (void)idle.sample(false, 3); CHECK(idle.done());
    printf("boost: all passed\n");
}
