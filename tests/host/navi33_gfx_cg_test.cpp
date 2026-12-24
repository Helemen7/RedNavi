// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include "navi33_gfx_cg.h"

#include <cassert>
#include <cstdio>

using namespace rn_navi33::gfx_cg;

int main() {
    // Reset values of gc_11_0_0_default.h and the interrupt enables the bring-up leaves on.
    Registers reset;
    reset.mgcgOverride = 0x000607ffu;
    reset.cgcgCtrl = 0x0001003cu;
    reset.wptrPollCntl = 0x00400000u;
    reset.cpIntCntl = 0u;
    reset.cpIntCntlRing0 = 0x85c00000u;
    reset.cpIntCntlRing1 = 0u;
    reset.sdma0CgcgCtrl = 0x00400000u;
    reset.sdma1CgcgCtrl = 0x00400000u;
    reset.gpmThreadEnable = 0x00000001u;

    // The captured flag set reproduces the registers of the Linux capture of this card.
    const Registers captured = enable(reset, kFlagsCaptured, 2u);
    assert(captured.mgcgOverride == 0x000605e7u);
    assert(captured.cgcgCtrl == 0x0000363fu);
    assert(captured.wptrPollCntl == 0x00900100u);
    assert(captured.cpIntCntl == kIdleInterrupts);
    assert(captured.cpIntCntlRing0 == 0x85fc0000u);
    assert(captured.cpIntCntlRing1 == kIdleInterrupts);
    assert(captured.sdma0CgcgCtrl == 0x00400002u);
    assert(captured.sdma1CgcgCtrl == 0x00400002u);
    assert(captured.gpmThreadEnable == 0x00000003u);

    // Without a running SDMA engine its registers are left alone; with one, only the first.
    const Registers noSdma = enable(reset, kFlagsCaptured, 0u);
    assert(noSdma.sdma0CgcgCtrl == reset.sdma0CgcgCtrl && noSdma.sdma1CgcgCtrl == reset.sdma1CgcgCtrl);
    assert(noSdma.mgcgOverride == captured.mgcgOverride && noSdma.cgcgCtrl == captured.cgcgCtrl);
    const Registers oneSdma = enable(reset, kFlagsCaptured, 1u);
    assert(oneSdma.sdma0CgcgCtrl == 0x00400002u && oneSdma.sdma1CgcgCtrl == reset.sdma1CgcgCtrl);

    // The soc21.c set also releases medium grain, SRAM fine grain and the performance monitor clock.
    const Registers full = enable(reset, kFlagsSoc21, 2u);
    assert(full.mgcgOverride == 0x000600c1u);
    assert(full.cgcgCtrl == captured.cgcgCtrl);
    assert(full.gpmThreadEnable == 0x00000003u);

    // Programming is idempotent, and a threshold already there is replaced, not or-ed.
    const Registers again = enable(captured, kFlagsCaptured, 2u);
    assert(again.mgcgOverride == captured.mgcgOverride && again.cgcgCtrl == captured.cgcgCtrl &&
           again.cpIntCntlRing0 == captured.cpIntCntlRing0 && again.wptrPollCntl == captured.wptrPollCntl &&
           again.gpmThreadEnable == captured.gpmThreadEnable);
    Registers odd = reset;
    odd.cgcgCtrl = 0x07ffffffu;
    assert(enable(odd, kFlagsCaptured, 0u).cgcgCtrl == 0x0000363fu);

    // Medium grain alone leaves the coarse grain machine off but still wants the idle interrupts.
    const Registers medium = enable(reset, kFlagMgcg, 0u);
    assert(medium.cgcgCtrl == reset.cgcgCtrl && medium.cpIntCntl == reset.cpIntCntl);
    assert(medium.mgcgOverride == (reset.mgcgOverride & ~0x26u));
    assert(medium.cpIntCntlRing0 == (reset.cpIntCntlRing0 | kIdleInterrupts));
    assert(medium.gpmThreadEnable == reset.gpmThreadEnable);
    const Registers repeater = enable(reset, kFlagRepeaterFgcg, 0u);
    assert(repeater.cpIntCntlRing0 == reset.cpIntCntlRing0 && repeater.mgcgOverride == 0x000605ffu);
    assert(repeater.gpmThreadEnable == reset.gpmThreadEnable);

    // Unknown or empty flag sets change nothing.
    const Registers none = enable(reset, 0u, 2u);
    assert(none.mgcgOverride == reset.mgcgOverride && none.cgcgCtrl == reset.cgcgCtrl &&
           none.cpIntCntlRing0 == reset.cpIntCntlRing0 && none.gpmThreadEnable == reset.gpmThreadEnable);
    const Registers bad = enable(reset, 0x40u, 2u);
    assert(bad.mgcgOverride == reset.mgcgOverride && bad.cgcgCtrl == reset.cgcgCtrl);
    assert(!validFlags(0u) && !validFlags(0x40u) && validFlags(kFlagsCaptured) && validFlags(kFlagsSoc21));

    assert(flagsForBootArg(0u) == 0u && flagsForBootArg(1u) == kFlagsCaptured && flagsForBootArg(2u) == kFlagsSoc21 &&
           flagsForBootArg(3u) == 0u);
    assert(wantsIdleInterrupts(kFlagCgcg) && wantsIdleInterrupts(kFlagCgls) && wantsIdleInterrupts(kFlagMgcg) &&
           !wantsIdleInterrupts(kFlagRepeaterFgcg | kFlagSramFgcg | kFlagPerfClk));

    std::puts("navi33_gfx_cg_test: PASS");
    return 0;
}
