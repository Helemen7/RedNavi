// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Every rednavi_* boot-arg is read through rn_boot_arg(), by the three kexts (RedNavi, RedNaviFB, RedNaviAccel2). The table below is what they do when a boot-arg
// is not given. docs/BOOT_ARGS.md describes every boot-arg; tests/host/boot_args_doc_test.py keeps the two in step.
//
// The table is that of the card's die: kRNBootDefaults on Navi 32, kRNBootDefaultsNavi33 on Navi 33. The defaults hold only on a board the kext may drive (write_ok in the ASIC
// table; on Navi 33 the RX 7600, whose display is inherited from the GOP) and in a build with all the firmware of that die: RedNaviProbe::probe decides and publishes the answer on
// the PCI device and on the probe, as the boolean kRNDefaultsKey and as the number of the table, kRNBootSetKey. Anywhere else a boot-arg that is not given is unset.
#ifndef RN_BOOT_ARGS_H
#define RN_BOOT_ARGS_H

#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <pexpert/pexpert.h>
#else
extern "C" int PE_parse_boot_argn(const char *name, void *value, int size);      // the host test supplies it
#endif

#define kRNDefaultsKey "rednavi-defaults"
#define kRNBootSetKey "rednavi-defaults-set"            // enum rn_boot_set, set before kRNDefaultsKey
// The one default that depends on the board: rednavi_accel2_delay in seconds, from accel2_delay_s of the ASIC table. A number on the PCI device, set before kRNDefaultsKey.
#define kRNAccel2DelayKey "rednavi-accel2-delay"

enum rn_boot_set : uint32_t { RN_BOOT_NONE = 0, RN_BOOT_NAVI32 = 1, RN_BOOT_NAVI33 = 2 };

struct rn_boot_default { const char *name; uint32_t value; };

// The set the RX 7800 XT development machine boots with, without its self-tests. Change a value here only after a boot with it as a boot-arg.
static const struct rn_boot_default kRNBootDefaults[] = {
    // Firmware (PSP, SMU, GC, DMCUB)
    {"rednavi_psp_load", 1}, {"rednavi_psp_ring", 1}, {"rednavi_psp_toc", 1}, {"rednavi_psp_tmr", 2},
    {"rednavi_smu_load", 1}, {"rednavi_gc_load", 1}, {"rednavi_smu", 1}, {"rednavi_smu_enable", 1},
    {"rednavi_dmub_load", 1}, {"rednavi_dmub_psp", 1},
    // Graphics core: memory hubs, SDMA, command processor, doorbells, MES and its two queues, clock gating. Several names say "test" for historical reasons: they gate the bring-up itself.
    {"rednavi_sdma_test", 1}, {"rednavi_mmhub", 1}, {"rednavi_gc_init", 1}, {"rednavi_gfx_test", 1}, {"rednavi_compute_test", 1},
    {"rednavi_doorbell_test", 1}, {"rednavi_doorbell_s2a", 1}, {"rednavi_gc_awake", 1}, {"rednavi_mes_clean", 1}, {"rednavi_mes_step", 5},
    {"rednavi_gfx_queue", 1}, {"rednavi_gfx_cg", 1},
    // Video decoding (VCN); needs vcn_fw.h, without which only this stage is missing
    {"rednavi_vcn", 3},
    // Programs: who may open the GPU, how much host memory it may wire, and one TLB entry for up to 2 MB of a video memory buffer
    {"rednavi_uc_anyone", 1}, {"rednavi_bo_budget_mb", 4096}, {"rednavi_vm_fragments", 1},
    // Display: inherit the pipe the firmware lit, all four connectors with hot plug, the framebuffer for macOS
    {"rednavi_hdmi", 1}, {"rednavi_dp_switch", 3}, {"rednavi_hpd_watch", 1}, {"rednavi_fb", 1}, {"rednavi_fb_exp", 63}, {"rednavi_fb_pmreg", 2},
    // Accelerator: these were verified together, not one by one
    {"rednavi_accel2", 3}, {"rednavi_accel2_exp", 127}, {"rednavi_accel2_pipe_class", 1}, {"rednavi_accel2_pipe_hand", 1}, {"rednavi_accel2_earlyreg", 1},
};

// The RX 7600 (Navi 33), from release/rx7600 (4c22a22a). Up to rednavi_accel2 this is the set darrenintr's RX 7600 has booted with since the bring-up ladder. The last three
// lines came with the ordered bring-up and the DCN 3.2.1 mode changes and are read off the code. Left out on purpose: rednavi_fb=1 (it forces the legacy bring-up; the inherited GOP
// pipe does not need it), the other bits of the RX 7800 XT's rednavi_accel2_exp=127 (bit 5 keeps the display pipe's capabilities unpublished in the ordered bring-up), rednavi_mmhub, and every fan,
// voltage, overdrive and clock policy option. Booted as a whole on one RX 7600 (2026-12-30, docs/TEST_MACHINES.md).
static const struct rn_boot_default kRNBootDefaultsNavi33[] = {
    // The bring-up ladder, all of it: the board has no write_ok
    {"rednavi_ladder33", 4},
    // Firmware (PSP, SMU, GC)
    {"rednavi_psp_load", 1}, {"rednavi_psp_ring", 1}, {"rednavi_psp_toc", 1}, {"rednavi_psp_tmr", 2},
    {"rednavi_smu_load", 1}, {"rednavi_gc_load", 1}, {"rednavi_smu", 1}, {"rednavi_smu_enable", 1},
    // Graphics core: SDMA, command processor, doorbells, MES and its two queues
    {"rednavi_sdma_test", 1}, {"rednavi_gc_init", 1}, {"rednavi_gfx_test", 1}, {"rednavi_compute_test", 1},
    {"rednavi_doorbell_test", 1}, {"rednavi_doorbell_s2a", 1}, {"rednavi_gc_awake", 1}, {"rednavi_mes_clean", 1}, {"rednavi_mes_step", 5},
    {"rednavi_gfx_queue", 1},
    // Clock gating and the second SDMA engine: insideee's RX 7600 idles at 12 MHz and 33 W with it (2026-12-27, #105)
    {"rednavi_gfx_cg", 1},
    // Readings of the SMU (watts, clocks, temperatures, fan); Activity Monitor's "% GPU" comes with them
    {"rednavi_power_watch", 1},
    // Video decoding (VCN 4.0.4); needs navi33/vcn_fw.h, without which only this stage is missing
    {"rednavi_vcn", 3},
    // Programs: who may open the GPU
    {"rednavi_uc_anyone", 1},
    // Accelerator; bit 6 (64) names the OpenGL renderer, without which macOS offers OpenGL on the CPU only
    {"rednavi_accel2", 3}, {"rednavi_accel2_exp", 64},
    // Accelerator before framebuffer on the pipe the firmware lit; without it the legacy order runs
    {"rednavi_gop_ordered", 1},
    // Vertical blank interrupts
    {"rednavi_fb_exp", 16},
    // Mode changes, HDMI only
    {"rednavi_dcn321_edid", 1}, {"rednavi_dcn321_modeset", 2},
};

// rednavi_safe=1: the kexts read no boot-arg and take no default, so nothing is written to the card and the firmware's framebuffer stays. For recovery.
static inline bool rn_boot_safe() {
    uint32_t v = 0;
    return PE_parse_boot_argn("rednavi_safe", &v, sizeof(v)) && v != 0;
}

// PE_parse_boot_argn for a rednavi_* name: what the user gave wins (0 turns a stage off), then the table `set`. False, with *value untouched, when there is neither.
static inline bool rn_boot_arg(enum rn_boot_set set, const char *name, void *value, int size) {
    if (rn_boot_safe()) return false;
    if (PE_parse_boot_argn(name, value, size)) return true;
    if ((set != RN_BOOT_NAVI32 && set != RN_BOOT_NAVI33) || size != static_cast<int>(sizeof(uint32_t))) return false;
    const bool navi33 = set == RN_BOOT_NAVI33;
    const struct rn_boot_default *t = navi33 ? kRNBootDefaultsNavi33 : kRNBootDefaults;
    const size_t n = navi33 ? sizeof(kRNBootDefaultsNavi33) / sizeof(kRNBootDefaultsNavi33[0]) : sizeof(kRNBootDefaults) / sizeof(kRNBootDefaults[0]);
    for (size_t i = 0; i < n; i++)
        if (!strcmp(t[i].name, name)) { memcpy(value, &t[i].value, sizeof(t[i].value)); return true; }
    return false;
}

#endif
