// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host unit tests for Navi 33 DCN 3.2.1 OTG0 hardware VBlank IRQ policy,
// register bitfield helpers, IH IV classification, lock-free timestamp slot,
// and hardware-to-timer fallback watchdog with jitter telemetry.

#include <cassert>
#include <cstdint>
#include <cstdio>

#include "navi33_dcn_vbl_irq.h"

int main() {
    using namespace rn_navi33::dcn_vbl_irq;
    namespace irq = rn_navi33::irq_owner;

    // 1. Verify exact DCN 3.2.1 register offsets, bitfields, and SOC21 IH IDs
    //    (cross-checked against Linux dcn_3_2_1_offset.h, dcn_3_2_1_sh_mask.h,
    //    irqsrcs_dcn_1_0.h, soc15_ih_clientid.h, and RX 7600 live captures).
    static_assert(kDmuSegmentIndex == 2u, "OTG0 registers live in DMU segment 2");
    static_assert(kOtg0InterruptDest == 0x0156u, "regOTG0_INTERRUPT_DEST offset");
    static_assert(kOtg0GlobalSyncStatus == 0x1b89u, "regOTG0_OTG_GLOBAL_SYNC_STATUS offset");
    static_assert(kDestVStartupMask == (1u << 16), "OTG0_IHC_VSTARTUP_INTERRUPT_DEST bit 16");
    static_assert(kDestVUpdateNoLockMask == (1u << 19), "OTG0_IHC_V_UPDATE_NO_LOCK_INTERRUPT_DEST bit 19");
    static_assert(kVStartupIntEnMask == (1u << 0), "VSTARTUP_INT_EN bit 0");
    static_assert(kVStartupOccurredMask == (1u << 2), "VSTARTUP_EVENT_OCCURRED bit 2");
    static_assert(kVStartupClearMask == (1u << 4), "VSTARTUP_EVENT_CLEAR bit 4");
    static_assert(kVUpdateNoLockIntEnMask == (1u << 12), "VUPDATE_NO_LOCK_INT_EN bit 12");
    static_assert(kVUpdateNoLockOccurredMask == (1u << 14), "VUPDATE_NO_LOCK_EVENT_OCCURRED bit 14");
    static_assert(kVUpdateNoLockClearMask == (1u << 16), "VUPDATE_NO_LOCK_EVENT_CLEAR bit 16");
    static_assert(kAllClearMask == 0x00410410u, "all four W1C clear bits in OTG_GLOBAL_SYNC_STATUS");
    static_assert(irq::kDcnClientId == 0x04u, "SOC21_IH_CLIENTID_DCN = 0x04");
    static_assert(irq::kDcnOtg0VUpdateNoLockSourceId == 0x57u, "OTG0 VUPDATE_NO_LOCK SRCID = 0x57");
    static_assert(irq::kDcnOtg0VStartupSourceId == 0x3Cu, "OTG0 VSTARTUP SRCID = 0x3C");
    static_assert(irq::kGfxClientId == 0x14u && irq::kEopSourceId == 181u, "CP EOP preserved");

    // 2. IH IV classification: CP EOP vs DCN OTG0 VUPDATE_NO_LOCK vs VSTARTUP vs other.
    assert(irq::classify(irq::kGfxClientId, irq::kEopSourceId) == irq::Source::EopInterrupt);
    assert(irq::classify(irq::kDcnClientId, irq::kDcnOtg0VUpdateNoLockSourceId) == irq::Source::DcnOtg0VUpdateNoLock);
    assert(irq::classify(irq::kDcnClientId, irq::kDcnOtg0VStartupSourceId) == irq::Source::DcnOtg0VStartup);
    // Additional routed DCN sources (HPD = 0x09, HUBP0..3 flip = 0x4F..0x52, OTG1..3 VUPDATE = 0x58..0x5A, VSTARTUP = 0x3D..0x3F).
    assert(irq::classify(irq::kDcnClientId, 0x09u) == irq::Source::DcnHpd);
    assert(irq::classify(irq::kDcnClientId, 0x4Fu) == irq::Source::DcnHubpFlip);
    assert(irq::dcnPipeForSource(irq::kDcnClientId, 0x4Fu) == 0);
    assert(irq::classify(irq::kDcnClientId, 0x58u) == irq::Source::DcnOtgPipeVUpdateNoLock);
    assert(irq::dcnPipeForSource(irq::kDcnClientId, 0x58u) == 1);
    assert(irq::classify(irq::kDcnClientId, 0x3Du) == irq::Source::DcnOtgPipeVStartup);
    assert(irq::dcnPipeForSource(irq::kDcnClientId, 0x3Du) == 1);
    // Out-of-range / unrelated DCN sources stay Unknown.
    assert(irq::classify(irq::kDcnClientId, 0x01u) == irq::Source::Unknown);
    assert(irq::classify(irq::kDcnClientId, 0x40u) == irq::Source::Unknown);
    assert(irq::classify(irq::kDcnClientId, 0x53u) == irq::Source::Unknown);
    assert(irq::classify(irq::kDcnClientId, 0x5Bu) == irq::Source::Unknown);
    // Non-OTG0 DCN sources must not match OTG0 VBlank modes.
    assert(!matchesMode(irq::kDcnClientId, 0x09u, Mode::VUpdateNoLock));
    assert(!matchesMode(irq::kDcnClientId, 0x4Fu, Mode::VUpdateNoLock));
    assert(!matchesMode(irq::kDcnClientId, 0x58u, Mode::VUpdateNoLock));
    assert(!matchesMode(irq::kDcnClientId, 0x3Du, Mode::VStartup));
    // Wrong client with DCN source IDs stays Unknown.
    assert(irq::classify(irq::kGfxClientId, irq::kDcnOtg0VUpdateNoLockSourceId) == irq::Source::Unknown);
    assert(irq::classify(0x12u, irq::kDcnOtg0VStartupSourceId) == irq::Source::Unknown);

    assert(matchesMode(irq::kDcnClientId, irq::kDcnOtg0VUpdateNoLockSourceId, Mode::VUpdateNoLock));
    assert(!matchesMode(irq::kDcnClientId, irq::kDcnOtg0VStartupSourceId, Mode::VUpdateNoLock));
    assert(matchesMode(irq::kDcnClientId, irq::kDcnOtg0VStartupSourceId, Mode::VStartup));
    assert(!matchesMode(irq::kDcnClientId, irq::kDcnOtg0VUpdateNoLockSourceId, Mode::VStartup));
    assert(!matchesMode(irq::kDcnClientId, irq::kDcnOtg0VUpdateNoLockSourceId, Mode::Disabled));
    assert(!matchesMode(irq::kGfxClientId, irq::kEopSourceId, Mode::VUpdateNoLock));

    // 3. Boot-arg opt-in parser: strictly off by default and on unknown values.
    assert(parseBootArg(0, false) == Mode::Disabled);
    assert(parseBootArg(1, false) == Mode::Disabled);
    assert(parseBootArg(0, true) == Mode::Disabled);
    assert(parseBootArg(1, true) == Mode::VUpdateNoLock);
    assert(parseBootArg(2, true) == Mode::VStartup);
    assert(parseBootArg(3, true) == Mode::Disabled);
    assert(parseBootArg(0xffffffffu, true) == Mode::Disabled);

    // 4. Register RMW builders validated against captured RX 7600 live values:
    //    RX 7600 idle: OTG0_OTG_GLOBAL_SYNC_STATUS = 0x00104104 (VSTARTUP/VUPDATE/VUPDATE_NO_LOCK/VREADY occurred)
    //    RX 7600 Linux active: 0x00101104 (VUPDATE_NO_LOCK_INT_EN set, VUPDATE_NO_LOCK_EVENT_OCCURRED cleared)
    {
        const uint32_t rx7600Idle = 0x00104104u;
        assert(eventOccurred(rx7600Idle, Mode::VUpdateNoLock));
        assert(eventOccurred(rx7600Idle, Mode::VStartup));
        assert(!isEnabled(rx7600Idle, Mode::VUpdateNoLock));
        assert(!isEnabled(rx7600Idle, Mode::VStartup));

        // ACK VUPDATE_NO_LOCK clears ONLY bit 16, never other W1C clear bits.
        const uint32_t ackVupd = buildAckValue(rx7600Idle | kAllClearMask, Mode::VUpdateNoLock);
        assert((ackVupd & kAllClearMask) == kVUpdateNoLockClearMask);
        assert((ackVupd & kVStartupIntEnMask) == 0u);

        // Enable VUPDATE_NO_LOCK sets bit 12 without asserting any W1C clear bits.
        const uint32_t enVupd = buildEnableValue(rx7600Idle, Mode::VUpdateNoLock);
        assert(isEnabled(enVupd, Mode::VUpdateNoLock));
        assert(!isEnabled(enVupd, Mode::VStartup));
        assert((enVupd & kAllClearMask) == 0u);

        // Disable VUPDATE_NO_LOCK clears bit 12 and preserves unrelated enable bits (e.g., bit 0).
        const uint32_t bothEn = enVupd | kVStartupIntEnMask;
        const uint32_t disVupd = buildDisableValue(bothEn, Mode::VUpdateNoLock);
        assert(!isEnabled(disVupd, Mode::VUpdateNoLock));
        assert(isEnabled(disVupd, Mode::VStartup));
        assert((disVupd & kAllClearMask) == 0u);

        // VSTARTUP mode enable/ack/disable.
        const uint32_t ackVs = buildAckValue(rx7600Idle | kAllClearMask, Mode::VStartup);
        assert((ackVs & kAllClearMask) == kVStartupClearMask);
        const uint32_t enVs = buildEnableValue(rx7600Idle, Mode::VStartup);
        assert(isEnabled(enVs, Mode::VStartup));
        assert(!isEnabled(enVs, Mode::VUpdateNoLock));
        const uint32_t disVs = buildDisableValue(enVs, Mode::VStartup);
        assert(!isEnabled(disVs, Mode::VStartup));

        // Destination routing: clearing bit 19 preserves unrelated DMCUB routing bits (e.g., bit 10 = 0x400).
        const uint32_t destWithDmub = 0x00000400u | kDestVUpdateNoLockMask | kDestVStartupMask;
        assert(needsHostRoute(destWithDmub, Mode::VUpdateNoLock));
        assert(needsHostRoute(destWithDmub, Mode::VStartup));
        const uint32_t routedVupd = routeToHost(destWithDmub, Mode::VUpdateNoLock);
        assert(!needsHostRoute(routedVupd, Mode::VUpdateNoLock));
        assert(needsHostRoute(routedVupd, Mode::VStartup));
        assert((routedVupd & 0x00000400u) == 0x00000400u);
        assert(!needsHostRoute(0x00000000u, Mode::VUpdateNoLock));
    }

    // 5. Gate eligibility policy: every precondition enforced in strict order.
    {
        GateInput g{};
        assert(checkGate(g) == GateReason::NotNavi33);
        g.navi33Card = true;
        assert(checkGate(g) == GateReason::NotOptedIn);
        g.optInMode = Mode::VUpdateNoLock;
        assert(checkGate(g) == GateReason::NoIrqOwner);
        g.irqOwnerUp = true;
        assert(checkGate(g) == GateReason::NoPlatformIrq);
        g.platformIrqAttached = true;
        assert(checkGate(g) == GateReason::NoLivePipe);
        g.livePipeValid = true;
        assert(checkGate(g) == GateReason::NoListener);
        g.listenerRegistered = true;
        g.displayAwake = false;
        assert(checkGate(g) == GateReason::DisplaySleeping);
        g.displayAwake = true;
        g.modesetInProgress = true;
        assert(checkGate(g) == GateReason::ModesetInProgress);
        g.modesetInProgress = false;
        assert(checkGate(g) == GateReason::Ready);
        assert(shouldArmHardware(g));
    }

    // 6. Lock-free seqlock TimestampSlot.
    {
        TimestampSlot slot{};
        uint64_t l = 123, p = 456;
        assert(!slot.load(&l, &p)); // empty before first store
        slot.store(100000000ull, 16666667ull);
        assert(slot.load(&l, &p));
        assert(l == 100000000ull && p == 16666667ull);
        slot.store(200000000ull, 10000000ull);
        assert(slot.load(&l, &p));
        assert(l == 200000000ull && p == 10000000ull);
    }

    // 7. Watchdog timeout computation and clamping.
    {
        const uint64_t p100 = 10000000ull; // 100 Hz = 10 ms
        const uint64_t p60 = 16666667ull;  // 60 Hz = 16.67 ms
        assert(watchdogTimeoutNs(p100) == 25000000ull); // exact 2.5x = 25 ms
        assert(watchdogTimeoutNs(p60) == (p60 * 5ull) / 2ull);
        assert(watchdogTimeoutNs(0ull) == (kDefaultPeriodNs * 5ull) / 2ull);
        assert(watchdogTimeoutNs(2000000ull) == kMinWatchdogNs);     // 500 Hz -> clamped to 10 ms min
        assert(watchdogTimeoutNs(100000000ull) == kMaxWatchdogNs);   // 10 Hz -> 250 ms max
    }

    // 8. Watchdog state machine: TimerOnly -> WaitingForFirstHw -> HwActive ->
    //    DeferWatchdog -> TimerFallback -> Recovery -> Overlap guard -> ModeChange -> Disarm.
    {
        Watchdog wd{};
        const uint64_t p100 = 10000000ull; // 100 Hz (10 ms)
        const uint64_t p60 = 16666667ull;  // 60 Hz

        // Unarmed: TimerOnly delivers every tick, ignores stray HW VBLs.
        assert(wd.state() == WatchdogState::TimerOnly);
        assert(wd.onHardwareVBlank(10000000ull, p100) == HwAction::Ignore);
        TimerDecision td = wd.onTimerTick(20000000ull, p100);
        assert(td.action == TimerAction::DeliverTimer);
        assert(wd.telemetry().timerFallbacks == 0u);

        // Arm at 100 Hz (t = 100 ms): enters WaitingForFirstHw.
        wd.arm(100000000ull, p100);
        assert(wd.state() == WatchdogState::WaitingForFirstHw);
        assert(wd.isHardwareArmed() && !wd.isHardwareActive());

        // Timer tick at t = 110 ms (within 25 ms grace): delivers fallback seamlessly, no timeout yet.
        td = wd.onTimerTick(110000000ull, p100);
        assert(td.action == TimerAction::DeliverFallback);
        assert(wd.state() == WatchdogState::WaitingForFirstHw);
        assert(wd.telemetry().timerFallbacks == 0u);

        // Hardware VBL arrives 2 ms after timer tick (t = 112 ms < 0.5 * 10 ms):
        // overlap guard suppresses duplicate delivery while activating HwActive!
        assert(wd.onHardwareVBlank(112000000ull, p100) == HwAction::SuppressOverlap);
        assert(wd.state() == WatchdogState::HwActive);
        assert(wd.isHardwareActive());
        assert(wd.telemetry().hwVblIrqs == 1u);
        assert(wd.telemetry().hwVblDeliveries == 0u);
        assert(wd.telemetry().hwSuppressedOverlaps == 1u);

        // Steady 100 Hz hardware VBLs at 122.05 ms (+50 us), 132.20 ms (+150 us),
        // 142.55 ms (+350 us), 153.25 ms (+700 us), 164.75 ms (+1.5 ms), 177.25 ms (+2.5 ms).
        assert(wd.onHardwareVBlank(122050000ull, p100) == HwAction::Deliver);
        assert(wd.onHardwareVBlank(132200000ull, p100) == HwAction::Deliver);
        assert(wd.onHardwareVBlank(142550000ull, p100) == HwAction::Deliver);
        assert(wd.onHardwareVBlank(153250000ull, p100) == HwAction::Deliver);
        assert(wd.onHardwareVBlank(164750000ull, p100) == HwAction::Deliver);
        assert(wd.onHardwareVBlank(177250000ull, p100) == HwAction::Deliver);
        {
            const Telemetry &tel = wd.telemetry();
            assert(tel.hwVblIrqs == 7u);
            assert(tel.hwVblDeliveries == 6u);
            assert(tel.lastVblNs == 177250000ull);
            assert(tel.minIntervalNs == 10050000ull);
            assert(tel.maxIntervalNs == 12500000ull);
            assert(tel.jitterHist[0] == 1u); // < 100 us (50 us)
            assert(tel.jitterHist[1] == 1u); // 100..250 us (150 us)
            assert(tel.jitterHist[2] == 1u); // 250..500 us (350 us)
            assert(tel.jitterHist[3] == 1u); // 500..1000 us (700 us)
            assert(tel.jitterHist[4] == 1u); // 1..2 ms (1.5 ms)
            assert(tel.jitterHist[5] == 1u); // >= 2 ms (2.5 ms)
        }

        // Software timer wakes while HW VBL is healthy (t = 190 ms < 177.25 + 25 = 202.25 ms):
        // must suppress duplicate VBL delivery and defer to 202.25 ms.
        td = wd.onTimerTick(190000000ull, p100);
        assert(td.action == TimerAction::DeferWatchdog);
        assert(td.nextWatchdogNs == 202250000ull);
        assert(wd.state() == WatchdogState::HwActive);
        assert(wd.telemetry().timerFallbacks == 0u);

        // Just before deadline (t = 202.249999 ms): still deferred.
        td = wd.onTimerTick(202249999ull, p100);
        assert(td.action == TimerAction::DeferWatchdog);

        // At deadline (t = 202.25 ms) with no HW IRQ: seamless fallback to timer!
        td = wd.onTimerTick(202250000ull, p100);
        assert(td.action == TimerAction::DeliverFallback);
        assert(wd.state() == WatchdogState::TimerFallback);
        assert(wd.telemetry().timerFallbacks == 1u);

        // Subsequent timer tick in fallback continues delivering without double-counting fallback.
        td = wd.onTimerTick(212250000ull, p100);
        assert(td.action == TimerAction::DeliverFallback);
        assert(wd.telemetry().timerFallbacks == 1u);

        // Hardware VBL resumes cleanly at t = 500 ms (> 0.5 * 10 ms after 212.25 ms):
        // recovers to HwActive without polluting maxIntervalNs with the 322 ms stall gap!
        assert(wd.onHardwareVBlank(500000000ull, p100) == HwAction::Deliver);
        assert(wd.state() == WatchdogState::HwActive);
        assert(wd.telemetry().hwRecoveries == 1u);
        assert(wd.telemetry().maxIntervalNs == 12500000ull); // unchanged!

        // Live mode change 100 Hz -> 60 Hz resets per-mode interval stats, keeps lifetime counters.
        wd.onModeChange(600000000ull, p60, true);
        assert(wd.state() == WatchdogState::WaitingForFirstHw);
        assert(wd.telemetry().periodNs == p60);
        assert(wd.telemetry().minIntervalNs == 0ull && wd.telemetry().maxIntervalNs == 0ull);
        assert(wd.telemetry().hwVblIrqs == 8u && wd.telemetry().timerFallbacks == 1u);
        for (unsigned i = 0; i < kJitterBuckets; ++i) assert(wd.telemetry().jitterHist[i] == 0u);

        // First two 60 Hz HW edges after mode change.
        assert(wd.onHardwareVBlank(616666667ull, p60) == HwAction::Deliver);
        assert(wd.onHardwareVBlank(633333334ull, p60) == HwAction::Deliver);
        assert(wd.telemetry().minIntervalNs == 16666667ull);
        assert(wd.telemetry().jitterHist[0] == 1u);

        // Display sleep disarms cleanly without incrementing timerFallbacks.
        wd.disarm();
        assert(wd.state() == WatchdogState::TimerOnly);
        assert(!wd.isHardwareArmed());
        assert(wd.telemetry().timerFallbacks == 1u);
    }

    // 9. Watchdog WaitingForFirstHw timeout when hardware never fires at all.
    {
        Watchdog wd{};
        const uint64_t p100 = 10000000ull;
        wd.arm(1000000000ull, p100);
        // At t + 10 ms, t + 20 ms: still WaitingForFirstHw, timer delivers seamlessly.
        assert(wd.onTimerTick(1010000000ull, p100).action == TimerAction::DeliverFallback);
        assert(wd.state() == WatchdogState::WaitingForFirstHw);
        assert(wd.onTimerTick(1020000000ull, p100).action == TimerAction::DeliverFallback);
        assert(wd.state() == WatchdogState::WaitingForFirstHw);
        // At t + 25 ms (>= 2.5x period): transitions to TimerFallback and records fallback.
        assert(wd.onTimerTick(1025000000ull, p100).action == TimerAction::DeliverFallback);
        assert(wd.state() == WatchdogState::TimerFallback);
        assert(wd.telemetry().timerFallbacks == 1u);
    }

    // The probe timestamps the IRQ before waking fence clients. A fallback
    // timer can deliver on another workloop before that timestamp reaches the FB.
    {
        Watchdog wd{};
        const uint64_t period = 8000000ull;
        wd.arm(100000000ull, period);
        assert(wd.onHardwareVBlank(108000000ull, period) == HwAction::Deliver);
        assert(wd.onTimerTick(128000000ull, period).action == TimerAction::DeliverFallback);
        assert(wd.onHardwareVBlank(127000000ull, period) == HwAction::SuppressOverlap);
        assert(wd.state() == WatchdogState::TimerFallback);
        assert(wd.telemetry().hwRecoveries == 0 && wd.telemetry().hwVblDeliveries == 1);
        assert(wd.onHardwareVBlank(136000000ull, period) == HwAction::Deliver);
        assert(wd.onHardwareVBlank(136000000ull, period) == HwAction::SuppressOverlap);
        assert(wd.telemetry().hwRecoveries == 1 && wd.telemetry().hwVblDeliveries == 2);
        wd.onModeChange(150000000ull, period, true);
        assert(wd.onHardwareVBlank(149000000ull, period) != HwAction::Deliver);
        assert(wd.state() == WatchdogState::WaitingForFirstHw);
        assert(wd.onHardwareVBlank(158000000ull, period) == HwAction::Deliver);
    }

    std::puts("navi33_dcn_vbl_irq_test: PASS");
    return 0;
}
