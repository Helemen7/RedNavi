// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// ASIC profiles known to the probe, keyed by the versions in the card's IP discovery table. A matched board may still be read-only (`write_ok = 0`).
// A card that matches no row stays read-only (IP discovery and VBIOS dumps only).
// How to add a row: docs/ADDING_A_GPU.md.
#ifndef REDNAVI_ASIC_H
#define REDNAVI_ASIC_H

#include <stdint.h>

// Hardware IDs of the IP discovery table (Linux include/soc15_hw_ip.h).
#define RN_HWID_MP1   1
#define RN_HWID_THM   3
#define RN_HWID_GC    11
#define RN_HWID_MMHUB 34
#define RN_HWID_SDMA0 42
#define RN_HWID_MP0   255
#define RN_HWID_DMU   271

struct rn_ip_version {
    uint8_t major, minor, rev;
};

// What the Linux driver answered to DRM_AMDGPU_INFO on an ASIC (tools/linux_amdgpu_info_raw.py, tools/gen_linux_info_header.py).
// The user client answers RADV with it.
struct rn_drm_fw {
    uint32_t type, version, feature;
};
struct rn_drm_info {
    const uint8_t *dev_info;              // DEV_INFO
    uint32_t dev_info_size;
    const uint32_t *hw_ip_count;          // HW_IP_COUNT, one per IP type (10)
    const uint8_t (*hw_ip_info)[40];      // HW_IP_INFO of instance 0, one per IP type (10)
    const struct rn_drm_fw *fw;           // FW_VERSION
    uint32_t fw_count;
    const uint32_t *max_ibs;              // MAX_IBS, one per IP type
    uint32_t max_ibs_count;
};

// One register of the display replay (tools/gen_dcn_replay.py writes the tables).
struct RNReplayReg { unsigned char group; unsigned char baseIdx; unsigned short dword; unsigned int value; const char *name; };

// The connector the driver lights on a board: what the VBIOS display object table says about that path
// (docs/DC_PLAN.md, step 1) and the AUX engine its DDC line is on.
struct rn_dp_path {
    uint8_t aux;              // DCN AUX engine (0-based) the monitor answers on
    uint8_t phy_id;           // phyid of dig_transmitter_control_parameters_v1_6 (UNIPHY A = 0 ... E = 4)
    uint8_t hpd_sel;          // hpdsel of the same structure (HPD pin id)
    uint8_t connector_id;     // connector object id (19 is DisplayPort)
    uint8_t lanes;            // lanes wired to the connector
    uint8_t dig;              // DIG back end (and DP block) instance the connector's transmitter drives; the DIGn and DPn registers sit 0x100 dwords apart
};

// A DIG or DP register offset of instance `dig`, from the offset it has on instance 4 (the RX 7800 XT's, what the code was written with).
// dcn_3_2_0_offset.h places DIG0..DIG4 and DP0..DP4 at a stride of 0x100 dwords (DIG0_DIG_FE_CNTL 0x208b, DIG4_DIG_FE_CNTL 0x248b).
static inline uint32_t rn_dig_off(uint32_t dig4_offset, uint8_t dig) { return dig4_offset + (static_cast<int32_t>(dig) - 4) * 0x100; }

// The DIG4/DP4 offset of a DIG or DP register of any instance (0x208b is DIG0_DIG_FE_CNTL, the first register of the block that is used), 0 for a register outside the five blocks.
static inline uint32_t rn_dig4_off(uint32_t offset) { return offset >= 0x208b && offset < 0x258b ? 0x248b + (offset - 0x208b) % 0x100 : 0; }

// One HDMI connector: the UNIPHY (A = 0 ... E = 4, also the DIG back end), the stream encoder the firmware pairs with it, the HPD pin (0-based).
struct rn_hdmi_path { uint8_t phy, fe, hpd; };

// One board of an ASIC that somebody has run the driver on.
struct rn_asic_board {
    uint16_t pci_device;      // PCI device ID (vendor 0x1002); 0 ends the list
    const char *model;        // name System Information shows
    uint32_t vram_mb;         // "VRAM,totalMB" property of the PCI node
    const struct RNReplayReg *replay;   // display registers of one lit pipe on this board, in programming order (dcnReplay)
    uint32_t replay_count;
    struct rn_dp_path dp;     // the DisplayPort path the replay table drives
    uint32_t psp_tmr_mb;      // VRAM offset of the PSP TMR in MB (rednavi_psp_tmr=2): "reserve ... from 0x8..." in the Linux log of this board; 0 = not known
    // 1: the register offsets, firmware and layout constants compiled into the kext are those of this board, and the write stages may run on it (verified on the board).
    // 0: the board is known (it is named in the "asic" property and its Linux data is kept in the row) and the probe stays read-only on it.
    uint8_t write_ok;
    struct rn_dp_path dp_other;   // another DisplayPort connector the cable can move to from HDMI (lanes 0: none known)
    // DEV_INFO of this board where it is not the one in the drm_info of the ASIC (compute units, clocks, memory width differ between boards of one die); NULL: the ASIC's.
    // Only DEV_INFO: the firmware versions stay those of the ASIC's snapshot, because they describe the files the kext loads and not the ones a Linux machine had.
    const uint8_t *dev_info;
    uint32_t dev_info_size;
    struct rn_hdmi_path hdmi[2];  // the HDMI connectors the link can move between
    uint32_t accel2_delay_s;      // default of rednavi_accel2_delay on this board, in seconds; 0: the accelerator registers at once
    // 1: the kext takes over the display pipe the GOP lit at boot (read-only: timing and surface are read from the live pipe, nothing is programmed)
    // and publishes that surface as the framebuffer. Used for boards with no display replay of their own. 0 (the default): it does not.
    uint8_t inherit_gop;
    uint8_t clock_boost;      // default of rednavi_boost on this board (rn_boost.h): 1 where it has run
};

// How the probe sequences command-processor startup during the opt-in GC/GFX ring test.
enum rn_cp_init_policy : uint8_t {
    RN_CP_INIT_LEGACY = 0,       // legacy sequence (constants + CP resume before direct ring test; RX 7800 XT reference path)
    RN_CP_INIT_HALTED_RS64 = 1,  // keep CPs halted until RS64 entry points, ring, and HQD verify (Navi 33)
};

struct rn_asic {
    const char *name;                         // name of the die
    struct rn_ip_version gc, dcn, mp0, mp1, sdma;   // what the IP discovery table must say (GC, DMU, MP0, MP1, SDMA0)
    const struct rn_asic_board *boards;       // known boards; write_ok distinguishes hardware-validated write support
    const struct rn_drm_info *drm_info;       // answers of the DRM_AMDGPU_INFO queries
    // What the code paths of this ASIC were built from. Names only: the firmware and the register headers are compiled in
    // and not selected through the row yet. Published in the "asic" property so a report shows which ones a build used.
    const char *firmware;                     // linux-firmware files (amdgpu/), separated by spaces
    const char *reg_headers;                  // generated register headers and the Linux headers they come from
    const char *dev_info;                     // the DRM_AMDGPU_INFO answers of the Linux driver on this ASIC
    const char *display_ref;                  // the Linux register capture the display replay is generated from
    uint8_t cp_init;                          // enum rn_cp_init_policy
    uint8_t ladder_bringup;                   // 1: allows the opt-in staged bring-up ladder when write_ok == 0
    uint32_t smu_ref_driver_if;               // public reference SMU driver_if_version (0 = unchecked legacy)
};

// Each ASIC translation unit exports one profile; the registry is kept in asic.cpp.

// Position of the entry of instance 0 of a hardware ID in an IP discovery table, 0 when there is none.
// *base64 says whether the base addresses after the entry are 64 bits wide. Every read is bounds-checked.
uint32_t rn_disc_find_ip(const uint8_t *table, uint32_t len, uint16_t hw_id, bool *base64);

// Version of instance 0 of a hardware ID. False when the table has no such block.
bool rn_disc_ip_version(const uint8_t *table, uint32_t len, uint16_t hw_id, struct rn_ip_version *out);

// The row whose five IP versions all equal the table's and that lists the PCI device ID, or NULL.
// Boards of one die can share a device ID (the RX 7800 XT and the RX 7700 XT are both 1002:747E): with vram_mb not 0, a board matches only when the memory size
// the card reports (RCC_CONFIG_MEMSIZE, 16 MB under the nominal size on the boards seen) is within 64 MB of the row's. vram_mb 0 takes the first board of the ID.
// *board, when not NULL, receives the matching board.
const struct rn_asic *rn_asic_lookup(const uint8_t *table, uint32_t len, uint16_t pci_device, const struct rn_asic_board **board, uint32_t vram_mb = 0);

// Whether the kext drives the display of a board: a row with write_ok and a display replay matches the PCI device ID and the memory size (as in rn_asic_lookup).
// It decides which personality takes the card (RedNaviProbe::probe), before the IP discovery table is read, so the IP versions are not compared. A memory size of 0 (unread) is false.
bool rn_board_drives_display(uint16_t pci_device, uint32_t vram_mb);
// accel2_delay_s of the same board; 0 for a board the driver does not start on.
uint32_t rn_board_accel2_delay(uint16_t pci_device, uint32_t vram_mb);
// How the kext drives the display of a board, found by the PCI device ID and the memory size (as in rn_asic_lookup): RN_DISPLAY_OWN for a row with write_ok and a display replay
// (the kext programs the pipe), RN_DISPLAY_INHERIT for a row with inherit_gop (the kext takes over the pipe the GOP lit), RN_DISPLAY_NONE otherwise.
// It decides which personality takes the card (RedNaviProbe::probe), before the IP discovery table is read, so the IP versions are not compared. A memory size of 0 (unread) is RN_DISPLAY_NONE.
enum rn_display_path { RN_DISPLAY_NONE, RN_DISPLAY_OWN, RN_DISPLAY_INHERIT };
enum rn_display_path rn_board_display(uint16_t pci_device, uint32_t vram_mb);
const char *rn_display_mode_name(enum rn_display_path path);

// True when the IP discovery table reports MMHUB 3.0.2 (offset layout 0x80 lower than 3.0.0/3.0.1).
bool rn_mmhub_is_302(const uint8_t *table, uint32_t len);

// True when this ASIC profile opts into the halted-CP RS64 graphics startup sequence.
bool rn_asic_uses_halted_rs64(const struct rn_asic *asic);

static inline bool rn_dcn_is_320(const struct rn_asic *asic) {
    return asic && asic->dcn.major == 3 && asic->dcn.minor == 2 && asic->dcn.rev == 0;
}

static inline bool rn_dcn_is_321(const struct rn_asic *asic) {
    return asic && asic->dcn.major == 3 && asic->dcn.minor == 2 && asic->dcn.rev == 1;
}

// Select the GC register offsets (gc_regs.h, read through rn_gc) for a GC version: 11.0.3 has its own memory hub offsets; 11.0.0 to 11.0.2 use the gc_11_0_0 ones
// (Linux has no gc_11_0_2 headers). Returns 0 for a version without a table. Until it is called rn_gc points at the 11.0.3 table.
int rn_gc_select(struct rn_ip_version gc);

// GB_ADDR_CONFIG to use when the register reads 0 or all ones (GFXOFF, no GC base yet). It depends on the GC version only, never on the
// board or its VRAM size: 0x444 on GC 11.0.3 (Navi 32, what Linux reads on the RX 7800 XT), 0x343 on GC 11.0.2 (Navi 33). 0 for any other GC.
uint32_t rn_gb_addr_config_fallback(struct rn_ip_version gc);

#endif
