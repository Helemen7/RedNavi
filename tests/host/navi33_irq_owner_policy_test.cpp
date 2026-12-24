// SPDX-License-Identifier: BSD-3-Clause
// The policy of the interrupt owner: who may own the interrupt of the compute
// queue on Navi 33, in which order the setup may happen, and how a wait for a
// fence is served.
#include <cassert>
#include <cstdio>

#include "navi33_irq_owner.h"

int main() {
    using namespace rn_navi33::irq_owner;

    Input input{};

    // Not the Navi 33: nobody owns the interrupt.
    input.navi33Card = false;
    input.optIn = true;
    input.queueMapped = true;
    assert(nextAction(input) == Action::Stop);
    assert(reasonFor(input) == Reason::NotNavi33);

    // The card is there, but the boot did not ask for it: the default boot
    // path must not touch the interrupt registers.
    input.navi33Card = true;
    input.optIn = false;
    assert(nextAction(input) == Action::Stop);
    assert(reasonFor(input) == Reason::NotOptedIn);

    // The queue is not mapped: there is nothing to interrupt.
    input.optIn = true;
    input.queueMapped = false;
    assert(nextAction(input) == Action::Stop);
    assert(reasonFor(input) == Reason::NoQueue);

    // The setup walks the steps in the order the policy says, and the driver
    // owns the interrupt only when the hardware is programmed. An earlier
    // version asked the policy whether it may own the interrupt before the
    // ring existed, and the answer was always no: the owner never came up.
    input.queueMapped = true;
    assert(nextAction(input) == Action::MapTheRing);
    input.ihRingMapped = true;
    assert(nextAction(input) == Action::LookForASource);
    input.sourceLookedUp = true;
    assert(nextAction(input) == Action::ProgramTheHardware);
    input.hardwareProgrammed = true;
    assert(nextAction(input) == Action::Done);
    assert(owns(input));
    assert(reasonFor(input) == Reason::NoPlatformSource);   // the platform gave no source

    // The platform gives the card a source: the owner is complete.
    input.sourceAttached = true;
    assert(nextAction(input) == Action::Done);
    assert(owns(input));
    assert(reasonFor(input) == Reason::Ready);

    // The owner is up only when the hardware is programmed.
    Input partial = input;
    partial.hardwareProgrammed = false;
    assert(!owns(partial));
    assert(reasonFor(partial) == Reason::ProgramFailed);

    // The wait: without the owner the fence word is polled, with it the
    // hardware interrupt ends the wait and the poll is the fallback.
    WaitPlan p = waitPlan(false, false);
    assert(p.mode == WaitMode::Poll);
    assert(p.pollIntervalMs == 1);
    assert(!p.watchRing && !p.watchPlatform);
    p = waitPlan(true, false);
    assert(p.mode == WaitMode::Interrupt);
    assert(p.pollIntervalMs >= 1);
    assert(p.watchRing);              // the entries the card writes
    assert(!p.watchPlatform);         // the platform delivers nothing
    p = waitPlan(true, true);
    assert(p.watchRing && p.watchPlatform);

    // The fence of a job asks for the interrupt only when the driver owns
    // it. Linux asks for it in every driver fence (amdgpu_fence.c: flags |
    // AMDGPU_FENCE_FLAG_INT), and gfx_v11_0_ring_emit_fence puts INT_SEL 2
    // into the packet, "send interrupt after write confirm".
    assert(kIntSelNone == 0);
    assert(kIntSelSendInterruptAfterWriteConfirm == 2);
    assert(releaseMemIntSel(false) == kIntSelNone);
    assert(releaseMemIntSel(true) == kIntSelSendInterruptAfterWriteConfirm);

    // What the platform offers: a message-signalled interrupt, a pin, or
    // nothing at all.
    assert(delivery(0, false) == Delivery::None);
    assert(delivery(kTypeMessaged, true) == Delivery::Messaged);
    assert(delivery(0x00000001, true) == Delivery::Legacy);

    // The source the driver attaches to: the message-signalled one when the
    // platform offers it, the first pin otherwise, and none when the
    // platform gives the card no interrupt source at all.
    const uint32_t none[8] = {kTypeNone, kTypeNone, kTypeNone, kTypeNone,
                              kTypeNone, kTypeNone, kTypeNone, kTypeNone};
    assert(chooseSource(none, 8) == -1);
    const uint32_t legacy[8] = {0x00000001, kTypeNone, 0x00000001, kTypeNone,
                                kTypeNone, kTypeNone, kTypeNone, kTypeNone};
    assert(chooseSource(legacy, 8) == 0);
    const uint32_t mixed[8] = {0x00000001, kTypeMessaged, kTypeNone, kTypeNone,
                               kTypeNone, kTypeNone, kTypeNone, kTypeNone};
    assert(chooseSource(mixed, 8) == 1);

    // The end-of-pipe interrupt of the compute pipe, and nothing else.
    assert(classify(kGfxClientId, kEopSourceId) == Source::EopInterrupt);
    assert(classify(kGfxClientId, kEopSourceId + 1) == Source::Unknown);
    assert(classify(kGfxClientId + 1, kEopSourceId) == Source::Unknown);
    assert(kEntryBytes == 32);

    std::puts("Actual runtime: the interrupt owner policy PASS");
    return 0;
}
