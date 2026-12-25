// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Every rednavi_* boot-arg is read through rn_boot_arg(), by the three kexts (RedNavi, RedNaviFB, RedNaviAccel2). The table below is what they do when a boot-arg
// is not given. docs/BOOT_ARGS.md describes every boot-arg; tests/host/boot_args_doc_test.py keeps the two in step.
//
// A build carries the firmware of one die (RN_FW_ASIC, Makefile), and the table is that die's: kRNBootDefaults in a Navi 32 build, kRNBootDefaultsNavi33 in a Navi 33 one.
// The defaults hold only on a board of that die that the kext may drive (write_ok in the ASIC table; on Navi 33 the RX 7600, whose display is inherited from the GOP) and in a build
// with all its firmware: RedNaviProbe::probe decides and publishes the answer as the boolean property kRNDefaultsKey of the PCI device and of the probe. Anywhere else a boot-arg
// that is not given is unset, as before.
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
// The one default that depends on the board: rednavi_accel2_delay in seconds, from accel2_delay_s of the ASIC table. A number on the PCI device, set before kRNDefaultsKey.
#define kRNAccel2DelayKey "rednavi-accel2-delay"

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
    // Programs: who may open the GPU, and how much host memory it may wire
    {"rednavi_uc_anyone", 1}, {"rednavi_bo_budget_mb", 4096},
    // Display: inherit the pipe the firmware lit, all four connectors with hot plug, the framebuffer for macOS
    {"rednavi_hdmi", 1}, {"rednavi_dp_switch", 3}, {"rednavi_hpd_watch", 1}, {"rednavi_fb", 1}, {"rednavi_fb_exp", 63}, {"rednavi_fb_pmreg", 2},
    // Accelerator: these were verified together, not one by one
    {"rednavi_accel2", 3}, {"rednavi_accel2_exp", 127}, {"rednavi_accel2_pipe_class", 1}, {"rednavi_accel2_pipe_hand", 1}, {"rednavi_accel2_earlyreg", 1},
};

// The RX 7600 (Navi 33 build), from release/rx7600 (4c22a22a). Up to rednavi_accel2 this is the set darrenintr's RX 7600 has booted with since the bring-up ladder. The last three
// lines came with the ordered bring-up and the DCN 3.2.1 mode changes and are read off the code. Left out on purpose: rednavi_fb=1 (it forces the legacy bring-up; the inherited GOP
// pipe does not need it), rednavi_accel2_exp=127 of the RX 7800 XT (bit 5 keeps the display pipe's capabilities unpublished in the ordered bring-up), rednavi_mmhub, and every fan,
// voltage, overdrive and power-saving option. Not booted on hardware in this tree.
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
    // Programs: who may open the GPU
    {"rednavi_uc_anyone", 1},
    // Accelerator
    {"rednavi_accel2", 3},
    // Accelerator before framebuffer on the pipe the firmware lit; without it the legacy order runs
    {"rednavi_gop_ordered", 1},
    // Vertical blank interrupts
    {"rednavi_fb_exp", 16},
    // Mode changes, HDMI only
    {"rednavi_dcn321_edid", 1}, {"rednavi_dcn321_modeset", 2},
};

#ifndef RN_FW_ASIC
#define RN_FW_ASIC "Navi 32"
#endif
// The table of this build's die.
static inline bool rn_boot_navi33_build() { return !strcmp(RN_FW_ASIC, "Navi 33"); }

// rednavi_safe=1: the kexts read no boot-arg and take no default, so nothing is written to the card and the firmware's framebuffer stays. For recovery.
static inline bool rn_boot_safe() {
    uint32_t v = 0;
    return PE_parse_boot_argn("rednavi_safe", &v, sizeof(v)) && v != 0;
}

// PE_parse_boot_argn for a rednavi_* name: what the user gave wins (0 turns a stage off), then the table when `defaults`. False, with *value untouched, when there is neither.
// `navi33` picks the table; rn_boot_arg passes the build's.
static inline bool rn_boot_arg_in(bool navi33, bool defaults, const char *name, void *value, int size) {
    if (rn_boot_safe()) return false;
    if (PE_parse_boot_argn(name, value, size)) return true;
    if (!defaults || size != static_cast<int>(sizeof(uint32_t))) return false;
    const struct rn_boot_default *t = navi33 ? kRNBootDefaultsNavi33 : kRNBootDefaults;
    const size_t n = navi33 ? sizeof(kRNBootDefaultsNavi33) / sizeof(kRNBootDefaultsNavi33[0]) : sizeof(kRNBootDefaults) / sizeof(kRNBootDefaults[0]);
    for (size_t i = 0; i < n; i++)
        if (!strcmp(t[i].name, name)) { memcpy(value, &t[i].value, sizeof(t[i].value)); return true; }
    return false;
}
static inline bool rn_boot_arg(bool defaults, const char *name, void *value, int size) { return rn_boot_arg_in(rn_boot_navi33_build(), defaults, name, value, size); }

#endif
