// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors

// Host tests for compat/include/rn/wait.h: a register that never answers, one that answers late, and a card that is gone.
#include <rn/wait.h>

static int failures;
static void check(const char *what, bool ok) { if (!ok) { printf("FAIL %s\n", what); failures++; } }

struct FakeClock {
    static uint64_t now, step;
    static uint64_t nowNs() { return now; }
    static void pause() { now += step; }
};
uint64_t FakeClock::now, FakeClock::step;

static constexpr uint64_t kMs = 1000000;
static void reset(uint64_t step) { FakeClock::now = 5 * kMs; FakeClock::step = step; }

int main() {
    uint32_t reads = 0;
    reset(kMs);
    const auto never = rn::waitBits<FakeClock>(100, [&] { reads++; return 0u; }, 1u << 16, 1u << 16);
    check("a register that never answers times out", never.error() == kIOReturnTimeout);
    check("at the deadline, not after a number of polls", FakeClock::now == 105 * kMs && reads == 101);

    reset(kMs);
    const auto late = rn::waitBits<FakeClock>(100, [] { return FakeClock::now >= 45 * kMs ? 0x10007u : 7u; }, 1u << 16, 1u << 16);
    check("a late answer comes back whole", late && late.value() == 0x10007u && FakeClock::now == 45 * kMs);

    reset(5000 * kMs);                             // the thread was away far past the end while the bit came up
    const auto preempted = rn::waitBits<FakeClock>(10, [] { return FakeClock::now > 5 * kMs ? 1u : 0u; }, 1u, 1u);
    check("a thread that was away looks once more", static_cast<bool>(preempted));

    // The two shapes a dead card used to pass: a bit that has to be set, and a value that has to change.
    reads = 0;
    reset(kMs);
    const auto set = rn::waitBits<FakeClock>(100, [&] { reads++; return 0xffffffffu; }, 1u << 16, 1u << 16);
    check("all ones is a missing device, not a set bit", set.error() == kIOReturnNoDevice && reads == 1);
    const auto changed = rn::waitUntil<FakeClock>(100, [] { return 0xffffffffu; }, [](uint32_t v) { return v != 0; });
    check("all ones is a missing device, not a sign of life", changed.error() == kIOReturnNoDevice);
    const auto dies = rn::waitBits<FakeClock>(100, [] { return FakeClock::now >= 45 * kMs ? 0xffffffffu : 1u; }, 1u, 0);
    check("a card that goes away ends the wait then", dies.error() == kIOReturnNoDevice && FakeClock::now == 45 * kMs);

    reads = 0;
    reset(kMs);
    const auto zero = rn::waitBits<FakeClock>(0, [&] { reads++; return 0u; }, 1u, 1u);
    check("no time still means one look", zero.error() == kIOReturnTimeout && reads == 1);

    if (failures) return 1;
    printf("wait tests passed\n");
    return 0;
}
