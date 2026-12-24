// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host-testable macOS IOPowerManagement (S3 sleep/wake) and clean DMA quiesce
// state machine for RedNaviProbe.
#ifndef REDNAVI_NAVI33_PM_SUSPEND_H
#define REDNAVI_NAVI33_PM_SUSPEND_H

#include <stdint.h>

namespace rn_navi33 { namespace pm_suspend {

// macOS IOPowerManagement power state indices registered via registerPowerDriver().
constexpr unsigned long kPowerStateOff   = 0ul; // S3 sleep / device D3
constexpr unsigned long kPowerStateOn    = 1ul; // Active D0
constexpr unsigned long kPowerStateCount = 2ul;

// Sentinel written to GC SCRATCH_REG0 on suspend so resume can distinguish
// DarkWake / shallow D0-retained sleep from true S3 cold power loss.
constexpr uint32_t kPmScratchSentinel = 0x524e504du; // "RNPM"

enum class Phase : uint8_t {
    Awake = 0,
    Suspending,
    Suspended,
    Resuming,
    Stopping,
    Stopped,
};

enum class ResumeKind : uint8_t {
    None = 0,
    DarkWakeShallow,
    ColdPowerLoss,
};

inline bool detectPowerLoss(uint32_t scratchReadback) {
    return scratchReadback != kPmScratchSentinel;
}

struct TransitionPlan {
    bool acceptTransition = false;
    bool blockNewSubmits = false;
    bool drainInFlightFences = false;
    bool disableDisplayIrqs = false;
    bool stopQueues = false;
    bool allowGfxOff = false;
    bool sendPrepareMp1Unload = false;
    bool writeScratchSentinel = false;
    bool disallowGfxOff = false;
    bool reinitAsic = false;
    bool rebindGartAndVm = false;
    bool restoreDisplayState = false;
    bool restoreDisplayAudioVrr = false;
    bool resumeSubmits = false;
    ResumeKind resumeKind = ResumeKind::None;
};

struct StateMachine {
    Phase phase = Phase::Awake;
    uint32_t suspendCount = 0u;
    uint32_t resumeCount = 0u;
    uint32_t shallowResumeCount = 0u;
    uint32_t coldResumeCount = 0u;
    uint32_t uncleanDrains = 0u;
    ResumeKind lastResumeKind = ResumeKind::None;

    bool canAcceptSubmit() const {
        return phase == Phase::Awake;
    }

    TransitionPlan beginSuspend(bool optInPm) {
        TransitionPlan p{};
        if (!optInPm || phase != Phase::Awake) return p;
        phase = Phase::Suspending;
        p.acceptTransition = true;
        p.blockNewSubmits = true;
        p.drainInFlightFences = true;
        p.disableDisplayIrqs = true;
        p.stopQueues = true;
        p.writeScratchSentinel = true;
        p.allowGfxOff = true;
        return p;
    }

    void completeSuspend(bool allFencesDrained) {
        if (phase != Phase::Suspending) return;
        if (!allFencesDrained) uncleanDrains++;
        phase = Phase::Suspended;
        suspendCount++;
    }

    TransitionPlan beginResume(bool hwLostPower) {
        TransitionPlan p{};
        if (phase != Phase::Suspended) return p;
        phase = Phase::Resuming;
        p.acceptTransition = true;
        p.disallowGfxOff = true;
        p.reinitAsic = hwLostPower;
        p.rebindGartAndVm = hwLostPower;
        p.restoreDisplayState = true;
        p.restoreDisplayAudioVrr = true;
        p.resumeSubmits = true;
        p.resumeKind = hwLostPower ? ResumeKind::ColdPowerLoss : ResumeKind::DarkWakeShallow;
        lastResumeKind = p.resumeKind;
        return p;
    }

    TransitionPlan beginResume() {
        return beginResume(false);
    }

    void completeResume() {
        if (phase != Phase::Resuming) return;
        phase = Phase::Awake;
        resumeCount++;
        if (lastResumeKind == ResumeKind::ColdPowerLoss) coldResumeCount++;
        else shallowResumeCount++;
    }

    TransitionPlan beginStop(bool sendMp1Unload) {
        TransitionPlan p{};
        if (phase == Phase::Stopped) return p;
        phase = Phase::Stopping;
        p.acceptTransition = true;
        p.blockNewSubmits = true;
        p.drainInFlightFences = true;
        p.disableDisplayIrqs = true;
        p.stopQueues = true;
        p.sendPrepareMp1Unload = sendMp1Unload;
        return p;
    }

    void completeStop(bool allFencesDrained) {
        if (!allFencesDrained) uncleanDrains++;
        phase = Phase::Stopped;
    }
};

}} // namespace rn_navi33::pm_suspend
#endif
