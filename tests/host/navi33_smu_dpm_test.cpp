// Host unit tests for Navi 33 SMU 13.0.7 DPM policy and UCLK pinning.
#include <assert.h>
#include <vector>

#include "navi33_smu_dpm.h"

namespace {

using namespace rn_navi33::smu_dpm;

struct Call {
    uint32_t msg;
    uint32_t arg;
};

struct MockSmu {
    std::vector<Call> calls;
    uint32_t runningLo = 0x000001ffu;
    uint32_t runningHi = 0x00000201u;
    int runningLoRc = 0;
    int runningHiRc = 0;
    int powerSourceRc = 0;

    uint32_t countRaw[kClkCount] = {2u, 2u, 0x10000004u, 2u};
    int countRc[kClkCount] = {0, 0, 0, 0};
    uint32_t minRaw[kClkCount] = {500u, 400u, 0x80000061u, 300u};
    uint32_t maxRaw[kClkCount] = {2675u, 1200u, 0x80000465u, 1800u};
    int levelRc[kClkCount] = {0, 0, 0, 0};

    uint32_t directUclkMinRaw = 97u;
    int directUclkMinRc = 0;
    uint32_t directUclkMaxRaw = 1125u;
    int directUclkMaxRc = 0;

    int gfxSoftMaxRc = 0;
    int gfxSoftMinRc = 0;
    int uclkSoftMaxRc = 0;
    int uclkSoftMinRc = 0;
    int uclkHardMinRc = 0;

    int failAtCallIndex = -1;
    int failRc = -60;

    static int sendStub(void *ctx, uint32_t msg, uint32_t arg, uint32_t *out, uint32_t *resp) {
        return static_cast<MockSmu *>(ctx)->handle(msg, arg, out, resp);
    }

    int handle(uint32_t msg, uint32_t arg, uint32_t *out, uint32_t *resp) {
        const int idx = static_cast<int>(calls.size());
        calls.push_back({msg, arg});
        if (resp) *resp = 1u;
        if (failAtCallIndex == idx) {
            if (resp) *resp = 0u;
            return failRc;
        }
        switch (msg) {
        case kMsgGetRunningSmuFeaturesLow:
            if (out) *out = runningLo;
            return runningLoRc;
        case kMsgGetRunningSmuFeaturesHigh:
            if (out) *out = runningHi;
            return runningHiRc;
        case kMsgNotifyPowerSource:
            return powerSourceRc;
        case kMsgGetDpmFreqByIndex: {
            const uint32_t clk = (arg >> 16) & 0xffffu;
            const uint32_t lvl = arg & 0xffffu;
            if (clk >= kClkCount) return -22;
            if (lvl == 0xffu) {
                if (out) *out = countRaw[clk];
                return countRc[clk];
            }
            if (levelRc[clk] != 0) return levelRc[clk];
            if (out) *out = (lvl == 0u) ? minRaw[clk] : maxRaw[clk];
            return 0;
        }
        case kMsgGetMaxDpmFreq:
            if (out) *out = directUclkMaxRaw;
            return directUclkMaxRc;
        case kMsgGetMinDpmFreq:
            if (out) *out = directUclkMinRaw;
            return directUclkMinRc;
        case kMsgSetSoftMaxByFreq: {
            const uint32_t clk = (arg >> 16) & 0xffffu;
            return (clk == kClkGfx) ? gfxSoftMaxRc : uclkSoftMaxRc;
        }
        case kMsgSetSoftMinByFreq: {
            const uint32_t clk = (arg >> 16) & 0xffffu;
            return (clk == kClkGfx) ? gfxSoftMinRc : uclkSoftMinRc;
        }
        case kMsgSetHardMinByFreq:
            return uclkHardMinRc;
        default:
            return -95;
        }
    }

    Transport transport() {
        return Transport{this, &MockSmu::sendStub, -60};
    }
};

void testHelpers() {
    assert(encodeClkArg(kClkUclk, 1125u) == ((2u << 16) | 1125u));
    assert(encodeClkArg(kClkUclk, 0xffu) == ((2u << 16) | 0xffu));
    assert(decodeDpmLevelCount(0x10000004u) == 4u);
    assert(decodeDpmLevelCount(0x80000004u) == 4u);
    assert(decodeDpmLevelCount(0xf0000003u) == 3u);
    assert(decodeFreqMhz(0x80000465u) == 1125u);
    assert(!validGfxclkMhz(199u));
    assert(validGfxclkMhz(200u));
    assert(validGfxclkMhz(3200u));
    assert(!validGfxclkMhz(3201u));
    assert(!validUclkMhz(96u));
    assert(validUclkMhz(97u));
    assert(validUclkMhz(1500u));
    assert(!validUclkMhz(1501u));
}

void testPolicyBranches() {
    // 1. Headless no-op
    Config c1{};
    Policy p1 = resolvePolicy(c1);
    assert(!p1.shouldRun && !p1.pinUclk && !p1.pinGfxclk && !p1.queryFeatures && !p1.queryAllClocks);
    MockSmu m1;
    Result r1 = apply(c1, m1.transport());
    assert(m1.calls.empty() && !r1.uclkLockAttempted && !r1.uclkLocked);

    // 2. Display boot auto-lock (queries all 4 clocks so telemetry has full DPM range)
    Config c2{};
    c2.displayActiveBoot = true;
    Policy p2 = resolvePolicy(c2);
    assert(p2.shouldRun && p2.autoPinUclk && p2.pinUclk && p2.queryUclk && p2.queryFeatures && p2.queryAllClocks);

    // 3. Display boot explicit opt-out via uclk_lock=0
    Config c3{};
    c3.displayActiveBoot = true;
    c3.hasUclkLockArg = true;
    c3.uclkLockArg = 0u;
    Policy p3 = resolvePolicy(c3);
    assert(!p3.autoPinUclk && !p3.pinUclk && !p3.shouldRun);
    MockSmu m3;
    (void)apply(c3, m3.transport());
    assert(m3.calls.empty());

    // 4. Headless forced uclk_lock=1
    Config c4{};
    c4.hasUclkLockArg = true;
    c4.uclkLockArg = 1u;
    Policy p4 = resolvePolicy(c4);
    assert(p4.autoPinUclk && p4.pinUclk && p4.shouldRun);

    // 5. Explicit uclk still overrides even when uclk_lock=0
    Config c5{};
    c5.displayActiveBoot = true;
    c5.hasUclkLockArg = true;
    c5.uclkLockArg = 0u;
    c5.uclkReq = 1125u;
    Policy p5 = resolvePolicy(c5);
    assert(!p5.autoPinUclk && p5.explicitUclk && p5.pinUclk && p5.shouldRun);

    // 6. Out-of-bounds uclk/gfxclk ignored cleanly on headless boot
    Config c6{};
    c6.gfxclkReq = 199u;
    c6.uclkReq = 1501u;
    Policy p6 = resolvePolicy(c6);
    assert(!p6.pinGfxclk && !p6.explicitUclk && !p6.shouldRun);

    // 7. smu_dpm=1 enables querying all clocks
    Config c7{};
    c7.dpmQueryRequested = true;
    Policy p7 = resolvePolicy(c7);
    assert(p7.queryAllClocks && p7.queryUclk && p7.queryFeatures && p7.shouldRun && !p7.pinUclk);

    // 8. gfxclkMaxReq enables capGfxclk without pinning min=max
    Config c8{};
    c8.gfxclkMaxReq = 1500u;
    Policy p8 = resolvePolicy(c8);
    assert(p8.capGfxclk && !p8.pinGfxclk && p8.queryAllClocks && p8.queryFeatures && p8.shouldRun);
}

void testDisplayAutoPinNormalSequence() {
    MockSmu smu;
    Config cfg{};
    cfg.displayActiveBoot = true;

    Result res = apply(cfg, smu.transport());
    assert(!res.smuTimedOut);
    assert(res.policy.autoPinUclk);
    assert(res.runningLoRc == 0 && res.runningLo == 0x000001ffu);
    assert(res.runningHiRc == 0 && res.runningHi == 0x00000201u);
    assert(res.powerSourceRc == 0);
    assert(res.clocks[kClkGfx].queried);
    assert(res.clocks[kClkSoc].queried);
    assert(res.clocks[kClkFclk].queried);
    assert(res.clocks[kClkUclk].queried);
    assert(res.clocks[kClkUclk].count == 4u);
    assert(res.clocks[kClkUclk].minMhz == 97u);
    assert(res.clocks[kClkUclk].maxMhz == 1125u);
    assert(!res.uclkMaxFromDirectMsg);
    assert(res.uclkLockAttempted);
    assert(res.uclkLocked);
    assert(!res.uclkLockSkippedNoRange);
    assert(res.uclkRequestMhz == 1125u);
    assert(res.uclkSoftMaxRc == 0 && res.uclkSoftMinRc == 0 && res.uclkHardMinRc == 0);

    // Check exact command sequence (features + power source + 4 clocks * 3 queries + 3 UCLK pin msgs = 18).
    assert(smu.calls.size() == 18u);
    assert(smu.calls[0].msg == kMsgGetRunningSmuFeaturesLow);
    assert(smu.calls[1].msg == kMsgGetRunningSmuFeaturesHigh);
    assert(smu.calls[2].msg == kMsgNotifyPowerSource);
    assert(smu.calls[3].msg == kMsgGetDpmFreqByIndex && smu.calls[3].arg == encodeClkArg(kClkGfx, 0xffu));
    assert(smu.calls[9].msg == kMsgGetDpmFreqByIndex && smu.calls[9].arg == encodeClkArg(kClkUclk, 0xffu));
    assert(smu.calls[10].msg == kMsgGetDpmFreqByIndex && smu.calls[10].arg == encodeClkArg(kClkUclk, 0u));
    assert(smu.calls[11].msg == kMsgGetDpmFreqByIndex && smu.calls[11].arg == encodeClkArg(kClkUclk, 3u));
    assert(smu.calls[15].msg == kMsgSetSoftMaxByFreq && smu.calls[15].arg == encodeClkArg(kClkUclk, 1125u));
    assert(smu.calls[16].msg == kMsgSetSoftMinByFreq && smu.calls[16].arg == encodeClkArg(kClkUclk, 1125u));
    assert(smu.calls[17].msg == kMsgSetHardMinByFreq && smu.calls[17].arg == encodeClkArg(kClkUclk, 1125u));
}

void testDirectMinMaxFallbackAndNoRangeSkip() {
    // 1. GetDpmFreqByIndex fails for UCLK -> fallback to GetMaxDpmFreq / GetMinDpmFreq.
    MockSmu fb;
    fb.countRc[kClkUclk] = -5;
    fb.directUclkMaxRaw = 1125u;
    fb.directUclkMinRaw = 97u;
    Config cfg{};
    cfg.displayActiveBoot = true;

    Result rFb = apply(cfg, fb.transport());
    assert(!rFb.smuTimedOut);
    assert(rFb.clocks[kClkUclk].countRc == -5);
    assert(rFb.uclkMaxFromDirectMsg);
    assert(rFb.clocks[kClkUclk].maxMhz == 1125u);
    assert(rFb.clocks[kClkUclk].minMhz == 97u);
    assert(rFb.uclkLockAttempted && rFb.uclkLocked && rFb.uclkRequestMhz == 1125u);

    // 2. Both indexed and direct queries fail or report 0 -> skip pinning cleanly.
    MockSmu empty;
    empty.countRc[kClkUclk] = -5;
    empty.directUclkMaxRc = -95;
    empty.directUclkMinRc = -95;
    Result rSkip = apply(cfg, empty.transport());
    assert(!rSkip.smuTimedOut);
    assert(rSkip.uclkLockSkippedNoRange);
    assert(!rSkip.uclkLockAttempted && !rSkip.uclkLocked);
    assert(rSkip.uclkRequestMhz == 0u);
    for (const Call &c : empty.calls) {
        assert(c.msg != kMsgSetSoftMaxByFreq && c.msg != kMsgSetSoftMinByFreq && c.msg != kMsgSetHardMinByFreq);
    }
}

void testPartialRejectionsAndTimeouts() {
    Config cfg{};
    cfg.displayActiveBoot = true;

    // 1. HardMin rejected (-95), SoftMax/SoftMin succeed -> locked.
    MockSmu noHard;
    noHard.uclkHardMinRc = -95;
    Result r1 = apply(cfg, noHard.transport());
    assert(!r1.smuTimedOut && r1.uclkLockAttempted && r1.uclkLocked);
    assert(r1.uclkSoftMaxRc == 0 && r1.uclkSoftMinRc == 0 && r1.uclkHardMinRc == -95);

    // 2. Soft rejected (-1), HardMin succeeds -> locked.
    MockSmu noSoft;
    noSoft.uclkSoftMaxRc = -1;
    noSoft.uclkSoftMinRc = -1;
    Result r2 = apply(cfg, noSoft.transport());
    assert(!r2.smuTimedOut && r2.uclkLockAttempted && r2.uclkLocked);
    assert(r2.uclkHardMinRc == 0);

    // 3. SoftMax failed + HardMin failed -> NOT locked.
    MockSmu failAll;
    failAll.uclkSoftMaxRc = -1;
    failAll.uclkHardMinRc = -1;
    Result r3 = apply(cfg, failAll.transport());
    assert(!r3.smuTimedOut && r3.uclkLockAttempted && !r3.uclkLocked);

    // 4. Timeout during SetSoftMaxByFreq (call index 15) stops immediately.
    MockSmu toPin;
    toPin.failAtCallIndex = 15;
    toPin.failRc = -60;
    Result r4 = apply(cfg, toPin.transport());
    assert(r4.smuTimedOut && !r4.uclkLocked);
    assert(r4.uclkSoftMaxRc == -60);
    assert(r4.uclkSoftMinRc == -1 && r4.uclkHardMinRc == -1);
    assert(toPin.calls.size() == 16u);

    // 5. Timeout during UCLK count query (call index 9) aborts without further calls.
    MockSmu toQuery;
    toQuery.failAtCallIndex = 9;
    toQuery.failRc = -60;
    Result r5 = apply(cfg, toQuery.transport());
    assert(r5.smuTimedOut && !r5.uclkLockAttempted && !r5.uclkLocked);
    assert(toQuery.calls.size() == 10u);
}

void testAllClocksAndExplicitOverrides() {
    MockSmu smu;
    Config cfg{};
    cfg.dpmQueryRequested = true;
    cfg.displayActiveBoot = true;
    cfg.gfxclkReq = 2200u;
    cfg.uclkReq = 1100u; // Explicit target overrides queried 1125 MHz max.

    Result res = apply(cfg, smu.transport());
    assert(!res.smuTimedOut);
    for (uint32_t c = 0; c < kClkCount; ++c) {
        assert(res.clocks[c].queried);
        assert(res.clocks[c].countRc == 0);
        assert(res.clocks[c].minMhz > 0u);
        assert(res.clocks[c].maxMhz >= res.clocks[c].minMhz);
    }
    assert(res.policy.pinGfxclk && res.gfxclkRequestMhz == 2200u);
    assert(res.gfxclkSoftMaxRc == 0 && res.gfxclkSoftMinRc == 0);
    assert(res.policy.explicitUclk && res.uclkRequestMhz == 1100u);
    assert(res.uclkLocked);
}

void testGfxclkSoftCapAndRuntimeControl() {
    // 1. Boot-time soft-max cap keeps min at queried hw min (500 MHz) and caps max at 1500 MHz.
    MockSmu smu;
    Config cfg{};
    cfg.displayActiveBoot = true;
    cfg.gfxclkMaxReq = 1500u;
    Result res = apply(cfg, smu.transport());
    assert(!res.smuTimedOut);
    assert(res.policy.capGfxclk && !res.policy.pinGfxclk);
    assert(res.gfxclkMinRequestMhz == 500u);
    assert(res.gfxclkMaxRequestMhz == 1500u);
    assert(res.gfxclkSoftMinRc == 0 && res.gfxclkSoftMaxRc == 0);

    // 2. Runtime live range: cap max to 1200 with 0 for min (uses hwMin=500, hwMax=2890).
    smu.calls.clear();
    GfxSoftRangeResult r1 = setGfxclkSoftRange(smu.transport(), 0u, 1200u, 500u, 2890u);
    assert(!r1.invalidArgs && !r1.smuTimedOut);
    assert(r1.appliedMinMhz == 500u && r1.appliedMaxMhz == 1200u);
    assert(r1.softMaxRc == 0 && r1.softMinRc == 0);
    assert(smu.calls.size() == 2u);
    assert(smu.calls[0].msg == kMsgSetSoftMaxByFreq && smu.calls[0].arg == encodeClkArg(kClkGfx, 1200u));
    assert(smu.calls[1].msg == kMsgSetSoftMinByFreq && smu.calls[1].arg == encodeClkArg(kClkGfx, 500u));

    // 3. Runtime reset: (0, 0) restores full hw range (500..2890).
    smu.calls.clear();
    GfxSoftRangeResult r2 = setGfxclkSoftRange(smu.transport(), 0u, 0u, 500u, 2890u);
    assert(!r2.invalidArgs && !r2.smuTimedOut);
    assert(r2.appliedMinMhz == 500u && r2.appliedMaxMhz == 2890u);

    // 4. Out-of-bounds or inverted range rejected with zero SMU calls.
    smu.calls.clear();
    GfxSoftRangeResult rBad = setGfxclkSoftRange(smu.transport(), 1600u, 1200u, 500u, 2890u);
    assert(rBad.invalidArgs && smu.calls.empty());
    GfxSoftRangeResult rTooLow = setGfxclkSoftRange(smu.transport(), 400u, 1200u, 500u, 2890u);
    assert(rTooLow.invalidArgs && smu.calls.empty());

    // 5. Timeout on SetSoftMaxByFreq aborts before SetSoftMinByFreq.
    MockSmu to;
    to.failAtCallIndex = 0;
    to.failRc = -60;
    GfxSoftRangeResult rTo = setGfxclkSoftRange(to.transport(), 0u, 1200u, 500u, 2890u);
    assert(rTo.smuTimedOut && rTo.softMaxRc == -60 && rTo.softMinRc == -1 && to.calls.size() == 1u);

    // 6. RX 7600 hardware DPM range (255..2900 MHz) via setGfxclkSoftRange & setGfxclkSoftMaxOnly.
    smu.calls.clear();
    GfxSoftRangeResult r7600 = setGfxclkSoftRange(smu.transport(), 0u, 900u, 255u, 2900u);
    assert(!r7600.invalidArgs && !r7600.smuTimedOut);
    assert(r7600.boundMinMhz == 255u && r7600.boundMaxMhz == 2900u);
    assert(r7600.appliedMinMhz == 255u && r7600.appliedMaxMhz == 900u);
    assert(r7600.softMaxRc == 0 && r7600.softMinRc == 0);
    assert(smu.calls.size() == 2u);
    assert(smu.calls[0].msg == kMsgSetSoftMaxByFreq && smu.calls[0].arg == encodeClkArg(kClkGfx, 900u));
    assert(smu.calls[1].msg == kMsgSetSoftMinByFreq && smu.calls[1].arg == encodeClkArg(kClkGfx, 255u));

    smu.calls.clear();
    GfxSoftRangeResult rMaxOnly = setGfxclkSoftMaxOnly(smu.transport(), 1400u, 255u, 2900u);
    assert(!rMaxOnly.invalidArgs && !rMaxOnly.smuTimedOut);
    assert(rMaxOnly.appliedMinMhz == 255u && rMaxOnly.appliedMaxMhz == 1400u);
    assert(rMaxOnly.softMaxRc == 0 && rMaxOnly.softMinRc == 0);
    assert(smu.calls.size() == 1u);
    assert(smu.calls[0].msg == kMsgSetSoftMaxByFreq && smu.calls[0].arg == encodeClkArg(kClkGfx, 1400u));

    smu.calls.clear();
    GfxSoftRangeResult rMaxBad = setGfxclkSoftMaxOnly(smu.transport(), 200u, 255u, 2900u);
    assert(rMaxBad.invalidArgs && smu.calls.empty());
    GfxSoftRangeResult rMaxHigh = setGfxclkSoftMaxOnly(smu.transport(), 2950u, 255u, 2900u);
    assert(rMaxHigh.invalidArgs && smu.calls.empty());

    MockSmu toMax;
    toMax.failAtCallIndex = 0;
    toMax.failRc = -60;
    GfxSoftRangeResult rMaxTo = setGfxclkSoftMaxOnly(toMax.transport(), 0u, 255u, 2900u);
    assert(rMaxTo.smuTimedOut && rMaxTo.softMaxRc == -60 && rMaxTo.softMinRc == -1 && toMax.calls.size() == 1u);
}

} // namespace

int main() {
    testHelpers();
    testPolicyBranches();
    testDisplayAutoPinNormalSequence();
    testDirectMinMaxFallbackAndNoRangeSkip();
    testPartialRejectionsAndTimeouts();
    testAllClocksAndExplicitOverrides();
    testGfxclkSoftCapAndRuntimeControl();
    return 0;
}
