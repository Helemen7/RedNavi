// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_NAVI33_GFX_CG_H
#define REDNAVI_NAVI33_GFX_CG_H

// Graphics clock gating of GC 11.0.2 (Navi 33), the pure part: the register values that
// gfx_v11_0_update_gfx_clock_gating(true) of Linux leaves behind for a set of clock-gating
// flags, computed from the values the registers hold. No kernel includes; the probe kext and
// the host test share it.
//
// Why it matters: the bring-up switches the GUI idle interrupts off (as Linux does before the
// command processor is resumed) and never switched them back on, and it never enabled coarse
// grain clock gating. Measured on the RX 7600 on 2026-12-05 with a static screen and drained
// rings: GRBM_STATUS reads GUI_ACTIVE and CP_BUSY in every sample, the firmware reports 100 %
// graphics activity, and the card draws 54 W at the socket with nothing to do.
//
// The default flag set is the one a Linux capture of this card shows in the registers
// (docs/logs/navi33/rx7600-gigabyte/gc_sdma_regs_linux.txt): RLC_CGTT_MGCG_OVERRIDE 0x000605e7
// and RLC_CGCG_CGLS_CTRL 0x0000363f, which is coarse grain clock gating, coarse grain light
// sleep and the repeater fine grain gating, and CP_INT_CNTL_RING0 0x85fc0000, which has the
// four idle interrupts on. Field positions are those of gc_11_0_0_sh_mask.h.

#include <stdint.h>

namespace rn_navi33 {
namespace gfx_cg {

constexpr uint32_t kFlagCgcg = 1u << 0;            // AMD_CG_SUPPORT_GFX_CGCG
constexpr uint32_t kFlagCgls = 1u << 1;            // AMD_CG_SUPPORT_GFX_CGLS
constexpr uint32_t kFlagMgcg = 1u << 2;            // AMD_CG_SUPPORT_GFX_MGCG
constexpr uint32_t kFlagRepeaterFgcg = 1u << 3;    // AMD_CG_SUPPORT_REPEATER_FGCG
constexpr uint32_t kFlagSramFgcg = 1u << 4;        // AMD_CG_SUPPORT_GFX_FGCG
constexpr uint32_t kFlagPerfClk = 1u << 5;         // AMD_CG_SUPPORT_GFX_PERF_CLK
constexpr uint32_t kFlagsAll = 0x3fu;

// What the Linux capture of this card has in the registers.
constexpr uint32_t kFlagsCaptured = kFlagCgcg | kFlagCgls | kFlagRepeaterFgcg;
// What soc21.c gives GC 11.0.2 in current kernels.
constexpr uint32_t kFlagsSoc21 = kFlagsAll;

// RLC_CGTT_MGCG_OVERRIDE
constexpr uint32_t kOverrideRlcCgttSclk = 1u << 1;
constexpr uint32_t kOverrideGfxipMgcg = 1u << 2;
constexpr uint32_t kOverrideGfxipCgcg = 1u << 3;
constexpr uint32_t kOverrideGfxipCgls = 1u << 4;
constexpr uint32_t kOverrideGrbmCgttSclk = 1u << 5;
constexpr uint32_t kOverrideGfxipFgcg = 1u << 8;
constexpr uint32_t kOverrideGfxipRepeaterFgcg = 1u << 9;
constexpr uint32_t kOverridePerfmonClockState = 1u << 10;
// RLC_CGCG_CGLS_CTRL
constexpr uint32_t kCgcgEn = 1u << 0;
constexpr uint32_t kCglsEn = 1u << 1;
constexpr uint32_t kCglsRepCompansatDelayMask = 0x000000fcu;
constexpr uint32_t kCglsRepCompansatDelayShift = 2u;
constexpr uint32_t kCgcgGfxIdleThresholdMask = 0x07ffff00u;
constexpr uint32_t kCgcgGfxIdleThresholdShift = 8u;
// CP_RB_WPTR_POLL_CNTL: POLL_FREQUENCY 0x100, IDLE_POLL_COUNT 0x90
constexpr uint32_t kWptrPollValue = 0x00900100u;
// CP_INT_CNTL and CP_INT_CNTL_RING0/1: CMP_BUSY, CNTX_BUSY, CNTX_EMPTY, GFX_IDLE
constexpr uint32_t kIdleInterrupts = (1u << 18) | (1u << 19) | (1u << 20) | (1u << 21);
// SDMA0_RLC_CGCG_CTRL and SDMA1_RLC_CGCG_CTRL
constexpr uint32_t kSdmaCgcgIntEnable = 1u << 1;
// RLC_GPM_THREAD_ENABLE (gc_11_0_0_sh_mask.h): THREAD0_ENABLE (bit 0) | THREAD1_ENABLE (bit 1)
constexpr uint32_t kGpmThread0Enable = 1u << 0;
constexpr uint32_t kGpmThread1Enable = 1u << 1;
constexpr uint32_t kGpmThreadsEnable = kGpmThread0Enable | kGpmThread1Enable;

struct Registers {
    uint32_t mgcgOverride = 0u;      // RLC_CGTT_MGCG_OVERRIDE
    uint32_t cgcgCtrl = 0u;          // RLC_CGCG_CGLS_CTRL
    uint32_t wptrPollCntl = 0u;      // CP_RB_WPTR_POLL_CNTL
    uint32_t cpIntCntl = 0u;         // CP_INT_CNTL
    uint32_t cpIntCntlRing0 = 0u;    // CP_INT_CNTL_RING0
    uint32_t cpIntCntlRing1 = 0u;    // CP_INT_CNTL_RING1
    uint32_t sdma0CgcgCtrl = 0u;     // SDMA0_RLC_CGCG_CTRL
    uint32_t sdma1CgcgCtrl = 0u;     // SDMA1_RLC_CGCG_CTRL
    uint32_t gpmThreadEnable = 0u;   // RLC_GPM_THREAD_ENABLE
};

constexpr bool validFlags(uint32_t flags) {
    return flags != 0u && (flags & ~kFlagsAll) == 0u;
}

// The flag set a boot-arg value asks for: 1 is the captured set, 2 the soc21.c set, anything else none.
constexpr uint32_t flagsForBootArg(uint32_t value) {
    return value == 1u ? kFlagsCaptured : value == 2u ? kFlagsSoc21 : 0u;
}

// Whether the idle interrupts are part of a flag set (gfx_v11_0_update_gfx_clock_gating: any of MGCG, CGLS, CGCG).
constexpr bool wantsIdleInterrupts(uint32_t flags) {
    return (flags & (kFlagMgcg | kFlagCgls | kFlagCgcg)) != 0u;
}

// The registers after gfx_v11_0_update_gfx_clock_gating(adev, true) with these flags. sdmaInstances is the
// number of SDMA engines the driver runs (0: the SDMA registers are left alone).
inline Registers enable(const Registers &current, uint32_t flags, uint32_t sdmaInstances) {
    Registers next = current;
    if (!validFlags(flags)) return next;

    // gfx_v11_0_update_coarse_grain_clock_gating
    if (flags & (kFlagCgcg | kFlagCgls)) {
        next.gpmThreadEnable |= kGpmThreadsEnable;
        if (flags & kFlagCgcg) next.mgcgOverride &= ~kOverrideGfxipCgcg;
        if (flags & kFlagCgls) next.mgcgOverride &= ~kOverrideGfxipCgls;
        if (flags & kFlagCgcg) {
            next.cgcgCtrl &= ~kCgcgGfxIdleThresholdMask;
            next.cgcgCtrl |= (0x36u << kCgcgGfxIdleThresholdShift) | kCgcgEn;
        }
        if (flags & kFlagCgls) {
            next.cgcgCtrl &= ~kCglsRepCompansatDelayMask;
            next.cgcgCtrl |= (0xfu << kCglsRepCompansatDelayShift) | kCglsEn;
        }
        next.wptrPollCntl = kWptrPollValue;
        next.cpIntCntl |= kIdleInterrupts;
        if (sdmaInstances > 0u) next.sdma0CgcgCtrl |= kSdmaCgcgIntEnable;
        if (sdmaInstances > 1u) next.sdma1CgcgCtrl |= kSdmaCgcgIntEnable;
    }
    // gfx_v11_0_update_medium_grain_clock_gating
    if (flags & kFlagMgcg)
        next.mgcgOverride &= ~(kOverrideGrbmCgttSclk | kOverrideRlcCgttSclk | kOverrideGfxipMgcg);
    // gfx_v11_0_update_repeater_fgcg, gfx_v11_0_update_sram_fgcg, gfx_v11_0_update_perf_clk
    if (flags & kFlagRepeaterFgcg) next.mgcgOverride &= ~kOverrideGfxipRepeaterFgcg;
    if (flags & kFlagSramFgcg) next.mgcgOverride &= ~kOverrideGfxipFgcg;
    if (flags & kFlagPerfClk) next.mgcgOverride &= ~kOverridePerfmonClockState;
    // gfx_v11_0_enable_gui_idle_interrupt(true) on the two graphics pipes
    if (wantsIdleInterrupts(flags)) {
        next.cpIntCntlRing0 |= kIdleInterrupts;
        next.cpIntCntlRing1 |= kIdleInterrupts;
    }
    return next;
}

} // namespace gfx_cg
} // namespace rn_navi33

#endif
