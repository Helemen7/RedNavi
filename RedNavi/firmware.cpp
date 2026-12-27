// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Compiled once for each die (Makefile): RN_FW_SET is the symbol, RN_FW_ASIC the die's name, RN_*_FW_H its headers, those that exist.
#include "firmware.h"

namespace {
#ifdef RN_PSP_FW_H
#include RN_PSP_FW_H
#endif
#ifdef RN_SMU_FW_H
#include RN_SMU_FW_H
#endif
#ifdef RN_GC_FW_H
#include RN_GC_FW_H
#endif
#ifdef RN_VCN_FW_H
#include RN_VCN_FW_H
#endif
#ifdef RN_DMUB_FW_H
#include RN_DMUB_FW_H
#endif

#ifdef RN_PSP_FW_H
static_assert(sizeof(kRNPspChain[0]) == sizeof(rn_psp_part), "gen_psp_fw_header.py and rn_psp_part differ");
#define RN_PSP_PARTS " psp"
#else
#define RN_PSP_PARTS ""
#endif
#ifdef RN_SMU_FW_H
#define RN_SMU_PARTS " smu"
#else
#define RN_SMU_PARTS ""
#endif
#ifdef RN_GC_FW_H
static_assert(sizeof(RNGcFw) == sizeof(rn_gc_part), "gen_gc_fw_header.py and rn_gc_part differ");
#define RN_GC_PARTS " gc"
#else
#define RN_GC_PARTS ""
#endif
#ifdef RN_VCN_FW_H
#define RN_VCN_PARTS " vcn"
#else
#define RN_VCN_PARTS ""
#endif
#ifdef RN_DMUB_FW_H
#define RN_DMUB_PARTS " dmub"
#else
#define RN_DMUB_PARTS ""
#endif
}

extern const struct rn_firmware RN_FW_SET = {
    .asic = RN_FW_ASIC,
    .parts = "RedNavi firmware for " RN_FW_ASIC ":" RN_PSP_PARTS RN_SMU_PARTS RN_GC_PARTS RN_VCN_PARTS RN_DMUB_PARTS ".",
#ifdef RN_PSP_FW_H
    .psp = reinterpret_cast<const rn_psp_part *>(kRNPspChain), .psp_count = sizeof(kRNPspChain) / sizeof(kRNPspChain[0]),
    .toc = kRNPspToc, .toc_size = sizeof(kRNPspToc),
#endif
#ifdef RN_SMU_FW_H
    .smu = kRNSmuFw, .smu_size = kRNSmuFwSize, .smu_version = kRNSmuFwVersion,
#endif
#ifdef RN_GC_FW_H
    .gc = reinterpret_cast<const rn_gc_part *>(kRNGcFw), .gc_count = kRNGcFwCount, .gc_blob = kRNGcFwBlob,
    .pfp_start = {kRNGcPfpStartLo, kRNGcPfpStartHi}, .me_start = {kRNGcMeStartLo, kRNGcMeStartHi}, .mec_start = {kRNGcMecStartLo, kRNGcMecStartHi},
    .mes0_start = {kRNMes0StartLo, kRNMes0StartHi}, .mes1_start = {kRNMes1StartLo, kRNMes1StartHi},
#endif
#ifdef RN_VCN_FW_H
    .vcn = kRNVcnFw, .vcn_size = kRNVcnFwSize,
#endif
#ifdef RN_DMUB_FW_H
    .dmub_signed = kRNDmubSigned, .dmub_signed_size = kRNDmubSignedSize,
    .dmub_inst = kRNDmubInst, .dmub_inst_size = kRNDmubInstSize, .dmub_block_size = kRNDmubBlockSize, .dmub_vbios_size = kRNDmubVbiosSize,
    .dmub_win = {
        {kRNDmubWin_INST_CONST_Off, kRNDmubWin_INST_CONST_Size}, {kRNDmubWin_STACK_Off, kRNDmubWin_STACK_Size}, {kRNDmubWin_VBIOS_Off, kRNDmubWin_VBIOS_Size},
        {kRNDmubWin_MAILBOX_Off, kRNDmubWin_MAILBOX_Size}, {kRNDmubWin_TRACEBUFF_Off, kRNDmubWin_TRACEBUFF_Size}, {kRNDmubWin_FW_STATE_Off, kRNDmubWin_FW_STATE_Size},
    },
#endif
};
