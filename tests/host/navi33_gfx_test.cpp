// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Run gfx11.cpp against a register log. Completion and faults are injected by
// the test. This checks ordering and admission, not GPU execution.
#include <assert.h>
#include <initializer_list>
#include <stdio.h>
#include <string.h>
#include "gfx11.h"
#include "gc_regs.h"
#include "mmhub_regs.h"

const rn_gc_offsets *rn_gc = &kRNGcOffsets_alt;
const rn_mmhub_offsets *rn_mmhub = &kRNMmhubOffsets_300;
static rn_device dev;
static rn_device *adev = &dev;
// Form the base index before expanding the register table macro.
#define GC(reg) (dev.reg_offset[RN_GC_HWIP][0][reg##_BASE_IDX] + (reg))
#define MM(reg) (dev.reg_offset[RN_MMHUB_HWIP][0][reg##_BASE_IDX] + (reg))
static constexpr u64 ring = 0x0c010000;
static constexpr u32 hdp = 0x10000 + 0xf7;
static constexpr u32 halt = 0x14000000, reset = 0x003c0000;
static constexpr rn_cp_start pc = {0x3000, 0x70000, 0x4000, 0x70001, 0x5000, 0x70002};

enum class Inject { None, Gated, NoRlc, Active, Busy, Halt, BadEntry, BadRing,
                    WrongBase, Mec, Resume, Slow, Stuck, Fault, Seed, StalePointer, Stall, LateFault };
static struct {
    u32 regs[0x10200], entries[8][2], mem[0x3000 / 4];
    unsigned writes, starts, releases, kicks, flushes, busyPolls, wrongOrder, delays;
    unsigned faultPipe, faultHalf;
    Inject inject;
} hw;

static int bank(u32 reg) {
    const u32 sel = hw.regs[GC(regGRBM_GFX_CNTL)];
    if (reg == GC(regCP_PFP_PRGRM_CNTR_START) || reg == GC(regCP_PFP_PRGRM_CNTR_START_HI)) {
        assert(sel < 2);
        return 2 * sel + (reg == GC(regCP_PFP_PRGRM_CNTR_START_HI));
    }
    if (reg == GC(regCP_ME_PRGRM_CNTR_START) || reg == GC(regCP_ME_PRGRM_CNTR_START_HI)) {
        assert(sel < 2);
        return 4 + 2 * sel + (reg == GC(regCP_ME_PRGRM_CNTR_START_HI));
    }
    if (reg == GC(regCP_MEC_RS64_PRGRM_CNTR_START) || reg == GC(regCP_MEC_RS64_PRGRM_CNTR_START_HI)) {
        assert(sel >= 4 && sel < 8);
        return 2 * sel + (reg == GC(regCP_MEC_RS64_PRGRM_CNTR_START_HI));
    }
    return -1;
}

extern "C" u32 rn_rreg32(rn_device *, u32 reg) {
    assert(reg < ARRAY_SIZE(hw.regs));
    const int n = bank(reg);
    if (n >= 0) {
        const u32 corrupt = hw.inject == Inject::BadEntry && unsigned(n) == hw.faultPipe * 2 + hw.faultHalf;
        return hw.entries[n/2][n%2] ^ corrupt;
    }
    if (reg == GC(regCP_STAT) && hw.releases) {
        if (hw.inject == Inject::Stuck || (hw.inject == Inject::Slow && hw.busyPolls++ < 9)) return 0x80828000;
    }
    if (reg == GC(regCP_GFX_HQD_BASE_HI) && hw.inject == Inject::WrongBase) return 1;
    if (reg == GC(regSCRATCH_REG0) && hw.inject == Inject::Seed) return 0xdeadbeef;
    if (reg == GC(regGCVM_L2_PROTECTION_FAULT_STATUS) &&
        (hw.inject == Inject::Fault || (hw.inject == Inject::LateFault && hw.kicks))) return 0xd32;
    if (dev.reg_offset[RN_MMHUB_HWIP][0][0]) {
        if (reg == MM(regMMVM_INVALIDATE_ENG17_SEM)) return 1u;
        if (reg == MM(regMMVM_INVALIDATE_ENG17_ACK)) return 1u;
    }
    return hw.regs[reg];
}

extern "C" void rn_wreg32(rn_device *, u32 reg, u32 value) {
    assert(reg < ARRAY_SIZE(hw.regs));
    ++hw.writes;
    const int n = bank(reg);
    if (n >= 0) {
        if ((hw.regs[GC(regCP_ME_CNTL)] & halt) != halt || !(hw.regs[GC(regCP_MEC_RS64_CNTL)] & 0x40000000)) ++hw.wrongOrder;
        hw.entries[n/2][n%2] = value;
        ++hw.starts;
        return;
    }
    if (reg == hdp) ++hw.flushes;
    if (reg == GC(regCP_MEC_RS64_CNTL) && !(value & 0x40000000)) {
        if (hw.starts != 16 || !hw.regs[GC(regCP_GFX_HQD_ACTIVE)]) ++hw.wrongOrder;
        if (hw.inject == Inject::Mec) value |= 0x40000000;
    }
    if (reg == GC(regCP_ME_CNTL)) {
        if (hw.inject == Inject::Halt) value &= ~halt;
        if (!(value & (halt | reset))) {
            ++hw.releases;
            if (hw.starts != 16 || !hw.regs[GC(regCP_GFX_HQD_ACTIVE)] || hw.regs[GC(regCP_MEC_RS64_CNTL)] != 0x3c000000) ++hw.wrongOrder;
            if (hw.inject == Inject::Resume) value |= halt;
        }
    }
    if (reg == GC(regCP_GFX_HQD_WPTR) && value) {
        ++hw.kicks;
        if (hw.flushes < 2 || hw.releases != 1 || hw.regs[GC(regGRBM_GFX_CNTL)] || hw.regs[GC(regCP_ME_CNTL)]) ++hw.wrongOrder;
        assert(value == 8 && hw.mem[0x1008/4] == 8 && hw.mem[0x100c/4] == 0);
        assert(hw.mem[0] == 0xc0017900 && hw.mem[1] == 0x40 && hw.mem[2] == 0xdeadbeef);
        if (hw.inject == Inject::Stall) hw.regs[GC(regCP_STAT)] = 0x80828000;
        else {
            hw.regs[GC(regSCRATCH_REG0)] = hw.mem[2];
            hw.regs[GC(regCP_GFX_HQD_RPTR)] = hw.mem[0x1000/4] = value;
        }
    }
    hw.regs[reg] = value;
}

static u32 &word(u64 off) {
    assert(off >= ring && off < ring + sizeof(hw.mem) && !(off & 3));
    return hw.mem[(off - ring) / 4];
}
extern "C" void rn_vram_wr32(rn_device *, u64 off, u32 val) { word(off) = val; }
extern "C" u32 rn_vram_rd32(rn_device *, u64 off) {
    if (hw.inject == Inject::BadRing && off == ring + 4) return 0;
    if (hw.inject == Inject::StalePointer && off == ring + 0x1008 && word(off)) return 0;
    return word(off);
}
extern "C" void rn_delay_us(unsigned long) { ++hw.delays; }
extern "C" void rn_sleep_ms(unsigned long) { ++hw.delays; }

static void prepare(Inject fault) {
    dev.reg_offset[RN_GC_HWIP][0][0] = 0x1260;
    dev.reg_offset[RN_GC_HWIP][0][1] = 0xa000;
    dev.reg_offset[RN_NBIO_HWIP][0][2] = hdp - 0xf7;
    memset(&hw, 0, sizeof(hw));
    memset(hw.mem, 0xa5, sizeof(hw.mem));
    hw.inject = fault;
    hw.regs[GC(regSDMA0_VERSION)] = fault == Inject::Gated ? 0 : 0x600;
    hw.regs[GC(regRLC_RLCS_BOOTLOAD_STATUS)] = fault == Inject::NoRlc ? ~0u : 0xc000001f;
    hw.regs[GC(regCP_GFX_HQD_ACTIVE)] = fault == Inject::Active;
    hw.regs[GC(regCP_STAT)] = fault == Inject::Busy ? 0x80828000 : 0;
    hw.regs[GC(regCP_ME_CNTL)] = 0x153c0000;
    hw.regs[GC(regCP_MEC_RS64_CNTL)] = 0x400f0000;
}

static rn_gfx_result run() {
    rn_gfx_result r = {};
    rn_gfx_ring_test(adev, RN_VRAM_MC_BASE, ring, 4096, &pc, &r, true);
    assert(!hw.wrongOrder && hw.delays < 5000 && !hw.regs[GC(regGRBM_GFX_CNTL)]);
    return r;
}

int main() {
    for (Inject f : {Inject::None, Inject::Slow}) {
        prepare(f);
        auto r = run();
        assert(r.ok && !r.init_error && r.verified_entries == 0xff && hw.kicks == 1);
        assert(r.rptr == 8 && r.rptr_shadow == 8 && r.wptr == 8 && r.scratch == 0xdeadbeef);
        assert(hw.entries[0][0] == 0xc00 && hw.entries[3][0] == 0x40001000 && hw.entries[7][0] == 0x80001400);
        for (auto &entry : hw.entries) assert(entry[1] == 0x1c000);
    }
    // A warm boot may already have the halt bits clear. None of the reset
    // pulses may run with the old control values, even in that case.
    prepare(Inject::None);
    hw.regs[GC(regCP_ME_CNTL)] = 0x013c0000;
    hw.regs[GC(regCP_MEC_RS64_CNTL)] = 0x3c000000;
    auto warm = run();
    assert(warm.ok && (warm.halted_me & halt) == halt && (warm.halted_mec & 0x40000000));
    for (unsigned i = 0; i < 16; ++i) {
        prepare(Inject::BadEntry);
        hw.faultPipe = i / 2;
        hw.faultHalf = i % 2;
        auto r = run();
        assert(!r.ok && r.init_error && r.verified_entries == (0xffu ^ (1u << (i / 2))));
        assert(!hw.releases && !hw.kicks);
    }
    for (Inject f : {Inject::Gated, Inject::NoRlc, Inject::Active, Inject::Busy, Inject::Halt, Inject::BadRing,
                     Inject::WrongBase, Inject::Mec, Inject::Resume, Inject::Stuck, Inject::Fault, Inject::Seed, Inject::StalePointer}) {
        prepare(f);
        auto r = run();
        assert(!r.ok && r.init_error && !hw.kicks);
        if (f == Inject::Gated || f == Inject::NoRlc || f == Inject::Busy) assert(!hw.writes);
        if (f == Inject::Active || f == Inject::Halt) assert(!hw.starts);
        if (f == Inject::Stuck) assert(r.pre_submit_stat == 0x80828000 && hw.delays >= 1000);
    }
    for (Inject f : {Inject::Stall, Inject::LateFault}) {
        prepare(f);
        auto r = run();
        assert(!r.ok && r.init_error && hw.kicks == 1);
        if (f == Inject::Stall) assert(r.step == 4 && r.rptr == 0 && r.wptr == 8 && r.scratch == 0xcafedead && r.cp_stat == 0x80828000);
        else assert(r.fault_status == 0xd32);
    }
    // The RX 7800 XT uses the primary GC 11.0.3 table, SDMA 6.0.3 and the
    // original resume sequence. Also exercise the unpaired Navi 33 path.
    for (const auto *table : {&kRNGcOffsets_primary, &kRNGcOffsets_alt}) {
        rn_gc = table;
        prepare(Inject::None);
        rn_gfx_result legacy = {};
        rn_gfx_constants_init(adev);
        assert(hw.starts == 0 && hw.regs[GC(regCP_ME_CNTL)] == 0x013c0000);
        rn_gfx_ring_test(adev, RN_VRAM_MC_BASE, ring, 4096, &pc, &legacy, false);
        assert(legacy.ok && hw.kicks == 1 && hw.starts == 16);
        assert(!legacy.verified_entries && !legacy.init_error);
        assert(legacy.rb0_base_hi_rd == ring + 0x2000);  // legacy diagnostic is MQD low
    }
    // MMHUB semaphore-guarded GART flush on both 3.0.0 (Navi 32) and 3.0.2 (Navi 33),
    // plus pre-MES fallback return code for rn_navi33_vm_invalidate_fast.
    for (const auto *mmTable : {&kRNMmhubOffsets_300, &kRNMmhubOffsets_302}) {
        rn_mmhub = mmTable;
        prepare(Inject::None);
        dev.reg_offset[RN_MMHUB_HWIP][0][0] = 0x2000;
        assert(rn_mmhub_gart_flush(adev) == 0);
        assert(hw.regs[MM(regMMVM_INVALIDATE_ENG17_REQ)] == 0x00f80001u);
        assert(hw.regs[MM(regMMVM_INVALIDATE_ENG17_SEM)] == 0u);
        assert((hw.regs[MM(regMMVM_L2_BANK_SELECT_RESERVED_CID2)] & (1u << 25)) != 0u);
        assert(rn_navi33_vm_invalidate_fast(adev, 0) < 0);
        assert(rn_navi33_vm_invalidate_fast(adev, 1) == 2);
    }
    rn_mmhub = &kRNMmhubOffsets_300;
    puts("navi33_gfx_test: ok");
    return 0;
}
