// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Host tests for RedNavi/hang_recovery.h (the policy of the opt-in ASIC reset). Run with `make test`.
#include "../../RedNavi/hang_recovery.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

using namespace rn_hang;

static void testMethod() {
    CHECK(pickMethod(13, 0, 10) == Method::Mode1Debug);     // the RX 7800 XT
    CHECK(pickMethod(13, 0, 0) == Method::Mode1Debug);
    CHECK(pickMethod(13, 0, 7) == Method::None);            // other MP1 versions use another message and are not ported
    CHECK(pickMethod(13, 0, 8) == Method::None);
    CHECK(pickMethod(14, 0, 10) == Method::None);
    CHECK(pickMethod(0, 0, 0) == Method::None);
}

static void testDecide() {
    State s{true, Method::Mode1Debug, false, 0, 1};
    CHECK(decide(s, 0) == Verdict::QueueResetWorked);       // a queue reset that worked never escalates
    CHECK(decide(s, -5) == Verdict::Escalate);
    State off = s; off.enabled = false;
    CHECK(decide(off, -5) == Verdict::NotEnabled);          // the default boot: behaviour as without this file
    CHECK(decide(off, 0) == Verdict::QueueResetWorked);
    State none = s; none.method = Method::None;
    CHECK(decide(none, -5) == Verdict::NoMethod);
    State lost = s; lost.lost = true;
    CHECK(decide(lost, -5) == Verdict::AlreadyLost);
    State spent = s; spent.resetsDone = 1;
    CHECK(decide(spent, -5) == Verdict::LimitReached);
    spent.maxResets = 2;
    CHECK(decide(spent, -5) == Verdict::Escalate);
}

// A card that comes back after `readyAt` polls (0xffffffff before), with the secure OS reading `sos` until `sosClearAt`.
struct Card {
    uint32_t polls = 0, memAt = 0, pspAt = 0, sosClearAt = 0;
    uint32_t mem() { return polls >= memAt ? 0x2000 : 0xffffffffu; }
    uint32_t psp() { return polls >= pspAt ? kPspBootloaderReady : 0u; }
    uint32_t sos() { return polls >= sosClearAt ? 0u : 0x0136947cu; }
    void tick() { polls++; }
};

static Outcome run(Card &c, uint32_t timeout, uint32_t *waited = nullptr) {
    return waitForAsic([&] { return c.mem(); }, [&] { return c.psp(); }, [&] { return c.sos(); }, [&] { c.tick(); }, timeout, waited);
}

static void testWait() {
    uint32_t w = 0;
    Card back{0, 10, 20, 20};
    CHECK(run(back, 100, &w) == Outcome::Back && w == 20);
    Card silent{0, 1000, 1000, 0};
    CHECK(run(silent, 50) == Outcome::MemsizeTimeout);
    Card noPsp{0, 5, 1000, 0};
    CHECK(run(noPsp, 50) == Outcome::PspTimeout);
    Card ignored{0, 0, 0, 1000};                            // answers and bootloader ready, but the secure OS never stopped: the request was ignored
    CHECK(run(ignored, 50) == Outcome::NotReset);
    // The secure OS check is skipped when the caller did not see it running (reader returns 0).
    Card c{0, 3, 3, 0};
    CHECK(waitForAsic([&] { return c.mem(); }, [&] { return c.psp(); }, [] { return 0u; }, [&] { c.tick(); }, 50) == Outcome::Back);
    CHECK(strcmp(outcomeName(Outcome::NotReset), "not-reset") == 0);
}

static void testNames() {
    CHECK(strcmp(stageName(Stage::Idle), "idle") == 0);
    CHECK(strcmp(stageName(Stage::Done), "done-engines-down") == 0);
    CHECK(sizeof(kCfgRestore) == 9 && kCfgRestore[8] == 0x3c);
    CHECK(kMode1WaitMs == 500);
}

int main() {
    testMethod();
    testDecide();
    testWait();
    testNames();
    if (failures) { printf("%d failures\n", failures); return 1; }
    printf("hang_recovery_test: ok\n");
    return 0;
}
