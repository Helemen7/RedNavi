// SPDX-License-Identifier: BSD-3-Clause
// Host test of the GFXCLK governor decision logic (RedNavi/smu13_governor.h).
#include "smu13_governor.h"
#include <stdio.h>
#include <string.h>

using namespace rn_smu_governor;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static Sample tick(uint32_t submits, uint32_t busyPct, uint32_t temp = 0) {
    Sample x;
    x.dtNs = 20000000;
    x.busyNs = x.dtNs / 100 * busyPct;
    x.submits = submits;
    x.completions = submits;
    x.hotspotTempC = temp;
    return x;
}

static State make() {
    State s;
    Config c;
    c.startEnabled = true;
    init(s, c);
    return s;
}

static void testTiers() {
    State s = make();
    CHECK(s.tierCount >= 3);
    CHECK(s.tiers[0] == 500);
    CHECK(s.tiers[s.tierCount - 1] == 2675);
    for (uint32_t i = 1; i < s.tierCount; i++) CHECK(s.tiers[i] > s.tiers[i - 1]);
    // A range the card does not have is clamped.
    Config c; c.startEnabled = true; c.hwMinMhz = 500; c.hwMaxMhz = 2675; c.floorMhz = 100; c.ceilMhz = 9000;
    State t; init(t, c);
    CHECK(t.floorMhz == 500 && t.ceilMhz == 2675);
    // Garbage hardware limits fall back.
    Config g; g.hwMinMhz = 5; g.hwMaxMhz = 99999;
    State u; init(u, g);
    CHECK(u.hwMinMhz == kFallbackHwMinMhz && u.hwMaxMhz == kFallbackHwMaxMhz);
}

static void testDisabled() {
    State s; Config c; init(s, c);
    Decision d = step(s, tick(10, 100));
    CHECK(!d.shouldApply);
    configure(s, true, 0, 0);
    d = step(s, tick(10, 100));
    CHECK(d.shouldApply);
}

static void testClimbAndDescend() {
    State s = make();
    Decision d = step(s, tick(8, 90));
    CHECK(d.newTier == s.tierCount - 1 || s.tiers[d.newTier] >= kHotTierMhz || s.tiers[d.newTier] >= kInteractiveDesktopMhz);
    // Sustained heavy load reaches the top within a few ticks (hot tiers need kHotUpHoldTicks).
    for (int i = 0; i < 6; i++) d = step(s, tick(8, 95));
    CHECK(s.currentTier == s.tierCount - 1);
    CHECK(d.targetMaxMhz == 2675);
    // Idle steps down, not at once.
    d = step(s, tick(0, 0));
    CHECK(s.currentTier == s.tierCount - 1);
    for (int i = 0; i < 400; i++) step(s, tick(0, 0));
    CHECK(s.currentTier == 0);
}

static void testBurstWake() {
    State s = make();
    s.currentTier = 0;
    CHECK(needsSubmitWake(s));
    Decision d = step(s, tick(2, 12));
    CHECK(s.tiers[s.currentTier] >= kInteractiveDesktopMhz);
    CHECK(d.targetMinMhz >= s.tiers[s.currentTier - 1]);   // floor under the clock between frames
    CHECK(d.targetMinMhz <= d.targetMaxMhz);
    CHECK(!needsSubmitWake(s));
}

static void testNoCapBelowDesktop() {
    // Frames keep coming at 100 Hz (two submits per tick): the tier does not fall below desktop speed.
    State s = make();
    step(s, tick(2, 12));
    for (int i = 0; i < 500; i++) step(s, tick(2, 12));
    CHECK(s.tiers[s.currentTier] >= kInteractiveDesktopMhz);
}

static void testThermal() {
    State s = make();
    for (int i = 0; i < 8; i++) step(s, tick(8, 95));
    CHECK(s.currentTier == s.tierCount - 1);
    // Emergency drops a tier per tick.
    uint32_t before = s.currentTier;
    step(s, tick(8, 95, 95));
    CHECK(s.currentTier == before - 1);
    // Hot blocked: no climb into the hot tiers.
    State h = make();
    for (int i = 0; i < 20; i++) step(h, tick(8, 95, kThermalHotBlockC));
    CHECK(h.tiers[h.currentTier] < kHotTierMhz);
    // Limits from a PPTable hotspot limit of 110 C.
    ThermalLimits t = deriveThermalLimits(110, 90);
    CHECK(t.fromPptable && t.emergencyC == 105 && t.stepDownC == 100 && t.hotBlockC == 95);
    CHECK(thermalLimitsOrdered(t));
    ThermalLimits bad = deriveThermalLimits(30, 0);
    CHECK(!bad.fromPptable && bad.hotBlockC == kThermalHotBlockC);
    State s2 = make();
    CHECK(setThermalLimits(s2, t));
    ThermalLimits unordered; unordered.hotBlockC = 90; unordered.stepDownC = 80;
    CHECK(!setThermalLimits(s2, unordered));
}

static void testThermalOnlyCap() {
    State s; Config c; c.startEnabled = true; c.thermalOnlyCap = true; init(s, c);
    Decision d = step(s, tick(0, 0));
    CHECK(d.targetMaxMhz == s.ceilMhz);
    CHECK(!needsSubmitWake(s));
    d = step(s, tick(8, 95, kThermalHotBlockC));
    CHECK(d.targetMaxMhz < s.ceilMhz);
}

static void testApplyBookkeeping() {
    State s = make();
    Decision d = step(s, tick(8, 95));
    CHECK(d.shouldApply && d.syncSoftMin);
    recordApplyResult(s, true, d.targetMaxMhz, true, d.targetMinMhz);
    d = step(s, tick(8, 95));
    CHECK(d.shouldApply == (d.targetMaxMhz != s.appliedMaxMhz || d.targetMinMhz != s.appliedMinMhz));
    recordApplyResult(s, false, 0, false, 0);
    CHECK(s.smuErrors == 1);
}

static void testBusyFallback() {
    Sample x; x.dtNs = 20000000; x.submits = 3; x.completions = 0; x.submitDwords = 50000;
    CHECK(detail::busyPercent(x) == 90);
    x.submitDwords = 100;
    CHECK(detail::busyPercent(x) == 0);
}

static void testLoadMeter() {
    LoadMeter m;
    m.onSubmit(100); m.onSubmit(100);
    Sample x = m.drain(1000000000ull, 0);
    CHECK(x.submits == 2 && x.submitDwords == 200);
    CHECK(x.busyNs == 0);                      // came and went inside the tick
    CHECK(x.completions == 2);
    m.onSubmit(10);
    x = m.drain(1020000000ull, 1);             // still outstanding at the end
    CHECK(x.busyNs == x.dtNs / 2 && x.completions == 0);
    x = m.drain(1040000000ull, 1);
    CHECK(x.busyNs == x.dtNs);
    x = m.drain(1060000000ull, 0);
    CHECK(x.completions == 1);
}

struct Log { uint32_t msg[4]; uint32_t arg[4]; int n; int failAt; };
static int fakeSend(void *ctx, uint32_t msg, uint32_t arg) {
    Log *l = static_cast<Log *>(ctx);
    int i = l->n++;
    if (i < 4) { l->msg[i] = msg; l->arg[i] = arg; }
    return i == l->failAt ? -110 : 0;
}

static void testSoftRange() {
    Log l = {}; l.failAt = -1;
    SoftLimitTransport tx; tx.ctx = &l; tx.send = fakeSend; tx.timeoutRc = -110;
    SoftRangeResult r = setGfxSoftRange(tx, 1500, 2675, 500, 2675, 500, 1500);
    CHECK(!r.invalid && !r.timedOut && l.n == 2);
    CHECK(l.msg[0] == kMsgSetSoftMaxByFreq && l.arg[0] == 2675);
    CHECK(l.msg[1] == kMsgSetSoftMinByFreq && l.arg[1] == 1500);
    CHECK(r.appliedMinMhz == 1500 && r.appliedMaxMhz == 2675);
    // Lowering the maximum under the current minimum: minimum first.
    l = Log(); l.failAt = -1;
    r = setGfxSoftRange(tx, 500, 800, 500, 2675, 1500, 2675);
    CHECK(l.msg[0] == kMsgSetSoftMinByFreq && l.msg[1] == kMsgSetSoftMaxByFreq);
    // Clamp.
    l = Log(); l.failAt = -1;
    r = setGfxSoftRange(tx, 100, 9000, 500, 2675, 0, 0);
    CHECK(r.appliedMinMhz == 500 && r.appliedMaxMhz == 2675);
    // Timeout stops after the first message.
    l = Log(); l.failAt = 0;
    r = setGfxSoftRange(tx, 500, 2675, 500, 2675, 0, 0);
    CHECK(r.timedOut && l.n == 1);
    // Min above max is refused without a message.
    l = Log(); l.failAt = -1;
    r = setGfxSoftRange(tx, 2000, 1000, 500, 2675, 0, 0);
    CHECK(r.invalid && l.n == 0);
}

int main() {
    testTiers(); testDisabled(); testClimbAndDescend(); testBurstWake(); testNoCapBelowDesktop();
    testThermal(); testThermalOnlyCap(); testApplyBookkeeping(); testBusyFallback(); testLoadMeter(); testSoftRange();
    if (failures) { printf("%d failures\n", failures); return 1; }
    printf("smu13_governor_test: ok\n");
    return 0;
}
