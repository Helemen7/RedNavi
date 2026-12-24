// SPDX-License-Identifier: BSD-3-Clause
// Host unit test for Navi 33 IOPowerManagement S3 suspend/resume and stop quiesce state machine.
#include "navi33_pm_suspend.h"

#include <cassert>
#include <cstdio>

int main() {
    using namespace rn_navi33::pm_suspend;

    StateMachine sm{};
    assert(sm.canAcceptSubmit());

    // Opt-in off: suspend transition is a no-op.
    assert(!sm.beginSuspend(false).acceptTransition);
    assert(sm.canAcceptSubmit());

    // Opt-in on: clean DarkWake shallow suspend/resume cycle (scratch sentinel preserved).
    assert(!detectPowerLoss(kPmScratchSentinel));
    assert(detectPowerLoss(0u));
    assert(detectPowerLoss(0xffffffffu));

    const TransitionPlan sp = sm.beginSuspend(true);
    assert(sp.acceptTransition && sp.blockNewSubmits && sp.drainInFlightFences &&
           sp.disableDisplayIrqs && sp.stopQueues && sp.writeScratchSentinel && sp.allowGfxOff);
    assert(!sm.canAcceptSubmit());
    sm.completeSuspend(true);
    assert(sm.phase == Phase::Suspended && sm.suspendCount == 1u && sm.uncleanDrains == 0u);

    const TransitionPlan rp = sm.beginResume(detectPowerLoss(kPmScratchSentinel));
    assert(rp.acceptTransition && rp.disallowGfxOff && !rp.reinitAsic && !rp.rebindGartAndVm &&
           rp.restoreDisplayState && rp.restoreDisplayAudioVrr && rp.resumeSubmits &&
           rp.resumeKind == ResumeKind::DarkWakeShallow);
    sm.completeResume();
    assert(sm.phase == Phase::Awake && sm.canAcceptSubmit() && sm.resumeCount == 1u &&
           sm.shallowResumeCount == 1u && sm.coldResumeCount == 0u);

    // Cold S3 power-loss resume (scratch sentinel wiped to 0) requests GART/VM rebind + ASIC reinit.
    assert(sm.beginSuspend(true).acceptTransition);
    sm.completeSuspend(true);
    const TransitionPlan crp = sm.beginResume(detectPowerLoss(0u));
    assert(crp.acceptTransition && crp.reinitAsic && crp.rebindGartAndVm &&
           crp.restoreDisplayState && crp.restoreDisplayAudioVrr &&
           crp.resumeKind == ResumeKind::ColdPowerLoss);
    sm.completeResume();
    assert(sm.phase == Phase::Awake && sm.resumeCount == 2u && sm.coldResumeCount == 1u);

    // Clean stop sequence.
    const TransitionPlan stopP = sm.beginStop(true);
    assert(stopP.acceptTransition && stopP.drainInFlightFences && stopP.sendPrepareMp1Unload);
    sm.completeStop(false);
    assert(sm.phase == Phase::Stopped && sm.uncleanDrains == 1u && !sm.canAcceptSubmit());

    std::puts("navi33_pm_suspend_test: ok");
    return 0;
}
