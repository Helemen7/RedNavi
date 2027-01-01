// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// AMD's firmware for one die, from the headers tools/gen_*_fw_header.py make (they are never committed). firmware.cpp is compiled once for each die with that die's headers, so
// one kext serves every card of the ASIC table and start() picks the set by the die the discovery table names. A part whose header was not there at build time is null.
#ifndef RN_FIRMWARE_H
#define RN_FIRMWARE_H

#include <stdint.h>

struct rn_psp_part { const char *name; uint32_t cmd, version; const uint8_t *data; uint32_t size; };
struct rn_gc_part { const char *name; uint32_t type, offset, size; };

// The windows of the DMCUB's block, in the order the generator lays them out.
enum rn_dmub_window : uint8_t {
    RN_DMUB_INST_CONST, RN_DMUB_STACK, RN_DMUB_VBIOS, RN_DMUB_MAILBOX, RN_DMUB_TRACEBUFF, RN_DMUB_FW_STATE, RN_DMUB_WINDOWS
};

struct rn_firmware {
    const char *asic;                                   // the name of the row in the ASIC table
    const char *parts;                                  // what this build has, for people and for scripts/package_release.sh

    const struct rn_psp_part *psp;                      // the chain up to the sOS
    uint32_t psp_count;
    const uint8_t *toc;
    uint32_t toc_size;

    const uint8_t *smu;
    uint32_t smu_size, smu_version;

    const struct rn_gc_part *gc;                        // GC, SDMA, RLC, IMU and MES images, at offset in gc_blob
    uint32_t gc_count;
    const uint8_t *gc_blob;
    uint32_t pfp_start[2], me_start[2], mec_start[2], mes0_start[2], mes1_start[2];      // program counters, low and high

    const uint8_t *vcn;
    uint32_t vcn_size;

    const uint8_t *dmub_signed;                         // for the PSP
    uint32_t dmub_signed_size;
    const uint8_t *dmub_inst;                           // the code alone
    uint32_t dmub_inst_size, dmub_block_size, dmub_vbios_size;
    struct { uint32_t off, size; } dmub_win[RN_DMUB_WINDOWS];
};

extern const struct rn_firmware kRNFirmwareNavi32, kRNFirmwareNavi33;

#endif
