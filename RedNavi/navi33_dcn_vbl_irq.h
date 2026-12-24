#ifndef REDNAVI_NAVI33_DCN_VBL_IRQ_H
#define REDNAVI_NAVI33_DCN_VBL_IRQ_H
// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Navi 33 (DCN 3.2.1 / SOC21) OTG0 hardware VBlank interrupt contract,
// opt-in policy, lock-free VBL timestamp slot, and HW-to-timer fallback
// watchdog with jitter telemetry.
//
// Pure header: no MMIO, no IOKit, no locks, no dynamic allocation. Shared
// between RedNaviProbe (RedNavi / RedNaviP4), AMDRedNaviFB (RedNaviFB), and
// host unit tests.
//
// Verified against Linux amdgpu headers and live RX 7600 DCN 3.2.1 captures:
//   - IH client ID:
//       SOC21_IH_CLIENTID_DCN = 0x04 (alias SOC15_IH_CLIENTID_DCE = 0x04)
//       (drivers/gpu/drm/amd/include/soc15_ih_clientid.h)
//   - IH source IDs:
//       DCN_1_0__SRCID__OTG0_IHC_V_UPDATE_NO_LOCK_INTERRUPT = 0x57 (87)
//       DCN_1_0__SRCID__DC_D1_OTG_VSTARTUP                  = 0x3C (60)
//       (drivers/gpu/drm/amd/include/ivsrcid/dcn/irqsrcs_dcn_1_0.h)
//   - Register offsets (DMU IP block, segment BASE_IDX = 2):
//       regOTG0_INTERRUPT_DEST         = 0x0156 (dcn_3_2_1_offset.h)
//       regOTG0_OTG_GLOBAL_SYNC_STATUS = 0x1b89 (dcn_3_2_1_offset.h)
//     Cross-checked identical against dcn_3_2_0_offset.h and live RX 7600 dumps
//     (docs/logs/navi33/rx7600-gigabyte/dcn_pipe.txt).
//   - Bitfields (dcn_3_2_1_sh_mask.h, identical to dcn_3_2_0_sh_mask.h):
//       OTG0_INTERRUPT_DEST (0x0156):
//         bit 16 (0x00010000): OTG0_IHC_VSTARTUP_INTERRUPT_DEST (0 = IHC/host)
//         bit 19 (0x00080000): OTG0_IHC_V_UPDATE_NO_LOCK_INTERRUPT_DEST (0 = IHC/host)
//       OTG0_OTG_GLOBAL_SYNC_STATUS (0x1b89):
//         bit  0 (0x00000001): VSTARTUP_INT_EN
//         bit  1 (0x00000002): VSTARTUP_INT_TYPE
//         bit  2 (0x00000004): VSTARTUP_EVENT_OCCURRED
//         bit  3 (0x00000008): VSTARTUP_INT_STATUS
//         bit  4 (0x00000010): VSTARTUP_EVENT_CLEAR (W1C)
//         bit 10 (0x00000400): VUPDATE_EVENT_CLEAR (W1C)
//         bit 12 (0x00001000): VUPDATE_NO_LOCK_INT_EN
//         bit 13 (0x00002000): VUPDATE_NO_LOCK_INT_TYPE
//         bit 14 (0x00004000): VUPDATE_NO_LOCK_EVENT_OCCURRED
//         bit 15 (0x00008000): VUPDATE_NO_LOCK_INT_STATUS
//         bit 16 (0x00010000): VUPDATE_NO_LOCK_EVENT_CLEAR (W1C)
//         bit 22 (0x00400000): VREADY_EVENT_CLEAR (W1C)
//   - Programming sequence (irq_service_dcn32.c, irq_service.c, amdgpu_dm_crtc.c):
//       Linux DCN uses VUPDATE_NO_LOCK as the single OTG0 vblank/latch IRQ
//       (fires at register/pageflip latch regardless of OTG master update lock).
//       Enable sequence: route DEST bit to 0 (IHC), ACK pending event first,
//       then set *_INT_EN. On each IRQ: ACK via *_EVENT_CLEAR under IRQ lock.
//       Disable sequence: clear *_INT_EN first, then ACK via *_EVENT_CLEAR.

#include <stdint.h>
#include "navi33_irq_owner.h"

namespace rn_navi33 { namespace dcn_vbl_irq {

// DMU IP block register segment index for OTG0 interrupt control registers.
constexpr uint32_t kDmuSegmentIndex = 2u;

// Exact dword offsets in DMU segment 2 (dcn_3_2_1_offset.h).
constexpr uint32_t kOtg0InterruptDest = 0x0156u;     // regOTG0_INTERRUPT_DEST
constexpr uint32_t kOtg0GlobalSyncStatus = 0x1b89u;  // regOTG0_OTG_GLOBAL_SYNC_STATUS

// OTG0_INTERRUPT_DEST routing masks (0 = IHC/host IH ring, 1 = DMCUB).
constexpr uint32_t kDestVStartupMask = 0x00010000u;      // bit 16
constexpr uint32_t kDestVUpdateNoLockMask = 0x00080000u; // bit 19

// OTG0_OTG_GLOBAL_SYNC_STATUS bit masks (dcn_3_2_1_sh_mask.h).
constexpr uint32_t kVStartupIntEnMask = 0x00000001u;           // bit 0
constexpr uint32_t kVStartupIntTypeMask = 0x00000002u;         // bit 1
constexpr uint32_t kVStartupOccurredMask = 0x00000004u;        // bit 2
constexpr uint32_t kVStartupIntStatusMask = 0x00000008u;       // bit 3
constexpr uint32_t kVStartupClearMask = 0x00000010u;           // bit 4 (W1C)

constexpr uint32_t kVUpdateClearMask = 0x00000400u;            // bit 10 (W1C)

constexpr uint32_t kVUpdateNoLockIntEnMask = 0x00001000u;      // bit 12
constexpr uint32_t kVUpdateNoLockIntTypeMask = 0x00002000u;    // bit 13
constexpr uint32_t kVUpdateNoLockOccurredMask = 0x00004000u;   // bit 14
constexpr uint32_t kVUpdateNoLockIntStatusMask = 0x00008000u;  // bit 15
constexpr uint32_t kVUpdateNoLockClearMask = 0x00010000u;      // bit 16 (W1C)

constexpr uint32_t kVReadyClearMask = 0x00400000u;             // bit 22 (W1C)

// Mask of all W1C event-clear bits in OTG0_OTG_GLOBAL_SYNC_STATUS so RMW
// operations never accidentally clear unrelated pending events.
constexpr uint32_t kAllClearMask =
    kVStartupClearMask | kVUpdateClearMask | kVUpdateNoLockClearMask | kVReadyClearMask;

// Opt-in hardware VBlank IRQ mode selected by boot-arg `rednavi_dcn_vbl_irq`:
//   0 (default): disabled — zero DCN IRQ register writes, software timer only.
//   1:           OTG0 VUPDATE_NO_LOCK (client 0x04, src 0x57) — Linux DCN primary.
//   2:           OTG0 VSTARTUP        (client 0x04, src 0x3C) — alternate fallback.
enum class Mode : uint8_t {
    Disabled = 0,
    VUpdateNoLock = 1,
    VStartup = 2,
};

inline Mode parseBootArg(uint32_t value, bool present) {
    if (!present) return Mode::Disabled;
    if (value == 1u) return Mode::VUpdateNoLock;
    if (value == 2u) return Mode::VStartup;
    return Mode::Disabled;
}

struct SourceRegs {
    uint32_t ihSourceId = 0;
    uint32_t enableMask = 0;
    uint32_t clearMask = 0;
    uint32_t occurredMask = 0;
    uint32_t intStatusMask = 0;
    uint32_t destMask = 0;
};

inline SourceRegs regsFor(Mode mode) {
    SourceRegs r{};
    switch (mode) {
    case Mode::VUpdateNoLock:
        r.ihSourceId = irq_owner::kDcnOtg0VUpdateNoLockSourceId;
        r.enableMask = kVUpdateNoLockIntEnMask;
        r.clearMask = kVUpdateNoLockClearMask;
        r.occurredMask = kVUpdateNoLockOccurredMask;
        r.intStatusMask = kVUpdateNoLockIntStatusMask;
        r.destMask = kDestVUpdateNoLockMask;
        break;
    case Mode::VStartup:
        r.ihSourceId = irq_owner::kDcnOtg0VStartupSourceId;
        r.enableMask = kVStartupIntEnMask;
        r.clearMask = kVStartupClearMask;
        r.occurredMask = kVStartupOccurredMask;
        r.intStatusMask = kVStartupIntStatusMask;
        r.destMask = kDestVStartupMask;
        break;
    case Mode::Disabled:
    default:
        break;
    }
    return r;
}

inline bool needsHostRoute(uint32_t destReg, Mode mode) {
    const SourceRegs r = regsFor(mode);
    return r.destMask != 0u && (destReg & r.destMask) != 0u;
}

inline uint32_t routeToHost(uint32_t destReg, Mode mode) {
    return destReg & ~regsFor(mode).destMask;
}

inline uint32_t buildAckValue(uint32_t syncReg, Mode mode) {
    const SourceRegs r = regsFor(mode);
    if (!r.clearMask) return syncReg & ~kAllClearMask;
    return (syncReg & ~kAllClearMask) | r.clearMask;
}

inline uint32_t buildEnableValue(uint32_t syncReg, Mode mode) {
    const SourceRegs r = regsFor(mode);
    if (!r.enableMask) return syncReg & ~kAllClearMask;
    return (syncReg & ~kAllClearMask) | r.enableMask;
}

inline uint32_t buildDisableValue(uint32_t syncReg, Mode mode) {
    const SourceRegs r = regsFor(mode);
    if (!r.enableMask) return syncReg & ~kAllClearMask;
    return (syncReg & ~kAllClearMask) & ~r.enableMask;
}

inline bool isEnabled(uint32_t syncReg, Mode mode) {
    const SourceRegs r = regsFor(mode);
    return r.enableMask != 0u && (syncReg & r.enableMask) != 0u;
}

inline bool eventOccurred(uint32_t syncReg, Mode mode) {
    const SourceRegs r = regsFor(mode);
    return r.occurredMask != 0u && (syncReg & r.occurredMask) != 0u;
}

inline bool matchesMode(uint32_t clientId, uint32_t sourceId, Mode mode) {
    if (mode == Mode::Disabled || clientId != irq_owner::kDcnClientId) return false;
    return sourceId == regsFor(mode).ihSourceId;
}

// Why hardware DCN OTG0 VBlank IRQ is armed or held disarmed.
enum class GateReason : uint8_t {
    Ready = 0,
    NotNavi33 = 1,
    NotOptedIn = 2,
    NoIrqOwner = 3,
    NoPlatformIrq = 4,
    NoLivePipe = 5,
    NoListener = 6,
    DisplaySleeping = 7,
    ModesetInProgress = 8,
};

struct GateInput {
    bool navi33Card = false;
    Mode optInMode = Mode::Disabled;
    bool irqOwnerUp = false;          // OSSSYS IH ring is mapped and enabled
    bool platformIrqAttached = false; // IOInterruptEventSource attached to PCI MSI/pin
    bool livePipeValid = false;       // DCN 3.2.1 OTG0 live + DMU base 2 valid + timing valid
    bool listenerRegistered = false;  // AMDRedNaviFB callback registered
    bool displayAwake = true;         // framebuffer powered on
    bool modesetInProgress = false;   // navi33SetModeLive currently reprogramming OTG0
};

inline GateReason checkGate(const GateInput &g) {
    if (!g.navi33Card) return GateReason::NotNavi33;
    if (g.optInMode == Mode::Disabled) return GateReason::NotOptedIn;
    if (!g.irqOwnerUp) return GateReason::NoIrqOwner;
    if (!g.platformIrqAttached) return GateReason::NoPlatformIrq;
    if (!g.livePipeValid) return GateReason::NoLivePipe;
    if (!g.listenerRegistered) return GateReason::NoListener;
    if (!g.displayAwake) return GateReason::DisplaySleeping;
    if (g.modesetInProgress) return GateReason::ModesetInProgress;
    return GateReason::Ready;
}

inline bool shouldArmHardware(const GateInput &g) {
    return checkGate(g) == GateReason::Ready;
}

// Cross-kext platform-function registration contract between AMDRedNaviFB
// ("rednavi-dcn-vbl-register" / "rednavi-dcn-vbl-unregister" /
// "rednavi-dcn-vbl-power") and RedNaviProbe.
//
// Execution context: invoked on RedNaviProbe's navi33IrqWorkLoop thread after
// navi33IrqLock is released and CP EOP fence clients have been notified.
// Callbacks MUST NOT block, sleep, or acquire AMDRedNaviFB's workloop gate.
using VblCallback = void (*)(void *context, uint64_t timestampAbs, uint64_t timestampNs, uint64_t periodNs);

struct Registration {
    VblCallback callback = nullptr;
    void *context = nullptr;
    uint32_t activeMode = 0;     // out: Mode armed (0 if inactive)
    uint32_t gateReason = 0;     // out: GateReason
    uint64_t framePeriodNs = 0;  // out: current measured frame period in ns
};

// Lock-free seqlock slot for tear-free (vblLastAbs, vblPeriodAbs) snapshots
// read by AMDRedNaviFB::getVBLTime() without taking any blocking lock.
struct TimestampSlot {
    uint32_t seq = 0;
    uint64_t lastAbs = 0;
    uint64_t periodAbs = 0;

    // Single-writer update (caller serializes writers with vblStateLock).
    void store(uint64_t last, uint64_t period) {
        const uint32_t s = __atomic_load_n(&seq, __ATOMIC_RELAXED);
        __atomic_store_n(&seq, s + 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&lastAbs, last, __ATOMIC_RELAXED);
        __atomic_store_n(&periodAbs, period, __ATOMIC_RELAXED);
        __atomic_store_n(&seq, s + 2u, __ATOMIC_RELEASE);
    }

    // Lock-free reader safe from any context including nested VBL callbacks.
    bool load(uint64_t *outLast, uint64_t *outPeriod) const {
        for (unsigned tries = 0; tries < 16u; ++tries) {
            const uint32_t s1 = __atomic_load_n(&seq, __ATOMIC_ACQUIRE);
            if (s1 & 1u) continue;
            const uint64_t l = __atomic_load_n(&lastAbs, __ATOMIC_RELAXED);
            const uint64_t p = __atomic_load_n(&periodAbs, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const uint32_t s2 = __atomic_load_n(&seq, __ATOMIC_RELAXED);
            if (s1 == s2) {
                if (outLast) *outLast = l;
                if (outPeriod) *outPeriod = p;
                return l != 0ull;
            }
        }
        return false;
    }
};

// Hardware-to-timer fallback & recovery watchdog with jitter telemetry.
//
// Policy:
// - Default period fallback: 60 Hz (16,666,667 ns) when caller passes 0.
// - Watchdog deadline: 2.5x frame period, clamped to [10 ms, 250 ms].
// - When HW VBL IRQs are armed and actively arriving (HwActive), the software
//   IOTimerEventSource suppresses duplicate deliveries and defers itself to
//   lastHwVblNs + watchdogTimeoutNs.
// - If no HW VBL arrives within watchdogTimeoutNs, the timer immediately falls
//   back to phase-locked timer delivery (TimerFallback) without stalling
//   DisplayLink.
// - If HW VBLs resume, the watchdog seamlessly recovers to HwActive, with a
//   half-period de-duplication guard so a HW edge right after a timer fallback
//   tick never produces a zero-delta double VBL callback.
constexpr uint64_t kDefaultPeriodNs = 16666667ull;
constexpr uint64_t kMinWatchdogNs = 10000000ull;   // 10 ms
constexpr uint64_t kMaxWatchdogNs = 250000000ull;  // 250 ms
constexpr unsigned kJitterBuckets = 6u;

inline uint64_t normalizePeriodNs(uint64_t periodNs) {
    if (periodNs < 1000000ull || periodNs > 100000000ull)
        return kDefaultPeriodNs;
    return periodNs;
}

inline uint64_t watchdogTimeoutNs(uint64_t periodNs) {
    const uint64_t p = normalizePeriodNs(periodNs);
    const uint64_t timeout = (p * 5ull) / 2ull;  // 2.5x frame period
    if (timeout < kMinWatchdogNs) return kMinWatchdogNs;
    if (timeout > kMaxWatchdogNs) return kMaxWatchdogNs;
    return timeout;
}

// Absolute jitter histogram buckets relative to nominal frame period:
//   [0]: < 100 us
//   [1]: 100 us .. < 250 us
//   [2]: 250 us .. < 500 us
//   [3]: 500 us .. < 1000 us
//   [4]: 1000 us .. < 2000 us
//   [5]: >= 2000 us
inline unsigned jitterBucket(uint64_t intervalNs, uint64_t expectedPeriodNs) {
    const uint64_t diff = intervalNs >= expectedPeriodNs
        ? (intervalNs - expectedPeriodNs)
        : (expectedPeriodNs - intervalNs);
    if (diff < 100000ull) return 0u;
    if (diff < 250000ull) return 1u;
    if (diff < 500000ull) return 2u;
    if (diff < 1000000ull) return 3u;
    if (diff < 2000000ull) return 4u;
    return 5u;
}

enum class WatchdogState : uint8_t {
    TimerOnly = 0,
    WaitingForFirstHw = 1,
    HwActive = 2,
    TimerFallback = 3,
};

enum class HwAction : uint8_t {
    Ignore = 0,
    SuppressOverlap = 1,
    Deliver = 2,
};

enum class TimerAction : uint8_t {
    DeliverTimer = 0,
    DeferWatchdog = 1,
    DeliverFallback = 2,
};

struct TimerDecision {
    TimerAction action = TimerAction::DeliverTimer;
    uint64_t nextWatchdogNs = 0;
};

struct Telemetry {
    WatchdogState state = WatchdogState::TimerOnly;
    uint32_t hwVblIrqs = 0;
    uint32_t hwVblDeliveries = 0;
    uint32_t timerFallbacks = 0;
    uint32_t hwRecoveries = 0;
    uint32_t hwSuppressedOverlaps = 0;
    uint64_t lastVblNs = 0;
    uint64_t periodNs = kDefaultPeriodNs;
    uint64_t lastIntervalNs = 0;
    uint64_t minIntervalNs = 0;
    uint64_t maxIntervalNs = 0;
    uint32_t jitterHist[kJitterBuckets] = {};
};

class Watchdog {
    WatchdogState state_ = WatchdogState::TimerOnly;
    bool hwArmed_ = false;
    bool havePrevHwEdge_ = false;
    bool lastDeliveryWasTimer_ = false;
    uint64_t armedAtNs_ = 0;
    uint64_t lastHwVblNs_ = 0;
    uint64_t lastDeliveredNs_ = 0;
    Telemetry tel_{};

    void resetIntervalStats(uint64_t periodNs) {
        havePrevHwEdge_ = false;
        tel_.periodNs = normalizePeriodNs(periodNs);
        tel_.lastIntervalNs = 0;
        tel_.minIntervalNs = 0;
        tel_.maxIntervalNs = 0;
        for (unsigned i = 0; i < kJitterBuckets; ++i) tel_.jitterHist[i] = 0u;
    }

public:
    WatchdogState state() const { return state_; }
    bool isHardwareArmed() const { return hwArmed_; }
    bool isHardwareActive() const { return hwArmed_ && state_ == WatchdogState::HwActive; }
    const Telemetry &telemetry() const { return tel_; }

    // Arm hardware VBL monitoring (startup, mode change completion, or wake).
    void arm(uint64_t nowNs, uint64_t periodNs) {
        hwArmed_ = true;
        armedAtNs_ = nowNs;
        state_ = WatchdogState::WaitingForFirstHw;
        tel_.state = state_;
        resetIntervalStats(periodNs);
    }

    // Mode switch: preserve lifetime counters, reset per-mode interval stats,
    // and wait for the first HW VBL at the new timing while timer keeps pacing.
    void onModeChange(uint64_t nowNs, uint64_t newPeriodNs, bool keepArmed) {
        if (keepArmed) {
            arm(nowNs, newPeriodNs);
        } else {
            disarm(newPeriodNs);
        }
    }

    // Power off / disarm: return cleanly to timer-only without counting a fallback.
    void disarm(uint64_t periodNs = 0) {
        hwArmed_ = false;
        havePrevHwEdge_ = false;
        state_ = WatchdogState::TimerOnly;
        tel_.state = state_;
        if (periodNs) tel_.periodNs = normalizePeriodNs(periodNs);
    }

    // Record a hardware DCN OTG0 VBlank IRQ arrival.
    HwAction onHardwareVBlank(uint64_t nowNs, uint64_t periodNs) {
        if (!hwArmed_) return HwAction::Ignore;
        tel_.hwVblIrqs++;
        // IRQ arrival and timer delivery run on different workloops. Do not
        // recover the watchdog or publish a timestamp older than its last tick.
        if (nowNs < armedAtNs_) return HwAction::Ignore;
        if (lastDeliveredNs_ && nowNs <= lastDeliveredNs_) {
            tel_.hwSuppressedOverlaps++;
            return HwAction::SuppressOverlap;
        }
        const uint64_t normPeriod = normalizePeriodNs(periodNs ? periodNs : tel_.periodNs);
        tel_.periodNs = normPeriod;

        if (havePrevHwEdge_ && nowNs > lastHwVblNs_) {
            const uint64_t interval = nowNs - lastHwVblNs_;
            tel_.lastIntervalNs = interval;
            if (tel_.minIntervalNs == 0ull || interval < tel_.minIntervalNs)
                tel_.minIntervalNs = interval;
            if (interval > tel_.maxIntervalNs)
                tel_.maxIntervalNs = interval;
            tel_.jitterHist[jitterBucket(interval, normPeriod)]++;
        }

        const bool recovering = (state_ == WatchdogState::TimerFallback);
        if (recovering) tel_.hwRecoveries++;

        lastHwVblNs_ = nowNs;
        havePrevHwEdge_ = true;
        tel_.lastVblNs = nowNs;
        state_ = WatchdogState::HwActive;
        tel_.state = state_;

        // Guard against double-delivering within half a frame of a timer tick
        // when transitioning from WaitingForFirstHw or TimerFallback to HwActive.
        if (lastDeliveryWasTimer_ && lastDeliveredNs_ != 0ull && nowNs >= lastDeliveredNs_ &&
            (nowNs - lastDeliveredNs_) < (normPeriod / 2ull)) {
            tel_.hwSuppressedOverlaps++;
            lastDeliveryWasTimer_ = false;
            return HwAction::SuppressOverlap;
        }

        lastDeliveredNs_ = nowNs;
        lastDeliveryWasTimer_ = false;
        tel_.hwVblDeliveries++;
        return HwAction::Deliver;
    }

    // Evaluate a software IOTimerEventSource wakeup.
    TimerDecision onTimerTick(uint64_t nowNs, uint64_t periodNs) {
        const uint64_t normPeriod = normalizePeriodNs(periodNs ? periodNs : tel_.periodNs);
        tel_.periodNs = normPeriod;
        const uint64_t timeout = watchdogTimeoutNs(normPeriod);

        if (!hwArmed_ || state_ == WatchdogState::TimerOnly) {
            lastDeliveredNs_ = nowNs;
            lastDeliveryWasTimer_ = true;
            return {TimerAction::DeliverTimer, 0ull};
        }

        if (state_ == WatchdogState::HwActive) {
            const uint64_t deadline = lastHwVblNs_ + timeout;
            if (nowNs < deadline) {
                return {TimerAction::DeferWatchdog, deadline};
            }
            // Hardware VBL deadline expired: seamlessly fall back to timer.
            state_ = WatchdogState::TimerFallback;
            tel_.state = state_;
            havePrevHwEdge_ = false;
            tel_.timerFallbacks++;
            lastDeliveredNs_ = nowNs;
            lastDeliveryWasTimer_ = true;
            return {TimerAction::DeliverFallback, 0ull};
        }

        if (state_ == WatchdogState::WaitingForFirstHw) {
            if (nowNs >= armedAtNs_ + timeout) {
                state_ = WatchdogState::TimerFallback;
                tel_.state = state_;
                havePrevHwEdge_ = false;
                tel_.timerFallbacks++;
            }
            lastDeliveredNs_ = nowNs;
            lastDeliveryWasTimer_ = true;
            return {TimerAction::DeliverFallback, 0ull};
        }

        // TimerFallback: keep delivering at phase-locked cadence until HW resumes.
        lastDeliveredNs_ = nowNs;
        lastDeliveryWasTimer_ = true;
        return {TimerAction::DeliverFallback, 0ull};
    }
};

}} // namespace rn_navi33::dcn_vbl_irq
#endif
