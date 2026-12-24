// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Every rednavi_* boot-arg is read through rn_boot_arg(), by the three kexts (RedNavi, RedNaviFB, RedNaviAccel2). The table below is what they do when a boot-arg
// is not given. docs/BOOT_ARGS.md describes every boot-arg; tests/host/boot_args_doc_test.py keeps the two in step.
//
// The defaults hold only on a board that is verified for writing (write_ok in the ASIC table) and in a build with all its firmware: RedNaviProbe::probe decides and
// publishes the answer as the boolean property kRNDefaultsKey of the PCI device and of the probe. Anywhere else a boot-arg that is not given is unset, as before.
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

// rednavi_safe=1: the kexts read no boot-arg and take no default, so nothing is written to the card and the firmware's framebuffer stays. For recovery.
static inline bool rn_boot_safe() {
    uint32_t v = 0;
    return PE_parse_boot_argn("rednavi_safe", &v, sizeof(v)) && v != 0;
}

// PE_parse_boot_argn for a rednavi_* name: what the user gave wins (0 turns a stage off), then the table when `defaults`. False, with *value untouched, when there is neither.
static inline bool rn_boot_arg(bool defaults, const char *name, void *value, int size) {
    if (rn_boot_safe()) return false;
    if (PE_parse_boot_argn(name, value, size)) return true;
    if (!defaults || size != static_cast<int>(sizeof(uint32_t))) return false;
    for (const struct rn_boot_default &d : kRNBootDefaults)
        if (!strcmp(d.name, name)) { memcpy(value, &d.value, sizeof(d.value)); return true; }
    return false;
}

#endif
