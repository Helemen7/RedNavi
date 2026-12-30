// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// RedNavi probe (milestone M1): read-only. Matches the RX 7800 XT (Navi 32, 1002:747E),
// maps the register BAR, and logs what the GPU tells us about itself: PCI config, BAR sizes
// and the IP discovery table (the authoritative list of IP block versions).
//
// Second stage: reads the PSP (MP0) and SMU (MP1) mailbox registers, using the base addresses
// found in that table, to show what the VBIOS left running. Third stage: reads the MMHUB
// framebuffer location registers, which give the VRAM address as the GPU itself sees it (needed
// to hand buffers to the PSP bootloader). Results are logged and published as the
// "ip-discovery", "mailbox-regs" and "mmhub-regs" properties (ioreg -rn RedNaviProbe -l -x).
//
// Fourth stage (opt-in, writes to the GPU): with the boot-arg rednavi_psp_load=1 and a build that
// has RedNavi/psp_fw.h (see tools/gen_psp_fw_header.py), copies each PSP component (KDB, system
// driver, ..., secure OS) into VRAM and hands it to the PSP bootloader, in the order and with the
// handshake of psp_hw_start / psp_v13_0_bootloader_load_component in amdgpu. Stops at the first error.
// Fifth stage (opt-in, rednavi_psp_ring=1): asks the running secure OS to create the kernel-mode
// ring (psp_v13_0_ring_create). The sOS answering is the first proof that it accepts commands.
// Sixth stage (opt-in, rednavi_psp_cmd=1): sends one harmless command through that ring, the
// boot-config query (GFX_CMD_ID_BOOT_CFG, BOOTCFG_CMD_GET), and logs the response.
// Seventh stage (opt-in, rednavi_psp_toc=1): sends GFX_CMD_ID_LOAD_TOC with the TOC component of the
// PSP firmware file; the response carries the TMR size. amdgpu does not send SETUP_TMR on this PSP
// (boot_time_tmr and autoload are both set for MP0 13.0.10, see docs/PSP_BRINGUP.md).
//
// Ninth stage (read-only, always on): reads the DMCUB control, boot-status and mailbox registers
// (DCN 3.2, register offsets from dcn_3_2_0_offset.h, all at DMU base index 2) to see whether the
// VBIOS left a display microcontroller running. Published as "dmcub-regs".
//
// Seventh-and-a-half stage (opt-in, rednavi_psp_tmr=1): GFX_CMD_ID_SETUP_TMR with the size LOAD_TOC
// returned. For MP0 13.0.10 amdgpu sets boot_time_tmr = false, so it does send this (the Linux
// reference dmesg on this card shows "reserve 0xa700000 from 0x83e0000000 for PSP TMR").
//
// Eleventh stage (read-only, always on): reads the DCN hot-plug-detect registers (HPDn_DC_HPD_INT_STATUS,
// bit 1 = DC_HPD_SENSE, bit 4 = SENSE_DELAYED, and the raw pin levels in DC_GPIO_HPD_Y) to see which
// connectors have a monitor. Published as "hpd-regs".
//
// Twelfth stage (opt-in, rednavi_edid=1, writes the DCN AUX engines): runs a native DPCD read (16 bytes at
// 0x000) on each of the five AUX engines, as dce_aux.c does, to find the one wired to the monitor; on the
// first engine that ACKs it then reads the EDID with I2C-over-AUX at address 0x50. Published as
// "aux-probe" (per-engine status), "dpcd" and "edid" (tools/decode_edid.py).
//
// Thirteenth stage (opt-in, rednavi_dp_train=1, writes DCN and the sink): enables the DisplayPort transmitter
// of path 0 through the VBIOS command table (via DMUB) and runs the DP link training (clock recovery with
// TPS1, channel equalisation with TPS3 or TPS2) against the monitor over AUX4, the way link_dp_training.c does.
// The result is the sink's own verdict: DPCD 0x202-0x204 (CR_DONE, CHANNEL_EQ_DONE, SYMBOL_LOCKED, align).
// Published as "dp-train".
//
// Fifteenth stage (opt-in, rednavi_dcn_replay=N, writes the DCN pipe): replays the register state of a lit
// pipe captured on Linux (RedNavi/dcn_replay.h, tools/gen_dcn_replay.py) in nine groups: pixel clock DTO,
// OPTC clocks, OTG timing, OPP/FMT, MPC output, DIG/DP stream setup, OTG enable, test pattern, DP stream
// enable. N limits how many groups are applied (1 to 9), so the pipe can be brought up step by step. Needs
// the DP link trained first (rednavi_dp_train=1). Every group is logged and read back.
//
// Groups 10 to 14 of the replay add a plane: the probe writes a 1920x1080 XRGB8888 test image into VRAM
// (kRNScanoutVramOff, linear, pitch 7680 as the Linux text console uses), then replays the DCHUBBUB
// watermarks, DPP, MPC tree and HUBP configuration captured on Linux for that linear surface, points the
// primary surface address at the image and finally switches the pattern generator off.
//
// Fourteenth stage (UNSAFE, rednavi_dcn_dump_unsafe=1): reading every DCN 3.2 register of the list from macOS
// HANGS THE MACHINE (found on 2026-10-28; the console freezes with stale lines on screen). Kept only as a
// record; use tools/linux_dcn_dump.py, which reads the same list safely on Linux. Reads every DCN 3.2 register of tools/dcn32_reglist.txt
// (4366 registers) after everything else has run and publishes the values, in list order, as the "dcn-dump"
// property. tools/linux_dcn_dump.py produces the same list on Linux, so the two states can be diffed.
//
// Tenth stage (opt-in, writes to the GPU, rednavi_dmub_load=1 and a build with RedNavi/dmub_fw.h):
// stops the DMCUB the VBIOS left running, builds the DMUB memory block in VRAM, backdoor-loads the
// DAL firmware and releases the reset, mirroring dmub_srv_hw_init and the dmub_dcn32_* hooks in amdgpu.
// rednavi_dmub_cmd=1 then sends DMUB_CMD__QUERY_FEATURE_CAPS through inbox1 and reads the reply from
// the command slot (the mailbox ring is a 8 KiB array of 64 byte commands in the DMUB block).
// rednavi_dmub_psp=1 first hands the signed image to the PSP (GFX_CMD_ID_LOAD_IP_FW, type DMUB) and
// skips the backdoor load, which is how amdgpu loads it when load_type is PSP.
// rednavi_dmub_mode=1 programs VRAM offsets instead of MC addresses for the data windows.
//
// Eighth stage (read-only, always on): reads the VBIOS image from the PCI expansion ROM, which the
// DMUB framebuffer window needs (amdgpu_dm_dmub.c copies adev->bios into DMUB_WINDOW_3_VBIOS).
// Published as the "vbios" property (decode with tools/check_vbios.py). Enabling the ROM decode
// bit in config space is the only write.
//
// Without that boot-arg nothing is written to the GPU except the MM_INDEX/MM_DATA window used to
// read VRAM.

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <pexpert/pexpert.h>
#include "dcn_reglist.h"
#include "dcn_replay.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include "rn_dual_state.h"
#include "dual_read.h"
#include "dual_train.h"
#include "dual_rates.h"
#include "edid.h"
#include "rn_fan.h"
#include "mode_regs.h"
#include "hdmi_mode.h"
#define RN_DIG(off) rn_dig_off((off), board ? board->dp.dig : 4)   // a DIG/DP back end register of the board's DIG instance (asic.h)
#include "smu13.h"
#include <IOKit/IODMACommand.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "gfx11.h"
#include "hdmi_rates.h"
#include "rn_uapi.h"
#include "vram_pool.h"
#include "vmid_sched.h"
#include "rn_boost.h"
#include "splash_1920x1080.h"
#include "gc_regs.h"
#include "asic.h"
#include "rn_boot_args.h"
#include <rn/wait.h>
#include "display_log.h"
#include "rn_progress.h"
#include "rn_scanout_layout.h"
#include "rn_stage.h"
#include "rn_dp_stream.h"
#include "rn_audio.h"
#include "rn_monitor.h"
#include "rn_dsc.h"
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/IOMessage.h>
#include "navi33_dcn321.h"
#include "navi33_dp_train.h"
#include "navi33_modeset.h"
#include "navi33_multipipe.h"
#include "navi33_vbios_display.h"
#include "smu13_policy.h"
#include "rn/hooks.h"

#include "firmware.h"
extern const struct rn_asic kRNAsicNavi32;
extern const struct rn_asic kRNAsicNavi33;

// Log a step and give the console time to print it, so a hang shows the last step reached on screen.
#define RN_STEP(...) do { IOLog(__VA_ARGS__); IOSleep(40); } while (0)

#define kRNRegBar          5          // MMIO registers (512 KB on Navi 3x)
#define kRNVramBar         0          // VRAM aperture (size depends on Resizable BAR)

// Register byte offsets (dword index * 4) from amdgpu_discovery.c, "consistent across all the SOCs".
#define kRNRccConfigMemsize   (0xde3 * 4)    // VRAM size in MB (mmRCC_CONFIG_MEMSIZE)
#define kRNMp0C2pmsg33        (0x16061 * 4)  // bit 31 set once IFWI init is done (mmMP0_SMN_C2PMSG_33)

// IP discovery sits DISCOVERY_TMR_OFFSET below the end of VRAM and is DISCOVERY_TMR_SIZE long
// (amdgpu_discovery.h). BINARY_SIGNATURE is in include/discovery.h.
#define kRNDiscoveryTmrOffset (64 * 1024)
#define kRNDiscoveryTmrSize   (10 * 1024)
#define kRNBinarySignature    0x28211407u
#define kRNFallbackVramMB     (16u * 1024)  // RX 7800 XT, used if the memsize register reads 0 or all ones

// Hardware IDs in the discovery table (soc15_hw_ip.h).
#define kRNMp0C2pmsg35        0x063       // dword offsets from the MP0 base
#define kRNMp0C2pmsg36        0x064
#define kRNMp0C2pmsg58        0x07a
#define kRNPspBlLoadSos       0x20000u    // PSP_BL__LOAD_SOSDRV
#define kRNMp0C2pmsg81        0x091
#define kRNPspBlReady         0x80000000u
#define kRNVramMcBase         0x8000000000ull  // MMHUB FB_LOCATION_BASE 0x8000 << 24, read by probe stage 3
#define kRNPspBufVramOffset   0x40000000ull    // 1 GB into VRAM, 1 MB aligned, well clear of the table at the end
#define kRNPspRingVramOffset  0x40200000ull    // 4 KB ring, 2 MB into the staging area
#define kRNPspCmdVramOffset   0x40210000ull    // 4 KB command/response buffer, 4 KB aligned
#define kRNPspFenceVramOffset 0x40220000ull    // 4 KB fence buffer
#define kRNMp0C2pmsg67        0x083
#define kRNPspCmdSetupTmr     0x05u            // GFX_CMD_ID_SETUP_TMR
#define kRNPspTmrVramOffset   0x02000000ull    // 32 MB into VRAM: inside the 256 MB CPU-visible BAR0
#define kRNPspCmdLoadToc      0x20u            // GFX_CMD_ID_LOAD_TOC
#define kRNPspCmdBootCfg      0x22u            // GFX_CMD_ID_BOOT_CFG
#define kRNPspBootCfgGet      2u               // BOOTCFG_CMD_GET
#define kRNPspRingSize        0x1000u
#define kRNPspRingTypeKm      2u               // PSP_RING_TYPE__KM
#define kRNMp0C2pmsg64        0x080
#define kRNMp0C2pmsg69        0x085
#define kRNMp0C2pmsg70        0x086
#define kRNMp0C2pmsg71        0x087
#define kRNPspMboxMask        0x8000FFFFu      // response flag plus status bits
#define kRNCursor1VramOff     0x0A210000ull    // Navi 33 Pipe 1 hardware cursor image (64 KB right after Pipe 0 cursor); only on a board that inherits the GOP's pipe
#define kRNPipe1FlipVramOff   0x0A300000ull    // Navi 33 Pipe 1 extra flip surfaces (surfaces 4 & 5, 22 MB up to 0x0B900000); the CPU-visible pool starts behind them on such a board
#define kRNPipe1FlipVramEnd   0x0B900000ull
#define kRNPspBufSize         (1u << 20)
#define kRNHwIdMp1            1
#define kRNHwIdMmhub          34
#define kRNHwIdDmu            271
#define kRNDmubBlockVramOff   0x50000000ull    // 1.25 GB into VRAM
#define kRNPspCmdLoadIpFw     0x06u            // GFX_CMD_ID_LOAD_IP_FW
#define kRNPspFwTypeDmub      51u              // GFX_FW_TYPE_DMUB
#define kRNPspFwTypeSmu       18u              // GFX_FW_TYPE_SMU
#define kRNPspCmdAutoloadRlc  0x21u            // GFX_CMD_ID_AUTOLOAD_RLC
#define kRNHwIdGc             11
#define kRNHwIdVcn            12               // UVD_HWID: VCN 4.0.0 (Navi 32) / VCN 4.0.4 (Navi 33)
#define kRNDmubGpintStopFw    0x10020000u      // status 1, command DMUB_GPINT__STOP_FW (2)
#define kRNDmubStopResponse   0xDEADDEADu
#define kRNDmubCw0Base        0x60000000u
#define kRNDmubCw1Base        0x61000000u
#define kRNDmubCw3Base        0x63000000u
#define kRNDmubCw4Base        0x64000000u
#define kRNDmubCw5Base        0x65000000u
#define kRNDmubCw6Base        0x66000000u
#define kRNDmubRegion5Base    0xA0000000u
#define kRNDmubRbSize         8192u
#define kRNDmubTraceEntryOff  16u
#define kRNHwIdMp0            255
#define kRNHwIdOsssys         40
#define kRNHwIdNbif           108

// Mailbox registers: dword offsets from the IP base address, taken from mp_13_0_0_offset.h
// (PSP, used by psp_v13_0.c) and smu_v13_0.c (SMU message, argument and response).
struct RNMailboxReg {
    const char *name;
    uint16_t hwId;
    uint32_t dword;
    uint32_t baseIdx;   // which of the block's base addresses the offset is relative to
};
static const RNMailboxReg kRNMailboxRegs[] = {
    {"MP0_C2PMSG_33", kRNHwIdMp0, 0x061},  // bit 31: IFWI init done
    {"MP0_C2PMSG_35", kRNHwIdMp0, 0x063},  // bootloader command / status, bit 31: ready
    {"MP0_C2PMSG_36", kRNHwIdMp0, 0x064},  // bootloader address
    {"MP0_C2PMSG_64", kRNHwIdMp0, 0x080},  // ring command / response
    {"MP0_C2PMSG_67", kRNHwIdMp0, 0x083},  // ring write pointer
    {"MP0_C2PMSG_71", kRNHwIdMp0, 0x087},  // ring size
    {"MP0_C2PMSG_81", kRNHwIdMp0, 0x091},  // sOS alive when not zero
    {"MP1_C2PMSG_66", kRNHwIdMp1, 0x282},  // SMU message
    {"MP1_C2PMSG_82", kRNHwIdMp1, 0x292},  // SMU argument
    {"MP1_C2PMSG_90", kRNHwIdMp1, 0x29a},  // SMU response, 1 means OK
};

// MMHUB 3.0 registers (mmhub_3_0_0_offset.h). FB_BASE, FB_TOP and FB_OFFSET are 24-bit values in
// units of 16 MB (mmhub_v3_0_get_fb_location and _get_mc_fb_offset shift them left by 24).
static const RNMailboxReg kRNMmhubRegs[] = {
    {"MMHUB_FB_LOCATION_BASE", kRNHwIdMmhub, 0x8ec},
    {"MMHUB_FB_LOCATION_TOP",  kRNHwIdMmhub, 0x8ed},
    {"MMHUB_FB_OFFSET",        kRNHwIdMmhub, 0x8d7},
    {"MMHUB_AGP_BASE",         kRNHwIdMmhub, 0x8f0},
    {"MMHUB_AGP_BOT",          kRNHwIdMmhub, 0x8ef},
    {"MMHUB_AGP_TOP",          kRNHwIdMmhub, 0x8ee},
};
// MMHUB 3.0.2 (Navi 33, ip_discovery of the RX 7600): the same registers at an offset 0x80 lower than in 3.0.0/3.0.1 (Linux mmhub_3_0_2_offset.h: regMMMC_VM_FB_LOCATION_BASE 0x086c against 0x08ec). Read from the Linux headers, not yet run on a Navi 33: the first run read 0xffffffff with the 3.0.0 offsets.
static const RNMailboxReg kRNMmhubRegs302[] = {
    {"MMHUB_FB_LOCATION_BASE", kRNHwIdMmhub, 0x86c},
    {"MMHUB_FB_LOCATION_TOP",  kRNHwIdMmhub, 0x86d},
    {"MMHUB_FB_OFFSET",        kRNHwIdMmhub, 0x857},
    {"MMHUB_AGP_BASE",         kRNHwIdMmhub, 0x870},
    {"MMHUB_AGP_BOT",          kRNHwIdMmhub, 0x86f},
    {"MMHUB_AGP_TOP",          kRNHwIdMmhub, 0x86e},
};

// DMCUB registers (dcn_3_2_0_offset.h), relative to base index 2 of the DMU block. DMCUB_SCRATCH0 is
// the firmware boot status (dmub_fw_boot_status in dmub_cmd.h); DMCUB_CNTL.DMCUB_ENABLE is bit 0 in
// the amdgpu field definitions and DMCUB_SEC_CNTL.DMCUB_SEC_RESET is the reset bit.
static const RNMailboxReg kRNDmcubRegs[] = {
    {"DMCUB_CNTL",         kRNHwIdDmu, 0x1f6, 2},
    {"DMCUB_CNTL2",        kRNHwIdDmu, 0x200, 2},
    {"DMCUB_SEC_CNTL",     kRNHwIdDmu, 0x1ce, 2},
    {"DMCUB_SCRATCH0",     kRNHwIdDmu, 0x1e3, 2},
    {"DMCUB_SCRATCH1",     kRNHwIdDmu, 0x1e4, 2},
    {"DMCUB_SCRATCH2",     kRNHwIdDmu, 0x1e5, 2},
    {"DMCUB_INBOX1_WPTR",  kRNHwIdDmu, 0x1d6, 2},
    {"DMCUB_INBOX1_RPTR",  kRNHwIdDmu, 0x1d7, 2},
    {"DMCUB_OUTBOX1_WPTR", kRNHwIdDmu, 0x1de, 2},
    {"DMCUB_GPINT_DATAOUT", kRNHwIdDmu, 0x1f9, 2},
    {"DMCUB_REGION3_CW0_OFFSET", kRNHwIdDmu, 0x1b5, 2},
};

static const RNMailboxReg kRNHpdRegs[] = {
    {"HPD0_INT_STATUS", kRNHwIdDmu, 0x1f14, 2}, {"HPD0_CONTROL", kRNHwIdDmu, 0x1f16, 2},
    {"HPD1_INT_STATUS", kRNHwIdDmu, 0x1f1c, 2}, {"HPD1_CONTROL", kRNHwIdDmu, 0x1f1e, 2},
    {"HPD2_INT_STATUS", kRNHwIdDmu, 0x1f24, 2}, {"HPD2_CONTROL", kRNHwIdDmu, 0x1f26, 2},
    {"HPD3_INT_STATUS", kRNHwIdDmu, 0x1f2c, 2}, {"HPD3_CONTROL", kRNHwIdDmu, 0x1f2e, 2},
    {"HPD4_INT_STATUS", kRNHwIdDmu, 0x1f34, 2}, {"HPD4_CONTROL", kRNHwIdDmu, 0x1f36, 2},
    {"DC_GPIO_HPD_MASK", kRNHwIdDmu, 0x28f4, 2}, {"DC_GPIO_HPD_A", kRNHwIdDmu, 0x28f5, 2},
    {"DC_GPIO_HPD_EN", kRNHwIdDmu, 0x28f6, 2}, {"DC_GPIO_HPD_Y", kRNHwIdDmu, 0x28f7, 2},
};

static void rnPublish(IOService *svc, const char *property, const char *const *names, const uint32_t *vals, unsigned n) {
    OSDictionary *out = OSDictionary::withCapacity(n);
    if (!out) return;
    for (unsigned i = 0; i < n; i++) {
        OSNumber *num = OSNumber::withNumber(static_cast<uint64_t>(vals[i]), 64);
        if (num) { out->setObject(names[i], num); num->release(); }
    }
    svc->setProperty(property, out);
    out->release();
}

static uint64_t gMesBaseUsed = 0x0C400000;   // base of the MES working area of this boot (a VRAM offset, or the logical offset of the host buffer)

static void rnPublishOne(OSDictionary *d, const char *key, uint64_t v) {
    OSNumber *n = OSNumber::withNumber(v, 64);
    if (n) { d->setObject(key, n); n->release(); }
}

class IOAccelRedNaviClient;

class RedNaviDisplayHead;
class RedNaviHead;

static uint64_t uptimeNs() { uint64_t t, ns; clock_get_uptime(&t); absolutetime_to_nanoseconds(t, &ns); return ns; }
static uint32_t rnUptimeMs() { return static_cast<uint32_t>(uptimeNs() / 1000000u); }

class RedNaviProbe : public IOService {
    OSDeclareDefaultStructors(RedNaviProbe)
    friend class RedNaviHead;

    IOPCIDevice *pci {nullptr};
    IOMemoryMap *regs {nullptr};
    IOBufferMemoryDescriptor *hostBuf {nullptr};   // system memory the GPU reaches through the GART (rednavi_gart_test)
    IODMACommand *hostDma {nullptr};
    uint64_t hostBus {0};                          // its bus address as the device must use it
    uint32_t hostBusLen {0};
    // Buffer objects: pages of host memory with an address in the GART window that is never reused (see docs/COMPAT.md on remapping).
    // gpuVa: the buffer's address in the GART window (0 for a buffer that is not mapped there); bus: the bus address of each of its 4 KB pages, from which the user address spaces get their PTEs.
    // A VRAM buffer has no md/dma/bus: vramOff is its offset in VRAM (physically contiguous, 4 KB aligned), dom is RN_BO_VRAM or RN_BO_VRAM_VISIBLE, and a visible one has vmd, the
    // sub-range of the PCI aperture it occupies, which is what the caller maps. A slot is free when size is 0.
    struct RNBo { IOBufferMemoryDescriptor *md; IODMACommand *dma; uint64_t gpuVa; uint32_t size; uint64_t *bus; bool gart; IOMemoryDescriptor *vmd; uint64_t vramOff; uint32_t dom; bool fixed; IOMemoryDescriptor *umd; uint32_t mapRefs; bool dying; };   // umd: a buffer over a caller's memory (RN_UC_BO_USERPTR), wired by prepare(); md is then null
    VramPool devPool, visPool;
    IODeviceMemory *bar0Mem {nullptr};                    // the PCI aperture of VRAM (BAR0), whose first visPool.. bytes the CPU reaches
    int createVramBo(uint32_t size, bool visible);
    bool fbReady {false};                          // the display surface exists (rednavi_fb=1)
    int createScanoutBo(uint32_t surface);
    uint32_t scanoutSurfaces() const;              // 1 to 3: how many surfaces of the current mode fit, for programs
    uint32_t scanoutPool() const { return inheritPipe ? scanoutSurfaces() : rn_scanout_pool(scanoutStride()); }      // with those for a second head
    uint64_t scanoutStride() const;
    uint64_t scanoutOff(uint32_t surface) const {
        if (inheritPipe && dcn321FlipEnabled)
            return surface == 0u ? scanoutBase : (kRNScanoutVramOff + static_cast<uint64_t>(surface - 1u) * scanoutStride());
        if (inheritPipe) return scanoutBase + static_cast<uint64_t>(surface) * scanoutStride();
        return rn_scanout_offset(surface, scanoutStride());
    }
    uint64_t scanoutBase {kRNScanoutVramOff};     // VRAM offset of surface 0: ours, or the surface the GOP left on the inherited pipe
    bool inheritPipe {false};                      // the display is the pipe the GOP lit (inherit_gop): read, never programmed; one surface unless dcn321FlipEnabled
    bool dcn321FlipEnabled {false};                // DCN 3.2.1 inheritPipe triple-buffered HUBP0 vsync flip (surfaces 1..2 at kRNScanoutVramOff; opt-out rednavi_inherit_flip=0)
    uint32_t inheritFlipCount {0};
    uint32_t dcn321ModeResets {0};
    bool inheritFbPending {false};                 // inheritGopPipe() succeeded; publish rednavi-fb-ready only after acceleration queues come up
    uint64_t dcn321Pipe1AllocOff(uint64_t surfBytes, uint64_t bar0Len);
    // Ring map of IOSurfaceID -> display head index recorded by RedNaviAccel2::performTransaction,
    // queried via RN_PRESENT_QUERY_HEAD so Metal direct scanout routes same-resolution dual monitors accurately.
    static constexpr uint32_t kSurfHeadCap = 32;
    uint32_t surfHeadIds[kSurfHeadCap] {};
    uint8_t surfHeadVals[kSurfHeadCap] {};
    uint32_t surfHeadNext {0};
    void recordSurfHead(uint32_t id, uint32_t head);
    bool lookupSurfHead(uint32_t id, uint32_t *headOut);
    bool isKnownSurfHead(uint32_t id, uint32_t head) const;
    bool inheritGopPipe();
    void dcn321DetectAndReadEdid(uint32_t b1, uint32_t b2);
    bool dcn321I2cReadBlock(uint32_t b2, uint32_t line, uint8_t segment, uint8_t offset, uint8_t *buf, uint32_t len);
    bool dcn321I2cTransfer(uint32_t b2, uint32_t line, uint8_t addr7, const uint8_t *wrBuf, uint32_t wrLen, uint8_t *rdBuf, uint32_t rdLen);
    bool dcn321GuardArmed();
    void dcn321GuardSet(const char *state);
    bool dcn321AttachDmub(uint32_t b2);
    bool dcn321DmubCmd(const uint8_t *cmd);
    bool dcn321ScdcWriteTmds(uint32_t b2, uint32_t line, uint8_t config);
    bool dcn321MeasureTiming(uint32_t b2, rn_mode &out);
    void dcn321PublishModeset(uint32_t reason);
    void dcn321PrepareModeset(uint32_t b1, uint32_t b2, const rn_navi33::modeset::ActiveLink &link, uint8_t ddcLine, uint32_t edidBytes);
    bool dcn321ProgramMode(const rn_mode &m, rn_mode *measured, bool writeSize, bool restoring);
    IOReturn dcn321SetModeLive(uint32_t index);
    void dcn321ProbeDp();
    bool dcn321BringUpSecondaryHdmi(uint32_t b1, uint32_t b2, uint32_t b3, uint8_t dig, uint8_t phy, uint8_t hpd, uint8_t ddc, const rn_edid_info &edid, const uint8_t *rawEdid, uint32_t rawEdidBytes);
    bool dcn321BringUpSecondaryDp(uint32_t b1, uint32_t b2, uint32_t b3, uint8_t dig, uint8_t phy, uint8_t hpd, uint8_t aux, const rn_navi33::dp_train::SinkCaps &caps, const rn_edid_info &edid, const uint8_t *rawEdid, uint32_t rawEdidBytes);
    bool gopScaled {false};
    uint32_t gopFbWidth {0}, gopFbHeight {0};
    RedNaviDisplayHead *headNub1 {nullptr};
    void publishSecondaryHead(bool queuesReady);
    bool dcn321Pipe1Active {false};
    rn_mode dcn321Pipe1Mode {};
    uint32_t dcn321Pipe1Pitch {0};
    uint64_t dcn321Pipe1ScanoutOff {0};
    uint64_t dcn321Pipe1Stride {0};
    bool dcn321Pipe1FlipEnabled {false};
    uint32_t pipe1FlipCount {0};
    uint64_t pipe1SurfaceOff(uint32_t slot) const {
        return slot == 0u ? dcn321Pipe1ScanoutOff : (kRNPipe1FlipVramOff + static_cast<uint64_t>(slot - 1u) * dcn321Pipe1Stride);
    }
    uint8_t dcn321Pipe1Dig {0}, dcn321Pipe1Fe {1}, dcn321Pipe1Hpd {2}, dcn321Pipe1Ddc {2};
    uint8_t dcn321Pipe1Edid[256] {};
    uint32_t dcn321Pipe1EdidBytes {0};
    bool dcn321ModesetReady {false};
    bool dcn321RestoreFailed {false};
    bool dcn321DmubUp {false};
    bool dcn321DpBootTwoPix {false};
    uint32_t dcn321DmubDmu {0};
    uint64_t dcn321DmubMailbox {0};
    uint32_t dcn321DmubRbSize {0};
    uint32_t dcn321DispclkKhz {0};
    uint64_t dcn321SlotCapacityBytes {0};
    uint32_t dcn321ModeCount {0};
    uint32_t dcn321CurModeIdx {0};
    rn_navi33::modeset::ActiveLink dcn321Link {};
    rn_navi33::modeset::PipeBaseline dcn321Baseline {};
    rn_mode dcn321ModeTimings[RN_EDID_MAX_MODES] {};
    struct Dcn321FbMode { uint32_t w, h, refresh, probeIndex; };
    Dcn321FbMode dcn321FbModes[RN_EDID_MAX_MODES] {};
    int present(uint32_t surface, bool wait, uint32_t head = 0);      // HUBP page flip at the next vertical blank; 0 ok, 1 still pending, <0 error                         // an alias of the display surface (fixed VRAM offset, never given back)
    static constexpr uint32_t kBoCap = 65536;             // buffers of the whole kext, the connections' and the kernel's
    static constexpr uint32_t kBoMaxBytes = 1u << 30;     // one buffer
    RNBo *bos {nullptr};
    uint64_t boBytes {0};                                 // host memory wired for buffers now
    uint64_t boBudget {4096ull << 20};                    // wired host memory cap across all clients (boot-arg rednavi_bo_budget_mb); 512 MB reserved for compositor
    uint32_t boCount {0};
    uint32_t gartNextPage {16};                    // the first pages of the window are used by the boot-time tests
    struct rn_gmc gmcLive {};
    bool gfxQueueOk {false};                       // the graphics queue is mapped and passed its self test (rednavi_gfx_queue=1)
    bool gpuLive {false};                          // the memory hub is on and the GART window is set up
    // The user address spaces (rn_vm_*): VMIDs 1 to 7, 48 bits, a root directory (PDB2) and the directories and page tables below it made on demand,
    // 4 KB pages of VRAM from a pool of kVmPoolPages per VMID starting at kVmTables.
    static constexpr uint64_t kVmMin = 0x10000ull;         // virtual_address_offset of DEV_INFO on Linux 7.0 for this card
    static constexpr uint64_t kVmEnd = 1ull << 48;           // the 48-bit space: the lower half 0 to 2^47 and the upper half, which a program sees sign-extended (0xffff800000000000 and up)
    static constexpr uint64_t kVmTables = 0x60000000ull;   // VRAM, 1.5 GB in: outside the PCI aperture, so that the aperture's free space can hold CPU-visible buffers
    static constexpr uint32_t kVmPoolPages = 8192;         // 32 MB per VMID: about 8000 tables (a table maps 2 MB), 16 GB of mapped buffers; 7 VMIDs take 224 MB of VRAM from kVmTables (the 4096 of before ran out at 31 buffers of 256 MB); the device-local pool starts above them
    // Address spaces and VMIDs are different things, as in Linux (amdgpu_vmid.c): a connection owns an address space (a page table in VRAM, 1 to kVmSpaces) for as long as it is open, and
    // the card has only seven user VMIDs. A VMID is bound to a space (rn_vm_bind) when the connection submits work and a VMID without work in flight is taken over by the next space
    // that needs one: the page tables of all spaces come from one pool (kVmPoolTotal pages), each space remembers its pages so that they go back when it closes.
    static constexpr uint32_t kVmSpaces = 1024;            // address spaces (open connections) at a time
    static constexpr uint32_t kVmHw = 7;                   // the user VMIDs 1 to 7 (the MES owns the rest)
    static constexpr uint32_t kVmPoolTotal = kVmHw * kVmPoolPages;
    struct VmSpace { bool used; int vmid; uint64_t root; uint32_t *pages; uint32_t npages, cap; };   // vmid: the VMID it is bound to, 0 when it has none
    VmSpace vmSpace[kVmSpaces + 1] {};
    VmSlot vmSlot[kVmHw + 1] {};                      // what each VMID is bound to (vmid_sched.h)
    uint64_t vmTick {0};
    uint32_t vmPool[kVmPoolTotal / 32];              // bit set: pool page in use
    uint32_t resetBefore[kVmSpaces + 1];              // resetQueue / resetGfxQueue, under queueLock
    uint64_t resetDoneNs[2] {};                       // when the last reset of the compute (0) and graphics (1) queue worked
    // The jobs on the shared compute (0) and graphics (1) queue in the order they went in, under queueLock. The oldest one that has not ended is the one a stuck queue is stuck on:
    // the CP's read pointer can be past it. The time it has been the oldest is counted here, across all waits: a program that waits in short slices never saw a hang.
    static constexpr uint32_t kJobs = 256;            // more than fit in the graphics ring (a job is at least 40 dwords of 8192)
    struct Job { int space; uint32_t seq, vmid; } jobs[2][kJobs] {};
    uint32_t jobHead[2] {}, jobTail[2] {};
    Job oldest[2] {};
    uint64_t oldestSince[2] {};
    void noteJob(bool gfx, int space, uint32_t seq, uint32_t vmid);
    const Job *oldestJob(bool gfx);
    void checkHang(bool gfx, uint64_t limitMs, int space = 0);   // resets the queue when the same job has been the oldest for limitMs (space: only when it is this program's)
    bool justReset(bool gfx) const { return resetDoneNs[gfx] && uptimeNs() - resetDoneNs[gfx] < 1500000000ull; }   // several programs ask for the same hang: only the first may reset, a second reset would drop healthy jobs
    bool vmPtb(int space, uint64_t vaPage, bool create, uint64_t *ptbOff);
    uint64_t vmPageAlloc(int space);                 // a zeroed pool page (VRAM offset) that belongs to the space, 0 when the pool is empty
    const struct rn_asic *asic {nullptr};            // the card's row of the ASIC table (RedNavi/asic.cpp); NULL: read-only
    const struct rn_asic_board *board {nullptr};
    const struct rn_firmware *fw {nullptr};          // the firmware of the card's die (firmware.h), set in start() before the first write stage
    enum rn_boot_set bootDefaults {RN_BOOT_NONE};    // a boot-arg that is not given takes its value from this table (set in probe(), rn_boot_args.h)
    bool bootArg(const char *name, void *value, int size) const { return rn_boot_arg(bootDefaults, name, value, size); }
    uint32_t vramMbytes {16384};                     // RCC_CONFIG_MEMSIZE (the INFO queries answer with it)
    bool vmReady {false};
    int vmAlloc();                                   // an address space with an empty root table, or -1 when kVmSpaces are open
    void vmFree(int space);
    int vmGrab(int space, uint32_t waited);   // a VMID bound to the space, held (pinned) until vmUnpin; -1: ask again in a millisecond. waited: how many times it was asked before
    void vmGiveUp(int space);                 // the space stops asking
    void vmUnpin(int vmid);
    bool vmMap(int space, int boIdx, uint32_t boPage, uint64_t vaPage, uint32_t pages);   // copies the buffer's GART PTEs into the VMID's tables; false: the pool ran out (nothing stays mapped)
    void vmUnmap(int space, uint64_t vaPage, uint32_t pages);
    IOLock *queueLock {nullptr};                   // sequence numbers, submits and resets of the compute queue, in that order
    uint32_t queueResets {0};
    uint32_t gfxQueueResets {0};
    void publishReset(bool gfx, int result, const uint32_t info[4], const uint32_t state[11]);
    uint32_t hangMs {8000};                        // the oldest job of a queue did not end for this long: the queue is reset (rednavi_hang_ms)
    IOAccelRedNaviClient *vmClient[kVmSpaces + 1] {};     // the connection of each address space
    int resetQueue(uint32_t info[4]);              // resets the compute queue and settles every connection's fence; with queueLock held by the caller
    void recordGfxHang();                          // the first graphics hang of the boot as properties; with queueLock held
    int resetGfxQueue(uint32_t info[4]);           // the same for the graphics queue
    IOLock *boLock {nullptr};                      // the buffer table and the window allocator
    IOLock *vmPtLock {nullptr};                    // VM page-table pool & PTE MMIO writes (never nested with boLock)
    int createHostBo(uint32_t size, bool writeCombine = false, bool gart = true, IOMemoryDescriptor *umd = nullptr, bool privileged = true);   // umd: caller's memory; privileged: compositor/kernel may use the reserved headroom
    void destroyBo(int idx);                       // invalidates the PTEs, flushes, then releases the pages; the slot is reused, the GPU addresses never are
    friend class IOAccelRedNaviClient;
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
private:
    IOMemoryMap *doorbellKeep {nullptr};           // the doorbell BAR mapping, kept while the compute queue is in use
    // rednavi_queue_watch=1: samples the compute queue every 250 ms for two minutes and records every change of its doorbell/control state.
    IOTimerEventSource *watchTimer {nullptr};
    uint32_t watchTick {0};
    uint32_t watchPrev[5] {};
    uint32_t watchEvents {0};
    uint32_t watchLog[8][7] {};                    // tick, doorbell control, pq control, pq status, rptr, wptr, cp_stat
    int watchBoA {-1}, watchBoB {-1};
    uint32_t watchIbDwords {0};
    uint64_t computeRingOff {0x0C020000};         // the ring of the queue that submissions go to (the mapped one after rn_kiq_map_compute)
    uint32_t watchPciCmd {0xFFFFFFFFu};
    bool keepAlive {false};                        // rednavi_keepalive=1: resubmit every tick to see whether idleness is what breaks the queue
    uint32_t kaSent {0}, kaOk {0}, kaFirstFail {0}, kaDbctl {0};              // the buffers of the kernel buffer test, reused for timed resubmissions
    uint32_t resubLog[3][7] {};
    uint32_t resubCount {0};
    void mqdSnapshot(const char *property);
    void publishMes(const struct rn_mes_result &mr);
    void watchStep();
    // rednavi_hpd_watch=1: polls the five HPD pins every 500 ms (read-only: only HPDn_DC_HPD_INT_STATUS, never the AUX registers of a pin) and publishes the
    // pins that sense a sink ("hpd-live": bit n = HPDn, "hpd-changes": number of changes) so a cable swap can be seen without a reboot. The board's connectors
    // sit on HPD4 (DisplayPort, path 0), HPD2 (HDMI-A-3, path 2) and HPD0 (HDMI-A-4, path 3), measured on Linux 2026-11-29 (docs/DC_PLAN.md).
    IOTimerEventSource *hpdTimer {nullptr};
    uint32_t hpdLive {0}, hpdChanges {0};
    rn_dual::State dual {};
    void hpdStart();
    // Power telemetry: once a second the SMU's metrics table, published as "smu-power" (needs the features of rednavi_smu_enable=1; boot-arg rednavi_power_watch=0 turns it off).
    // It is the only sender of SMU messages once the card is up.
    IOWorkLoop *powerLoop {nullptr};
    IOTimerEventSource *powerTimer {nullptr};
    rn_smu13::MetricsMonitor smuMonitor {};
    rn_smu13::ThermalGovernor thermalGov {};
    rn_smu13::LoadTracker jobLoad {};
    rn_smu13::FanController fanCtrl {};
    uint32_t smuRunningLow {~0u};
    IOInterruptEventSource *powerBurstSrc {nullptr};
    bool smuEnabled {false}, gfxPinRequested {false}, managedPower {false};
    bool gfxOffAllowed {true};              // cleared strictly when PPSMC_MSG_DisallowGfxOff succeeds
    volatile uint32_t govFastBoostable {0}, govInIdle {0}, submitBurstHint {0};
    volatile uint32_t burstWakePending {0}, burstWakeOpen {0}, burstWakeRefs {0};
    uint32_t burstWakeCount {0};
    volatile uint64_t lastAnySubmitNs {0}, prevComputeSubmitNs {0}, prevGfxSubmitNs {0}, prevNonCompSubmitNs {0};
    volatile uint32_t rapidComputeSubmits {0}, rapidGfxSubmits {0};
    IOLock *smuLock {nullptr};              // the SMU mailbox once the probe has started: telemetry and the memory clock
    uint32_t uclkTopMhz {0}, uclkLowMhz {0}, uclkReasserts {0};
    bool uclkAuto {false}, uclkLocked {false};
    bool uclkMustLock(const rn_mode &m) const;
    volatile bool smuSilent {false};        // it did not answer the telemetry once: no second display pipe, which needs the clocks
    void uclkApply(bool lock);
    int uclkReassertLocked(const char *why);
    uint32_t uclkPinMhz {0}, gfxPinMhz {0};  // rednavi_uclk and rednavi_gfxclk, for clocksAgain; 0: not fixed
    int clocksAgain();
    void powerStart();
    void powerStop();
    void powerStatus(const char *status);
    void powerStep();
    void powerStepManaged();
    static void powerBurstAction(OSObject *owner, IOInterruptEventSource *src, int count);
    void powerBurstStep();
    void notifySubmitBurst(bool isCompositorClient, bool gfx, uint32_t ibDwords, uint64_t nowNs);
    // The clock boost (rn_boost.h): its own work loop, so that a slow message holds up nothing else. The timer runs while there is work and the submit path starts it again.
    IOWorkLoop *boostLoop {nullptr};
    IOTimerEventSource *boostTimer {nullptr};
    IOInterruptEventSource *boostWake {nullptr};
    rn_boost::Boost boost {};
    volatile uint32_t boostAsleep {0}, boostOpen {0}, boostRefs {0};
    uint32_t boostCount {0}, boostWorstUs {0};
    uint64_t boostSinceNs {0}, boostTotalNs {0};
    void boostStart();
    void boostStop();
    void boostStep();
    void boostNotify();
    bool boostSend(rn_boost::Profile p, bool wait);
    void boostPublish(const char *state);
    bool shadersBusy();
    volatile SInt64 gpuBusyTotalNs {0};     // GPU time of all connections (harvestGpuTime)
    uint64_t utilBusyNs {0}, utilAtNs {0};
    void publishUtilization();
    // The firmware's fan curve: from the boot-arg rednavi_fan at the start, and from user space while the machine runs (setProperties "fan", root only; rn_fan.h).
    rn_fan::table fanBoot {};               // the overdrive table before the first change; with smuLock, as everything below
    rn_fan::limits fanLow {}, fanHigh {};
    rn_fan::left fanLeft;                   // a curve may be in the card, and is taken back before the machine goes down
    bool fanKnown {false};
    int fanClocksRc {0};                    // clocksAgain after the last table
    uint32_t fanUclk[3] {};                 // the memory clock before the last table, right after it, and with the limits given again
    uint32_t fanUclkNow();
    int fanTableRead(rn_fan::table &t);
    int fanTableSend(const rn_fan::table &t);
    int fanLearn(const char **why);
    IOReturn fanCommand(const char *what);
    void fanStart();
    void fanEnd();
    void fanPublish(const char *state, int rc, const rn_fan::table &now);
    void hpdStep();
    bool dualBoard(uint32_t *base);
    // The DisplayPort connector of the second head: its transmitter, AUX channel, hot plug pin and DIG block. Null: the board's first (DP-1).
    const struct rn_dp_path *head2Path {nullptr};
    bool dualDp2 {false};                            // boot-arg rednavi_dual_dp2=1: that connector may be DP-2 too
    void dualChoose(uint32_t levels);
    bool dualHdmi {false};                           // boot-arg rednavi_dual_hdmi=1: without a DisplayPort monitor the two HDMI connectors are the two screens
    bool dualPair(uint32_t levels) const;
    uint32_t hpdSensed();
    bool head2Pair() const { return head2Tmds && !dpActive; }
    bool pairMode {false};                           // the pair set the second head to 60 Hz; what it had is kept here for DisplayPort
    rn_mode pairKept {};
    const rn_dual::Capture *pairKeptCapture {nullptr};
    rn_dual::RateHold rateHold {};                   // a lower rate that macOS asks for right after a screen appears
    bool headGo {false}, headAgain {false};          // what headWork() is to do: start the second desktop, light its HDMI picture again
    uint32_t headAgains {0}, headAgainMs {0};
    void headWork();
    void dualAgain();
    const char *dpSay(const char *dp1, const char *dp2) const { return &dpNow() == &board->dp_other ? dp2 : dp1; }
    uint32_t dpDefers {0};                           // "ask again" answers of a DisplayPort monitor since boot
    // The other way round, by the root command dual-picture-ask only: DisplayPort is the first screen (HDMI was unplugged) and HDMI the second head.
    bool head2Tmds {false}, head2TxOn {false}, head2ClockOn {false};
    bool dpFirst {false};                            // boot-arg rednavi_dp_first=1: DP-1 stays the first screen and HDMI is the second desktop
    rn_hdmi::Link head2Link {};
    bool dualHdmiAdmit();
    bool dualHdmiOn();
    const struct rn_dp_path &head2Dp() const { return head2Path ? *head2Path : board->dp; }
    uint32_t head2Pin() const { return head2Tmds ? head2Link.hpd : head2Dp().hpd_sel - 1u; }
    IOReturn dualRead();
    IOReturn dualTrain();
    rn_dual::Train dualTrainOnce(uint32_t (&out)[8], bool keep);
    rn_dual::Train dualLink(bool keep);
    bool dualTxOff();
    uint32_t dualGuard(uint32_t i);                  // what guard register i of HDMI reads, without what the second head owns in it
    rn_dual::Picture dualPrimary(const uint32_t (&before)[rn_dual::guard_count]);
    bool dualImage(bool black);
    rn_dual::Picture dualPipeOn();
    rn_dual::Picture dualPlaneOn();
    void dualStop(bool keepDesktop = false);
    IOReturn dualPicture(uint32_t want, bool black = false);
    // The second desktop: the provider of the second framebuffer (boot-arg rednavi_dual_fb=1), made once and never taken away.
    RedNaviHead *headObj {nullptr};
    void headMake();
    void headPublish();
    void headConnected(bool yes);
    void primaryConnected(bool yes);
    void headTellAccelerator();
    IOReturn dualDesktop(bool on);
    IOReturn dualDesktopStart(bool boot = false);
    void dualAuto(uint32_t levels);
    void dualBoot();
    void dualEarly();
    uint32_t headEarly {0}, headEarlyPolls {0};      // 1: DP-1 was lit before macOS started and the plug-in has not drawn yet; 2: it has, the accelerator is not told yet
    bool headOut {false};                            // the second framebuffer is registered
    bool rateList {false};                           // the first screen's list holds the rates seen beside another screen, on the one size (rednavi_dual_fb)
    rn_dual::Auto headAuto {};                       // modeLock, but powerChange() clears want without it
    uint32_t primaryGone {0};                        // polls without HDMI's monitor
    bool primaryTold {true};                         // what "fb-connected" of this probe says: HDMI's screen is there
    bool headStarting {false};                       // a start is under way; its steps leave modeLock free in between
    bool dualCancelled() const { return headStarting && !headAuto.want; }
    thread_call_t headCall {nullptr};                // the start takes seconds: not on the work loop of the HPD poll
    // The second head (dualPicture). modeLock guards these.
    uint32_t head2 {rn_dual::head2_off};             // rn_dual::Head2: what dualStop() has to take down
    uint32_t head2Rate {0}, head2Lanes {0}, head2Gone {0};      // its link rate code and lanes; polls without its monitor
    rn_mode head2Mode {rn_dual::mode_60};            // boot-arg rednavi_dual_hz, then headSetHz(); changes only while head2 is off
    bool headMenu {false};                           // that boot-arg is there: macOS is offered all of rn_dual::menu_hz
    uint32_t headRates {0}, headFails {0};           // which of them the monitor has; changes of the rate that failed since boot
    // Between two rates the second desktop stays (stage.heads[1].on) while its pipe is off and must not be touched.
    bool headDark(uint32_t head) const { return head && head2 != rn_dual::head2_plane; }
    IOReturn headSetHz(uint32_t hz);
    // HDMI above 60 Hz with two HDMI monitors (rednavi_dual_hdmi=1 and rednavi_dual_hz): the rates of the first screen while HDMI has its pipe, and of the second.
    bool hdmiFast {false}, hdmiKeep {false};         // hdmiKeep: hdmiProgram() leaves the second desktop to its caller
    rn_dual::HdmiRates hdmiRates[2] {};
    rn_dual::HdmiValues hdmiValues {};               // head2Capture of an HDMI rate
    rn_dual::RateHold otherHold {};                  // the same for the other screen: rateHold is the first one's while DisplayPort has its pipe (dpFirst), else the second one's
    rn_dual::RateHold &secondHold() { return dpFirst && dpActive ? otherHold : rateHold; }
    int headKeptPin {-1};                            // the connector of a second desktop whose picture dualStop(true) took down: it comes back there or not at all
    bool dpFirstAsk {false};                         // boot-arg rednavi_dp_first=1, whatever the machine started on
    uint32_t dpFirstWant {60}, dpAdoptTries {0};     // rednavi_dual_hz, for a DisplayPort monitor that comes later
    bool dpFirstAdopt();
    unsigned firstModes(rn_dual::ListMode *list) const;
    OSData *dpList {nullptr};                        // "fb-modes" as it was with DisplayPort on the first pipe
    bool hdmiFirst() const { return hdmiFast && hdmiPipe && !dpActive && hdmiRates[0].count; }
    bool firstOk() const { return dpActive ? rn_dual::first_rate(selMode) : rn_dual::mode_ok(selMode) || (hdmiFirst() && rn_dual::hdmi_rate(selMode, 0)); }      // the first pipe may have a second beside it
    void head2Use(const rn_mode &m, const rn_dual::Capture *c, bool tmds);
    uint32_t headBootHz {60};
    void headList(IOService *h);
    void hdmiFirstMonitor(const uint8_t *edid, uint32_t len, const rn_edid_info &info);
    void listPublish(IOService *to, const void *list, uint32_t bytes);
    bool hdmiFirstSetRate(uint32_t hz);
    bool headRelight();
    void headShowMode(IOService *h);
    const rn_dual::Capture *head2Capture {nullptr};  // nullptr at 60 Hz
    uint32_t head2RateDiv {0}, head2DppCtrl {0}, head2Pstate {0}, head2Marks[rn_dual::two_head_count] {};     // what the shared registers held before
    bool dpQuick {false};          // dpStep without its pause: HDMI is on the screen and the cursor and the page flips wait for modeLock
    IOInterruptEventSource *msiSrc {nullptr};      // the message-signalled interrupt of the GPU (rednavi_msi_test)
    volatile uint32_t msiCount {0};
    volatile uint32_t msiLastWptr {0};
    static void msiHandler(OSObject *owner, IOInterruptEventSource *src, int count);
    static int waitMsi(void *ctx, uint32_t timeoutMs);
    OSData *disc {nullptr};   // copy of the IP discovery table
    OSData *vbiosCopy {nullptr};   // VBIOS image read from the PCI ROM
    bool dmubUp {false};           // our DMCUB is running and its mailbox is set up
    uint32_t dmubDmu {0};          // DMU base index 2
    uint64_t dmubMailbox {0};      // VRAM offset of the DMUB mailbox window (inbox1 ring)

    uint32_t rd(uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(regs->getVirtualAddress() + off); }
    void wr(uint32_t off, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(regs->getVirtualAddress() + off) = v; }

    // One dword of VRAM through the index/data pair (works regardless of BAR0 size). The pair is shared with the page tables of the programs' address spaces, which other threads
    // write through rn_vram_wr32 while a mode change fills the DMCUB's mailbox here, so both take the lock of `gpu`: without it the two mixed up index and data, and a page table
    // entry, a mailbox word or any other VRAM got a value meant for another address.
    uint32_t vramRead(uint64_t pos) { return rn_vram_rd32(&gpu, pos); }
    void vramWrite(uint64_t pos, uint32_t v) { rn_vram_wr32(&gpu, pos, v); }

    void dumpPci();
    void enableAtomicOps();
    void dumpDiscovery();
    void publishAsic();
    void dumpVbios();
    void loadDmcub();
    int loadDmcubOnce();
    void loadSmuFw();
    void loadGcFw();
    void sdmaTest();
    void vcnInit();
    uint32_t gbAddrConfig();
    // The VCN unified queue after vcnInit's IB test passed: the ring in host memory, its write pointer (dwords, below 1024) and doorbell.
    volatile uint32_t *vcnRingCpu {nullptr};
    volatile uint32_t *vcnDb {nullptr};
    uint32_t vcnWptr {0}, vcnBase {0};
    bool vcnLive {false};
    int vcnSubmit(uint64_t ibVa, uint32_t ibDwords, uint32_t vmid, uint64_t fenceVa, uint32_t seq);   // with queueLock held; -EAGAIN when the ring does not drain
    struct rn_device gpu;          // register access in the amdgpu style, filled in start()
    void gcStatus(OSDictionary *out, const char *prefix, uint32_t timeoutMs);
    void probeAux();
    bool dmubSend(const uint8_t *cmd, uint32_t len, uint32_t reply[16]);
    void dpInit();
    void dpTrain(bool requested = false);      // requested: run without boot-arg rednavi_dp_train
    void dpProbe();
    bool dpArrive();
    // rednavi_dp_first: DP-1 is the first screen whenever its monitor is there.
    bool dpFirstGaveUp {false};                      // taking the first pipe back failed: DP-1 is the second desktop until it is unplugged
    uint32_t dpFirstHz {60};                         // the rate chosen for DP-1, one of rn_dual::menu_hz; kept while it is unplugged
    int dpModeIndex(uint32_t hz) const;
    bool dpFirstSetRate(uint32_t hz);
    void dpFirstPublish();
    void dpFirstArrived();
    void dpFirstRestore(const struct rn_dp_path *seen);
    IOReturn dpFirstRateLive(uint32_t hz);
    void dpAuxPads(const struct rn_dp_path &dp, uint32_t old[3]);
    void dpStep(const char *what);
    unsigned dpPresent {0};        // HPD polls the DisplayPort monitor has been there with HDMI gone
    bool dpProbed {false};
    const struct rn_dp_path *dpWaiting {nullptr};        // the connector dpPresent and dpProbed count for
    // The firmware's HDMI pipe moved to the DisplayPort connector (rednavi_dp_switch=3). modeLock guards these.
    bool dpActive {false};         // the DIG/DP block of dpNow() is the output of OTG0
    const struct rn_dp_path *dpPath {nullptr};           // the DisplayPort connector in use after a switch (null: the board's first)
    const struct rn_dp_path &dpNow() const { return dpPath ? *dpPath : board->dp; }
    bool hdmiRelink {false};       // the HDMI encoders were taken apart: the next HDMI mode set builds the link again
    bool hdmiFresh {false};        // booted on DisplayPort: the HDMI link of hdmiLink was never set up, nothing of it is read
    unsigned dpGone {0};           // HPD polls without the DisplayPort monitor while it is the output
    struct { uint32_t reg, value; } dpSaved[40] {};      // clock, timing generator and output formatter registers as HDMI had them
    unsigned dpSavedCount {0};
    char dpLog[1500] {};           // one line per training try of this boot, newest last (property "dp-log")
    bool dpEnter(bool modeSet = false, bool arriving = false);
    bool dpRelink();
    void dpCaps(uint32_t eng);
    void dpPublishRegs(const char *key);
    unsigned dpTries(const rn_mode &m, rn_dp::Try out[3]) const;
    bool dpProgram(const rn_mode &m);
    IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
    rn_dp::Try dpTry {0x14, 10, false};        // how dpEnter sends the stream
    uint32_t dpPrefetchBase {0};   // HUBPREQ0_PREFETCH_SETTINGS as the firmware left it
    bool dispclkFloor(const rn_mode &m);
    uint32_t dpClockAsk {0};       // property dp-clock-ask: which display clock messages dispclkFloor sends the SMU
    uint32_t dpMaxRate {0x14};     // the fastest rate code the monitor and the transmitter both do (dpCaps); HBR2 unless the monitor says HBR3 with TPS4
    bool dpFast {false};           // rednavi_dp_modes=1: offer every mode the link can carry, not only those of the HDMI limit
    uint32_t dispMinMhz {0};       // the display clock the SMU was last asked to support
    bool dpClocked();
    // Display Stream Compression (rn_dsc.h). modeLock guards these.
    uint32_t dpDsc {10};           // property dp-dsc: 0 off, 8 or 10 compressed with that many bits per colour where 8 bits do not fit the link; +100h see dscReady
    bool dscLive {false};          // the DSC engine is in the pipe
    bool dscSink {false};          // the monitor was told to expect a compressed stream (DPCD 160h)
    bool fecSink {false};          // ... and forward error correction (DPCD 120h)
    bool dscDto {false};           // the DTO of the engine's clock was turned on here
    uint32_t dscVbid {0};          // DP_MSA_VBID_MISC before DSC
    bool dscReady(const rn_mode &m, unsigned bpc);
    void dscPipe(const rn_dsc::Setup &d, const rn_mode &m);
    void dscStream(const rn_dsc::Setup &d);
    void dscSinkOff();
    void dscStop();
    void dscPublish();
    IONotifier *powerNote {nullptr};
    static IOReturn powerChange(void *target, void *refCon, UInt32 message, IOService *provider, void *argument, vm_size_t size);
    // Sound over DisplayPort (rn_audio.h); kern_audio.cpp plays it. modeLock guards these.
    bool audioWant {false};        // somebody plays: the stream carries sound, again after every mode change
    bool audioLive {false};        // the packets were turned on
    void audioPipe(bool on);
    bool audioReg(uint32_t which, uint32_t *off);
    rn_audio::Sink audioSink();
    void displayAdd();
    void displayRemove();
    static RedNaviProbe *displayOf(IOPCIDevice *function);
    void free() APPLE_KEXT_OVERRIDE { displayRemove(); IOService::free(); }                  // a start that failed has no stop
    friend bool rn_audio_display(IOPCIDevice *audio, bool on);
    friend bool rn_audio_display_live(IOPCIDevice *audio);
    friend rn_audio::Sink rn_audio_display_sink(IOPCIDevice *audio);
    friend bool rn_audio_display_register(IOPCIDevice *audio, uint32_t which, uint32_t *value, bool write);
    // The brightness slider of macOS (rn_monitor.h).
    friend rn::Result<rn_ddc::Reply> rn_display_ddc(IOService &probe, uint8_t code, rn::Span<uint8_t> data);
    rn::Result<void> monitorStart();
    bool dpSinkSync {false};       // the monitor reported a valid stream after the last dpEnter (DPCD 205h bit 0)
    void dispclkRaise(const rn_mode &m);
    void pipeTiming(const rn_hdmi::PipeRegs &r);
    void dpLeave();
    void dcnDump();
    void dcnReplay();
    void fillScanout();
    void publishFramebuffer();
    void smuProbe(const char *property, bool send);
    void publishModes(const uint8_t *edid, size_t len);
    bool linkCarries(const rn_mode &m) const;
    rn_mode modeForLink();
    rn_mode selMode {};            // the mode the pipe is programmed for (boot-arg rednavi_mode=WxH@R, else the EDID's preferred, else 1080p60)
    uint32_t selRate {0x06};       // DisplayPort link rate code for that mode
    uint32_t dpLanes {4};          // lanes of the link the firmware trained
    uint32_t selPitch {1920};      // scanout pitch in pixels
    void selectMode();
    // Staged frames (RN_PRESENT_LEASE / RN_PRESENT_COMMIT) and what each head shows. modeLock guards them.
    rn_stage::Pool stage;
    bool stagedQuarantine {false};                 // the display did not take a flip: staged frames are off until the plug-in reconnects, surface 0 is shown
    void publishStagedStats();
    int scannedSurface(uint32_t head = 0);                          // the surface the display engine reads now (its earliest address in use), -1 if unknown
    bool flipLatched(uint32_t surface, uint32_t head = 0);            // the display engine has taken surface's address (no flip pending, earliest address in use is it)
    IOReturn leaseStaged(uint32_t id, uint32_t head, uint32_t *surface);
    IOReturn commitStaged(uint32_t surface, uint32_t id);
    IOReturn presentStaged(uint32_t id, uint32_t head = 0);
    rn_stage::Frame p1Staged[3] {};
    uint64_t p1StagedClock {0};
    uint32_t p1FrontSurface {0}, p1PrevFront {0};
    uint32_t p1ShowPending {0}, p1FrontId {0};
    uint32_t p1StagedStats[6] {};
    uint32_t p1StagedExpiries {0};
    bool p1StagedQuarantine {false};
    void publishPipe1StagedStats();
    int presentPipe1(uint32_t slot, bool wait);
    int scannedSurfacePipe1();
    bool flipLatchedPipe1(uint32_t slot);
    IOReturn leaseStagedPipe1(uint32_t id, uint32_t *slot);
    IOReturn commitStagedPipe1(uint32_t slot, uint32_t id);
    IOReturn presentStagedPipe1(uint32_t id);
    volatile uint32_t gpuDirect {0};   // 1 while the Metal plug-in puts the desktop into the scanout itself (RN_PRESENT_FRAME_DONE), cleared when its connection closes; the display pipe of RedNaviAccel2 reads it ("rednavi-gpu-frames")
    friend class RedNaviDisplayHead;
    IOReturn nextVblank(uint64_t *ns);
    IOReturn callPlatformFunction(const OSSymbol *name, bool waitForFunction, void *p1, void *p2, void *p3, void *p4) APPLE_KEXT_OVERRIDE;
    void applyMode(const rn_mode &m);
    void quiescePipe();
    void trace(const char *what);
    void runLadder(uint32_t rung, const char *key);
    void traceKey(const char *key, const char *what);
    // What the card does after start() has returned, for a boot that hangs later: rednavi-trace-gpu (first jobs, resets, DisplayPort mode sets; the first 240 characters of the boot) and
    // rednavi-trace-beat (every 5 s for the first 3 minutes: the last uptime at which the kernel still ran).
    void bootMark(const char *what);
    void bootBeat();
    IOLock *bootMarkLock {nullptr};
    char bootMarks[240] {};
    thread_call_t bootBeatCall {nullptr};
    uint32_t bootBeats {0};
    // The steps on the screen (rednavi_progress=1, rn_progress.h), written through BAR0: the indexed VRAM access has no lock and the heartbeat runs beside the start.
    struct ProgressLine { uint32_t ms; char text[kRNProgressCols - 7]; };
    ProgressLine progressLog[kRNProgressSteps] {};
    char progressAccel[48] {};           // the accelerator's last step
    uint32_t progressCount {0}, progressBeats {0};
    IOLock *progressLock {nullptr};
    IOMemoryDescriptor *progressMd {nullptr};
    IOMemoryMap *progressMap {nullptr};
    thread_call_t progressCall {nullptr};
    bool progressStop {false};
    bool keepConsole {false};            // rednavi_progress=2: the plane stays on the firmware's surface, where the kernel writes its verbose log and a panic
    volatile SInt32 progressFlips {0}, progressClients {0}, progressCalls {0};
    void progressAdd(const char *what);
    void progressStart();
    void progressDraw(bool all);
    void progressBeat();
    bool programLive(const rn_mode &m);
    IOReturn setModeLive(uint32_t index);
    // Hardware cursor for Pipe 0 (HUBP0/DPP0 at kRNCursorVramOff) and Pipe 1 (HUBP1/DPP1, cursorOff()),
    // fed by RedNaviFB through "rednavi-cursor-image" and "rednavi-cursor-state". Each image is 64x64 pre-multiplied ARGB8888.
    struct CursorPlane {
        IOMemoryDescriptor *md {nullptr};
        IOMemoryMap *map {nullptr};
        bool have {false};
        bool attrsDone {false};
        uint32_t w {0}, h {0};
        int32_t x {0}, y {0};
        bool visible {false};
        uint32_t images {0}, moves {0};
    };
    CursorPlane cursor[2] {};
    bool cursorActive(uint32_t head) const;                    // that pipe runs: its registers may be read and written
    // The second image: 64 KB behind the first on a board that inherits the GOP's pipe, else in the same 64 KB, because the CPU-visible pool starts right after them.
    uint64_t cursorOff(uint32_t head) const { return !head ? kRNCursorVramOff : inheritPipe ? kRNCursor1VramOff : kRNCursorVramOff + kRNCursorBytes; }
    static constexpr uint32_t kRNCursorBytes = 64 * 64 * 4;
    IOReturn cursorImage(uint32_t head, const uint32_t *argb, uint32_t w, uint32_t h);
    IOReturn cursorState(uint32_t head, int32_t x, int32_t y, bool visible);
    void cursorProgram(uint32_t head, bool attributes);        // modeLock held
    void cursorSnapshot(uint32_t head, uint32_t vals[13]);     // modeLock held
    void cursorPublish(uint32_t head, const uint32_t vals[13]); // modeLock NOT held
    int selIndex {-1};             // index of selMode in edidInfo.modes, -1 when it is the built-in 1080p60
    bool pipeReady {false};        // the pipe has been lit once, a live mode change is possible
    bool liveSwitch {false};       // dcnReplay is running for a mode change: do not repaint the test image
    IOLock *modeLock {nullptr};
    rn_edid_info edidInfo {};      // parsed EDID of the connected monitor, valid when edidInfo.mode_count > 0
    bool dpTx(uint8_t action, uint8_t modeOrLane, uint8_t lanes, uint32_t symclk10k);
    bool dpcdWrite(uint32_t eng, uint32_t addr, const uint8_t *d, uint32_t n);
    bool dpcdRead(uint32_t eng, uint32_t addr, uint8_t *d, uint32_t n);
    bool auxTransfer(uint32_t eng, uint32_t action, uint32_t addr, uint8_t *data, uint32_t len, uint32_t *status, uint32_t *reply);
    void dmcubSnapshot(const char *property);
    bool ipBase(uint16_t hwId, uint32_t *base, uint32_t idx = 0);
    bool loadComponent(uint32_t mp0, const char *name, uint32_t cmd, const uint8_t *data, uint32_t len, uint32_t version);
    void loadPspChain();
    bool createPspRing();
    bool pspSubmit(uint32_t cmdId, const uint32_t *args, uint32_t nargs, uint32_t *resp, uint32_t nresp);
    void sendPspBootCfgGet();
    void sendPspLoadToc();
    void sendPspSetupTmr();
    uint32_t pspTmrSize {0};
    uint32_t pspFence {0};
    void dumpRegs(const RNMailboxReg *list, size_t count, const char *property);
    void hdmiSurvey();
    bool dmubFirmwareRing(uint32_t b2, uint64_t *ring, uint32_t *wptr, uint32_t *step);
    void dmubDumpBootRing();
    void publishBootPipe();
    // HDMI (boot-arg rednavi_hdmi=1): the pipe the firmware of the machine lit is kept as it is and its plane is moved to the driver's scanout surface.
    bool hdmiPipe {false};         // the inherited HDMI pipe is the display: no DMCUB load or DisplayPort stage
    bool hdmiInherit(bool look = false);    // look: every check, then stop before the plane is touched
    // Mode change and hot-plug on that pipe, through the DMCUB the firmware left running (hdmi_mode.h).
    bool hdmiModeset {false};      // the DMCUB's mailbox and the link were read: modes can change
    rn_hdmi::Link hdmiLink {};
    rn_hdmi::PipeBaseline hdmiBase {};
    bool hdmiLost {false};         // the monitor went away: the link is set up again when it is back
    uint32_t hdmiPresent {0};      // consecutive polls with the monitor back
    uint32_t hdmiFailRounds {0};   // consecutive hot plug rounds in which every mode set failed; the poll stops retrying at kHdmiFailRoundsMax
    uint32_t hdmiReplugs {0};
    const char *hdmiCaller {"?"};  // who asked for the mode set in progress ("ws", "hpd"), for the breadcrumb rednavi-trace-modeset
    uint32_t dmubTimeouts {0};     // commands the DMCUB did not consume in time
    bool hdmiPrepare(const rn_hdmi::Link &link);
    bool hdmiCmd(const uint8_t *cmd);
    uint32_t waitsDone {0}, waitsMissed {0};                               // display waits (settle)
    rn_display_log::Misses waitMisses {};                                          // the same, by name: "display-waits-list"
    rn_display_log::Timeline timeline {};                                          // "display-timeline"; modeLock guards it
    void mark(const char *what, uint32_t value = 0);
    // The pause after each DisplayPort step (dpStep). Long until the hot-plug poll runs, so that the start is as it always was.
    static constexpr uint32_t kStepLongMs = 150, kStepShortMs = 5;
    bool stepsShort {false};       // rednavi_dp_replug, once the poll runs
    bool stepsLong {false};        // a change that needed the long pauses: they stay for this boot
    bool stepsRetried {false};     // that was tried since the cable came
    int dpArriveIndex {-1};        // the mode dpProbe brings DP-1 up in; -1: the one the pipe has
    void missed(const char *what, uint32_t value);
    bool settle(const char *what, uint32_t off, uint32_t mask, uint32_t want, uint32_t ms);
    bool hdmiProgram(const rn_mode &m, const rn_hdmi::Link *moveTo = nullptr);
    void hdmiHotplug(uint32_t hpdLevels);
    bool i2cReadBlock(uint32_t line, uint8_t segment, uint8_t offset, uint8_t *buf, uint32_t len);
    bool readEdidI2c(uint32_t line, uint8_t *out, uint32_t maxLen, uint32_t *outLen);
    bool readEdidAux(uint32_t eng, uint8_t *out, uint32_t maxLen, uint32_t *outLen);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(RedNaviProbe, IOService)

// Secondary display head nub attached directly under the PCI GPU node (sibling of RedNaviProbe).
// AMDRedNaviFB matches this via its RedNaviFBHead personality so macOS exposes a second hardware-driven display.
class RedNaviDisplayHead : public IOService {
    OSDeclareDefaultStructors(RedNaviDisplayHead)
    RedNaviProbe *owner {nullptr};
    uint32_t headIndex {1};
public:
    bool initWithOwner(RedNaviProbe *o, uint32_t idx) {
        if (!IOService::init()) return false;
        owner = o;
        headIndex = idx;
        return true;
    }
    IOReturn callPlatformFunction(const OSSymbol *name, bool waitForFunction, void *p1, void *p2, void *p3, void *p4) APPLE_KEXT_OVERRIDE {
        if (name && name->isEqualTo("rednavi-gpu-frames")) {
            if (p1) *static_cast<uint32_t *>(p1) = owner ? owner->gpuDirect : 0u;
            return kIOReturnSuccess;
        }
        if (name && name->isEqualTo("rednavi-record-surface")) {
            if (owner) owner->recordSurfHead(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p1)), headIndex);
            return kIOReturnSuccess;
        }
        if (name && name->isEqualTo("rednavi-gpu-present")) {
            const uint32_t sid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p1));
            if (owner && sid) return owner->presentStagedPipe1(sid);
            return kIOReturnSuccess;
        }
        if (name && name->isEqualTo("rednavi-cursor-image")) {
            return owner ? owner->cursorImage(headIndex, static_cast<const uint32_t *>(p1),
                                              static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p2)) >> 16,
                                              static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p2)) & 0xFFFF)
                         : kIOReturnNotReady;
        }
        if (name && name->isEqualTo("rednavi-cursor-state")) {
            return owner ? owner->cursorState(headIndex, static_cast<int32_t>(reinterpret_cast<intptr_t>(p1)),
                                              static_cast<int32_t>(reinterpret_cast<intptr_t>(p2)), p3 != nullptr)
                         : kIOReturnNotReady;
        }
        if (name && name->isEqualTo("rednavi-set-mode")) {
            return kIOReturnUnsupported;
        }
        return IOService::callPlatformFunction(name, waitForFunction, p1, p2, p3, p4);
    }
};
OSDefineMetaClassAndStructors(RedNaviDisplayHead, IOService)

void RedNaviProbe::publishSecondaryHead(bool queuesReady) {
    if (!dcn321Pipe1Active || !pci || headNub1) return;
    uint32_t mpArg = 0;
    if (!bootArg("rednavi_multipipe", &mpArg, sizeof(mpArg)) || mpArg < 2u) return;
    IODeviceMemory *bar0 = bar0Mem ? bar0Mem : pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
    if (!bar0) return;

    RedNaviDisplayHead *h = OSTypeAlloc(RedNaviDisplayHead);
    if (!h || !h->initWithOwner(this, 1u)) {
        if (h) h->release();
        return;
    }
    h->setLocation("1");
    if (!h->attach(pci)) {
        h->release();
        return;
    }
    const uint64_t phys = bar0->getPhysicalAddress() + dcn321Pipe1ScanoutOff;
    const uint32_t pitchBytes = dcn321Pipe1Pitch * 4u;
    h->setProperty("head-index", static_cast<uint64_t>(1u), 32);
    h->setProperty("controller-registry-id", getRegistryEntryID(), 64);
    h->setProperty("fb-scanout-phys", phys, 64);
    h->setProperty("fb-width", static_cast<uint64_t>(dcn321Pipe1Mode.hactive), 32);
    h->setProperty("fb-height", static_cast<uint64_t>(dcn321Pipe1Mode.vactive), 32);
    h->setProperty("fb-pitch", static_cast<uint64_t>(pitchBytes), 32);
    h->setProperty("fb-refresh", static_cast<uint64_t>(dcn321Pipe1Mode.refresh_hz), 32);
    h->setProperty("fb-current-mode", static_cast<uint64_t>(0u), 32);
    struct RNFbMode1 { uint32_t w, h, refresh, probeIndex; };
    const RNFbMode1 m0 {dcn321Pipe1Mode.hactive, dcn321Pipe1Mode.vactive, dcn321Pipe1Mode.refresh_hz, 0u};
    if (OSData *md = OSData::withBytes(&m0, sizeof(m0))) { h->setProperty("fb-modes", md); md->release(); }
    if (OSData *mt = OSData::withBytes(&dcn321Pipe1Mode, sizeof(dcn321Pipe1Mode))) {
        h->setProperty("fb-mode-timings", mt);
        h->setProperty("fb-timing", mt);
        mt->release();
    }
    if (dcn321Pipe1EdidBytes > 0) {
        if (OSData *ed = OSData::withBytes(dcn321Pipe1Edid, dcn321Pipe1EdidBytes)) {
            h->setProperty("fb-edid", ed);
            h->setProperty("edid", ed);
            ed->release();
        }
    }
    if (kRNCursor1VramOff + kRNCursorVramSize <= static_cast<uint64_t>(bar0->getLength())) {
        if (!cursor[1].map) {
            cursor[1].md = IODeviceMemory::withSubRange(bar0, kRNCursor1VramOff, kRNCursorVramSize);
            cursor[1].map = cursor[1].md ? cursor[1].md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        }
        if (cursor[1].map) h->setProperty("cursor-hw", kOSBooleanTrue);
    }
    {
        uint32_t flipArg = 1u;
        bootArg("rednavi_inherit_flip", &flipArg, sizeof(flipArg));
        const uint64_t p1Bytes = (static_cast<uint64_t>(pitchBytes) * dcn321Pipe1Mode.vactive + 4095ull) & ~4095ull;
        const uint64_t p1Stride = (p1Bytes + 0xFFFFFull) & ~0xFFFFFull;
        if (flipArg != 0u && p1Stride > 0 && kRNPipe1FlipVramOff + 2ull * p1Stride <= kRNPipe1FlipVramEnd &&
            kRNPipe1FlipVramEnd <= static_cast<uint64_t>(bar0->getLength())) {
            dcn321Pipe1Stride = p1Stride;
            dcn321Pipe1FlipEnabled = true;
            setProperty("pipe1-flip", kOSBooleanTrue);
            h->setProperty("pipe1-flip", kOSBooleanTrue);
        } else {
            dcn321Pipe1FlipEnabled = false;
            setProperty("pipe1-flip", kOSBooleanFalse);
        }
    }
    h->setProperty("display-mode", "inherit-gop");
    h->setProperty("display-fixed-mode", kOSBooleanTrue);
    h->setProperty("uapi-version", static_cast<uint64_t>(RN_UAPI_VERSION), 32);
    h->setProperty("gfx-queue-ready", queuesReady ? kOSBooleanTrue : kOSBooleanFalse);
    h->setProperty("rednavi-fb-ready", kOSBooleanTrue);
    headNub1 = h;
    IOLog("RedNavi: published secondary display head @1 (%ux%u@%u, phys 0x%llx, pitch %u)\n",
          dcn321Pipe1Mode.hactive, dcn321Pipe1Mode.vactive, dcn321Pipe1Mode.refresh_hz, phys, pitchBytes);
}

// Info.plist has two personalities of this class for the same device IDs: one in the IOFramebuffer category (score 30000, it replaces the boot framebuffer)
// and one in a category of its own (the boot framebuffer stays). Only the one that fits the board accepts: a board the kext drives the display of takes the
// framebuffer slot; any other board keeps the GOP framebuffer, because without an iGPU WindowServer would otherwise have no framebuffer at all.
// A board that inherits the GOP's pipe takes the slot only when the boot console (the GOP framebuffer macOS was handed) lies in this card's VRAM aperture: on a machine
// whose monitor hangs off another GPU the card's display engine is clock-gated, and inheritGopPipe() would read registers that can hang the machine.
static bool rnBootConsoleOn(IOPCIDevice *dev) {
    PE_Video v {};
    IOPlatformExpert *pe = IOService::getPlatform();
    IODeviceMemory *bar0 = dev->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
    if (!pe || !bar0 || pe->getConsoleInfo(&v) != kIOReturnSuccess || !v.v_baseAddr) return false;
    const uint64_t base = static_cast<uint64_t>(bar0->getPhysicalAddress());
    const uint64_t at = (static_cast<uint64_t>(v.v_baseAddr) & ~1ull) + static_cast<uint64_t>(v.v_offset);   // bit 0 of v_baseAddr is a flag (0x830000001 on an RX 7600, tested by darrenintr)
    return at >= base && at < base + bar0->getLength();
}

IOService *RedNaviProbe::probe(IOService *provider, SInt32 *score) {
    IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, provider);
    if (!dev || !IOService::probe(provider, score)) return nullptr;
    uint32_t vramMB = 0;
    dev->setMemoryEnable(true);
    if (IOMemoryMap *map = dev->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNRegBar * 4)) {
        if (map->getLength() > kRNRccConfigMemsize)
            vramMB = *reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + kRNRccConfigMemsize);
        map->release();
    }
    const uint16_t deviceId = dev->configRead16(kIOPCIConfigDeviceID);
    const bool verified = rn_board_drives_display(deviceId, vramMB);
    const enum rn_display_path path = rn_board_display(deviceId, vramMB);
    // The defaults are those of the card's die (rn_boot_args.h). Navi 32: a board verified for writing, when the build has its PSP, SMU, GC and DMCUB firmware (a build without, the
    // CI artifacts, keeps the read-only behaviour). Navi 33: the RX 7600, whose display is the GOP's pipe and which takes no DMCUB of ours, with its PSP, SMU and GC firmware.
    const bool rx7600 = deviceId == 0x7480 && path == RN_DISPLAY_INHERIT;
    const struct rn_firmware &set = rx7600 ? kRNFirmwareNavi33 : kRNFirmwareNavi32;
    const bool complete = set.psp && set.smu && set.gc && (rx7600 || set.dmub_signed);
    if ((rx7600 || verified) && complete && !rn_boot_safe()) bootDefaults = rx7600 ? RN_BOOT_NAVI33 : RN_BOOT_NAVI32;
    else bootDefaults = RN_BOOT_NONE;
    setProperty(kRNBootSetKey, static_cast<uint64_t>(bootDefaults), 32);
    setProperty(kRNDefaultsKey, bootDefaults ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("rednavi-defaults-why", bootDefaults ? "on" : rn_boot_safe() ? "off: rednavi_safe=1" : !(rx7600 || verified) ? "off: this board is not verified for writing" : "off: built without all the firmware of this card");
    setProperty("firmware-navi32", kRNFirmwareNavi32.parts);
    setProperty("firmware-navi33", kRNFirmwareNavi33.parts);
    // Take the framebuffer slot only when a framebuffer will be published: otherwise (rednavi_safe=1, rednavi_fb=0) the firmware's one must stay, or the machine has no picture.
    uint32_t fb = 0;
    // A board that inherits the GOP's pipe (inherit_gop in its row, the RX 7600) takes the slot too when the boot console is on this card, unless rednavi_fb=0.
    uint32_t fbArg = 1;
    const bool fbDisabled = bootArg("rednavi_fb", &fbArg, sizeof(fbArg)) && fbArg == 0;
    const bool display = (verified && bootArg("rednavi_fb", &fb, sizeof(fb)) && fb == 1) || (path == RN_DISPLAY_INHERIT && !fbDisabled && !rn_boot_safe() && rnBootConsoleOn(dev));   // rednavi_safe=1: the firmware's framebuffer keeps the slot
    OSString *category = OSDynamicCast(OSString, getProperty(gIOMatchCategoryKey));
    const bool fbSlot = category && category->isEqualTo("IOFramebuffer");
    if (display != fbSlot) return nullptr;
    // RedNaviAccel2 matches the same device and reads this before the bring-up is over; it is false, not missing, when the defaults do not hold. Only the instance that takes the
    // card writes it: the other one may be probed after start() has withdrawn the defaults (release/rx7600).
    dev->setProperty(kRNAccel2DelayKey, bootDefaults ? rn_board_accel2_delay(deviceId, vramMB) : 0ull, 32);
    dev->setProperty(kRNBootSetKey, static_cast<uint64_t>(bootDefaults), 32);
    dev->setProperty(kRNDefaultsKey, bootDefaults ? kOSBooleanTrue : kOSBooleanFalse);
    return this;
}

// PCIe AtomicOps from the GPU to host memory, as Linux's pci_enable_atomic_ops_to_root (amdgpu asks for 32- and 64-bit completion). A shader atomic on a buffer in host memory
// leaves the GPU as a PCIe AtomicOp request; with the requester bit off (macOS never sets it) the request is dropped and the atomic does nothing: measured 2026-11-23 with
// tools/atomic_test.m, every device atomic on host memory was lost, the same test passed with the buffers in VRAM. Every switch port on the way needs AtomicOp routing, an upstream
// port must not block AtomicOp egress, and the root port must complete 32- and 64-bit AtomicOps. Only then is AtomicOp Requester Enable set, on the GPU function only. The
// path and the outcome are published as "pcie-atomics".
void RedNaviProbe::enableAtomicOps() {
    char text[512]; size_t at = 0;
    auto add = [&](const char *fmt, auto... a) { if (at < sizeof(text)) { const int k = snprintf(text + at, sizeof(text) - at, fmt, a...); if (k > 0) at += static_cast<size_t>(k); } };
    UInt8 cap = 0;
    if (!pci->findPCICapability(kIOPCIPCIExpressCapability, &cap) || !cap) { setProperty("pcie-atomics", "the GPU has no PCIe capability"); return; }
    bool ok = false;
    const char *why = "no root port found";
    IORegistryEntry *e = pci;
    for (int depth = 0; depth < 8 && e; depth++) {
        IORegistryEntry *up = e->getParentEntry(gIOServicePlane);
        IOPCIDevice *br = nullptr;
        while (up && !(br = OSDynamicCast(IOPCIDevice, up))) up = up->getParentEntry(gIOServicePlane);
        if (!br) break;
        e = br;
        UInt8 bc = 0;
        if (!br->findPCICapability(kIOPCIPCIExpressCapability, &bc) || !bc) { why = "a bridge without a PCIe capability"; break; }
        const uint32_t type = (br->configRead16(bc + 2) >> 4) & 0xF;
        const uint32_t cap2 = br->configRead32(bc + 0x24);
        const uint16_t ctl2 = br->configRead16(bc + 0x28);
        add("%02x:%02x.%x type %u cap2 0x%x ctl2 0x%x; ", br->getBusNumber(), br->getDeviceNumber(), br->getFunctionNumber(), type, cap2, ctl2);
        if (type == 5 || type == 6) {                              // switch upstream / downstream port
            if (!(cap2 & (1u << 6))) { why = "a switch port without AtomicOp routing"; break; }
            if (type == 5 && (ctl2 & (1u << 7))) { why = "an upstream port blocks AtomicOp egress"; break; }
            continue;
        }
        if (type == 4) {                                           // root port
            if ((cap2 & (3u << 7)) != (3u << 7)) why = "the root port does not complete 32- and 64-bit AtomicOps";
            else ok = true;
            break;
        }
        why = "an unexpected port type on the way to the root"; break;
    }
    uint16_t ctl2 = pci->configRead16(cap + 0x28);
    if (ok) { pci->configWrite16(cap + 0x28, ctl2 | (1u << 6)); ctl2 = pci->configRead16(cap + 0x28); }
    add("GPU ctl2 0x%x: %s", ctl2, ok ? ((ctl2 & (1u << 6)) ? "requester enabled" : "requester bit did not stick") : why);
    setProperty("pcie-atomics", text);
}

void RedNaviProbe::dumpPci() {
    uint32_t id = pci->configRead32(0x00);
    uint32_t sub = pci->configRead32(0x2C);
    uint8_t rev = pci->configRead8(0x08);
    IOLog("RedNavi: PCI %04x:%04x subsys %04x:%04x rev %02x\n", id & 0xFFFF, id >> 16, sub & 0xFFFF, sub >> 16, rev);

    for (uint8_t i = 0; i < 6; i++) {
        IODeviceMemory *m = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + i * 4);
        if (m) IOLog("RedNavi: BAR%u phys 0x%llx size 0x%llx\n", i, (uint64_t)m->getPhysicalAddress(), (uint64_t)m->getLength());
    }
}

void RedNaviProbe::dumpDiscovery() {
    // amdgpu waits up to 2 s for IFWI init before reading the table.
    uint32_t msg = 0;
    for (int i = 0; i < 2000; i++) {
        msg = rd(kRNMp0C2pmsg33);
        if (msg & 0x80000000u) break;
        IOSleep(1);
    }
    IOLog("RedNavi: C2PMSG_33 = 0x%08x\n", msg);

    uint32_t vramMB = rd(kRNRccConfigMemsize);
    IOLog("RedNavi: RCC_CONFIG_MEMSIZE = 0x%08x\n", vramMB);
    if (vramMB == 0 || vramMB == 0xFFFFFFFFu) {
        vramMB = kRNFallbackVramMB;
        IOLog("RedNavi: memsize register unusable, assuming %u MB\n", vramMB);
    }
    vramMbytes = vramMB;
    // The accelerator (RedNaviAccel2) publishes the card's memory size from this; it is on the PCI device because that is the one object both kexts have.
    if (pci) pci->setProperty("rednavi-vram-mb", static_cast<uint64_t>(vramMB), 32);

    uint64_t base = ((uint64_t)vramMB << 20) - kRNDiscoveryTmrOffset;
    uint32_t sig = vramRead(base);
    IOLog("RedNavi: discovery base=0x%llx sig=0x%08x (expect 0x%08x)\n", base, sig, kRNBinarySignature);
    if (sig != kRNBinarySignature) {
        IOLog("RedNavi: IP discovery signature not found\n");
        return;
    }

    // struct binary_header: u32 signature, u16 ver_major, u16 ver_minor, u16 checksum, u16 size, then table list.
    uint32_t ver = vramRead(base + 4);
    uint32_t csumSize = vramRead(base + 8);
    uint32_t size = csumSize >> 16;
    IOLog("RedNavi: IP discovery found: version %u.%u size %u bytes\n", ver & 0xFFFF, ver >> 16, size);
    if (size == 0 || size > kRNDiscoveryTmrSize) size = kRNDiscoveryTmrSize;

    // Copy the whole table. Read it back with: ioreg -rn RedNaviProbe -l -x | grep ip-discovery
    OSData *blob = OSData::withCapacity(size);
    if (!blob) return;
    for (uint32_t off = 0; off < size; off += 4) {
        uint32_t v = vramRead(base + off);
        blob->appendBytes(&v, sizeof(v));
    }
    setProperty("ip-discovery", blob);

    // Also log it as hex lines for tools/decode_discovery.py (IOSleep keeps the log buffer from overflowing).
    const uint32_t *d = static_cast<const uint32_t *>(blob->getBytesNoCopy());
    for (uint32_t off = 0; off + 16 <= size; off += 16) {
        const uint32_t *l = d + off / 4;
        IOLog("RedNavi: DISC %04x: %08x %08x %08x %08x\n", off, l[0], l[1], l[2], l[3]);
        if ((off & 0xFF) == 0xF0) IOSleep(5);
    }
    disc = blob;
}

// Walk the discovery table (layout in include/discovery.h) and return the first base address of
// instance 0 of the given hardware ID. Every read is bounds-checked against the copied table.
bool RedNaviProbe::ipBase(uint16_t hwId, uint32_t *base, uint32_t idx) {
    if (!disc) return false;
    const uint8_t *b = static_cast<const uint8_t *>(disc->getBytesNoCopy());
    uint32_t len = disc->getLength();
    auto u16 = [&](uint32_t o) -> uint32_t { return o + 2 <= len ? static_cast<uint32_t>(b[o] | (b[o + 1] << 8)) : 0u; };
    auto u32 = [&](uint32_t o) -> uint32_t { return o + 4 <= len ? u16(o) | (u16(o + 2) << 16) : 0; };

    bool base64 = false;
    uint32_t pos = rn_disc_find_ip(b, len, hwId, &base64);
    if (!pos || idx >= b[pos + 3]) return false;
    if (base64 && u32(pos + 8 + idx * 8 + 4) != 0) return false;   // above 4 GB, not a register offset we can use
    *base = u32(pos + 8 + idx * (base64 ? 8 : 4));
    return true;
}

// GB_ADDR_CONFIG for the user client (RADV's gpu info) and the VCN's GFX10_ADDR_CONFIG: the live register (GC base 0 + 0x13de) when the
// GPU is up, else the value of the GC version (rn_gb_addr_config_fallback: 0x444 on 11.0.3, 0x343 on 11.0.2). The register reads 0 in GFXOFF.
uint32_t RedNaviProbe::gbAddrConfig() {
    uint32_t v = 0;
    const uint32_t gc0 = gpu.reg_offset[RN_GC_HWIP][0][0];
    if (gpuLive && gc0) v = rd((gc0 + 0x13deu) * 4u);
    if (v && v != 0xffffffffu) return v;
    struct rn_ip_version gc = {11, 0, 3};
    if (asic) gc = asic->gc;
    else if (disc) rn_disc_ip_version(static_cast<const uint8_t *>(disc->getBytesNoCopy()), disc->getLength(), RN_HWID_GC, &gc);
    v = rn_gb_addr_config_fallback(gc);
    return v ? v : 0x444u;
}

// The "asic" property: which row of the ASIC table the card matched, and the IP versions the lookup read. A card that matched
// no row still gets the versions, which is what a new row is written from (docs/ADDING_A_GPU.md).
void RedNaviProbe::publishAsic() {
    OSDictionary *out = OSDictionary::withCapacity(12);
    if (!out) return;
    auto str = [&](const char *key, const char *value) {
        OSString *s = OSString::withCString(value);
        if (s) { out->setObject(key, s); s->release(); }
    };
    static const struct { const char *key; uint16_t hwId; } kBlocks[] = {
        {"gc", RN_HWID_GC}, {"dcn", RN_HWID_DMU}, {"mp0", RN_HWID_MP0}, {"mp1", RN_HWID_MP1}, {"sdma", RN_HWID_SDMA0},
    };
    for (const auto &blk : kBlocks) {
        struct rn_ip_version v;
        char text[16];
        if (disc && rn_disc_ip_version(static_cast<const uint8_t *>(disc->getBytesNoCopy()), disc->getLength(), blk.hwId, &v))
            snprintf(text, sizeof(text), "%u.%u.%u", v.major, v.minor, v.rev);
        else
            snprintf(text, sizeof(text), "not found");
        str(blk.key, text);
    }
    str("name", asic ? asic->name : "not in the table");
    if (asic) {
        str("model", board->model);
        str("write-stages", board->write_ok ? "yes" : "no (known from a Linux capture, constants of this board not in the kext)");
        str("firmware", asic->firmware);
        str("reg-headers", asic->reg_headers);
        str("dev-info", board->dev_info ? "DEV_INFO of this board, the rest of the ASIC" : asic->dev_info);
        str("display-ref", asic->display_ref);
    }
    setProperty("asic", out);
    out->release();
}

void RedNaviProbe::dumpRegs(const RNMailboxReg *list, size_t count, const char *property) {
    OSDictionary *out = OSDictionary::withCapacity(16);
    if (!out) return;
    uint32_t regLen = static_cast<uint32_t>(regs->getLength());

    for (size_t i = 0; i < count; i++) {
        const RNMailboxReg &r = list[i];
        uint32_t base = 0;
        if (!ipBase(r.hwId, &base, r.baseIdx)) {
            IOLog("RedNavi: %s: hardware ID %u base %u not in discovery table\n", r.name, r.hwId, r.baseIdx);
            continue;
        }
        uint32_t off = (base + r.dword) * 4;
        if (off + 4 > regLen) {
            IOLog("RedNavi: %s: byte offset 0x%x outside the %u byte register BAR\n", r.name, off, regLen);
            continue;
        }
        uint32_t v = rd(off);
        IOLog("RedNavi: %s @0x%05x = 0x%08x\n", r.name, off, v);
        OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(v), 64);
        if (n) { out->setObject(r.name, n); n->release(); }
    }
    setProperty(property, out);
    out->release();
}

// Copy one component into the VRAM staging buffer and run the bootloader handshake.
// Read the legacy x86 image of the PCI expansion ROM (amdgpu_read_bios / amdgpu_read_platform_bios).
void RedNaviProbe::dumpVbios() {
    uint32_t romReg = pci->configRead32(0x30);
    IODeviceMemory *rom = pci->getDeviceMemoryWithRegister(0x30);
    IOLog("RedNavi: ROM BAR register = 0x%08x, device memory %s\n", romReg, rom ? "present" : "absent");
    if (!rom) return;
    IOLog("RedNavi: ROM phys 0x%llx size 0x%llx\n", (uint64_t)rom->getPhysicalAddress(), (uint64_t)rom->getLength());

    pci->configWrite32(0x30, romReg | 1);                    // expansion ROM enable
    IOMemoryMap *map = pci->mapDeviceMemoryWithRegister(0x30);
    if (!map) { IOLog("RedNavi: could not map the expansion ROM\n"); pci->configWrite32(0x30, romReg); return; }

    const volatile uint8_t *p = reinterpret_cast<const volatile uint8_t *>(map->getVirtualAddress());
    uint32_t mapLen = static_cast<uint32_t>(map->getLength());
    uint32_t sig = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8);
    uint32_t size = static_cast<uint32_t>(p[2]) * 512;       // legacy image size in 512 byte units
    IOLog("RedNavi: ROM signature 0x%04x (expect 0xaa55), first image %u bytes, mapping %u bytes\n", sig, size, mapLen);
    if (sig == 0xAA55 && size && size <= mapLen && size <= (1u << 20)) {
        OSData *blob = OSData::withCapacity(size);
        if (blob) {
            for (uint32_t i = 0; i < size; i++) { uint8_t b = p[i]; blob->appendBytes(&b, 1); }
            setProperty("vbios", blob);
            vbiosCopy = blob;
            IOLog("RedNavi: VBIOS image of %u bytes published\n", size);
        }
    }
    map->release();
    pci->configWrite32(0x30, romReg);                        // leave the ROM decode as we found it
}

// One AUX transaction on engine `eng`, mirroring acquire_engine / submit_channel_request / read_channel_reply in dce_aux.c.
// action is the command nibble already shifted left by 4 (DP read 0x90, I2C write+MOT 0x40, I2C read 0x10, I2C read+MOT 0x50).
bool RedNaviProbe::auxTransfer(uint32_t eng, uint32_t action, uint32_t addr, uint8_t *data, uint32_t len, uint32_t *status, uint32_t *reply) {
    uint32_t dmu = 0;
    if (!ipBase(kRNHwIdDmu, &dmu, 2)) return false;
    uint32_t base = dmu + 0x1f50 + eng * 0x1c;           // DP_AUXn_AUX_CONTROL
    auto R = [&](uint32_t d) { return rd((base + d) * 4); };
    auto W = [&](uint32_t d, uint32_t v) { wr((base + d) * 4, v); };
    const uint32_t CONTROL = 0, SWCTL = 1, ARB = 2, INTC = 3, STAT = 4, DATA = 6;
    bool isWrite = (action == 0x80) || (action == 0x00) || (action == 0x40);
    *status = 0; *reply = 0xFF;

    if (!(R(CONTROL) & 1)) W(CONTROL, R(CONTROL) | 1);                    // AUX_EN
    W(ARB, R(ARB) | (1u << 16));                                           // AUX_SW_USE_AUX_REG_REQ
    if (((R(ARB) >> 2) & 3) != 1) { *status = R(ARB); W(ARB, (R(ARB) & ~(1u << 16)) | (1u << 17)); return false; }   // SW_CAN_ACCESS_AUX

    W(INTC, R(INTC) | (1u << 1));                                          // AUX_SW_DONE_ACK
    for (int i = 0; i < 100 && (R(STAT) & 1); i++) IODelay(100);

    uint32_t wr_bytes = (len ? 4 : 3) + (isWrite ? len : 0);
    W(SWCTL, (R(SWCTL) & ~((0xFu << 4) | (0xFFFFu << 16))) | (0u << 4) | (wr_bytes << 16));
    // AUX_SW_INDEX 0, AUX_SW_DATA_RW 0, autoincrement disabled for the first byte only
    uint32_t v = (1u << 31) | ((action | ((addr >> 16) & 0xF)) << 8);
    W(DATA, v);
    v &= ~(1u << 31);
    W(DATA, (v & 0xFFFF00FFu) | (((addr >> 8) & 0xFF) << 8));
    W(DATA, (v & 0xFFFF00FFu) | ((addr & 0xFF) << 8));
    if (len) W(DATA, (v & 0xFFFF00FFu) | (((len - 1) & 0xFF) << 8));
    if (isWrite) for (uint32_t i = 0; i < len; i++) W(DATA, (v & 0xFFFF00FFu) | (static_cast<uint32_t>(data[i]) << 8));
    W(SWCTL, R(SWCTL) | 1);                                                // AUX_SW_GO

    uint32_t st = 0;
    bool done = false;
    for (int i = 0; i < 2000; i++) { st = R(STAT); if (st & 1) { done = true; break; } IODelay(100); }
    *status = st;
    bool ok = false;
    uint32_t count = (st >> 24) & 0x1F;
    const uint32_t bad = (1u << 7) | (7u << 4) | (1u << 9) | (1u << 14) | (1u << 20) | (1u << 22) | (1u << 23);   // timeouts, HPD disconnect, invalid reply bits
    if (done && !(st & bad) && count) {
        W(DATA, 0);                                                        // AUX_SW_INDEX = 0
        W(DATA, 1u << 31);                                                 // AUX_SW_AUTOINCREMENT_DISABLE
        W(DATA, (1u << 31) | 1u);                                          // AUX_SW_DATA_RW = 1
        uint32_t first = (R(DATA) >> 8) & 0xFF;
        *reply = first >> 4;
        if (*reply == 0) {
            uint32_t n = count - 1;
            for (uint32_t i = 0; i < n && i < len; i++) data[i] = (R(DATA) >> 8) & 0xFF;
            ok = true;
        }
    }
    W(ARB, (R(ARB) & ~(1u << 16)) | (1u << 17));                           // release: DONE_USING_AUX_REG, clear USE request
    return ok;
}

// Queue one 64-byte command in inbox1 and wait for the firmware to consume it (dmub_srv_cmd_queue / _execute).
bool RedNaviProbe::dmubSend(const uint8_t *cmd, uint32_t len, uint32_t reply[16]) {
    if (!dmubUp || len > 64) return false;
    const uint32_t IN_WP = 0x1d6, IN_RP = 0x1d7;
    uint32_t wp = rd((dmubDmu + IN_WP) * 4), slot = wp % kRNDmubRbSize;
    if (rn::gone(wp)) return false;                          // the card is gone: no command to send, nothing to wait for
    uint64_t slotAddr = dmubMailbox + slot;
    for (uint32_t i = 0; i < 64; i += 4) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < 4; k++) if (i + k < len) v |= static_cast<uint32_t>(cmd[i + k]) << (8 * k);
        vramWrite(slotAddr + i, v);
    }
    uint32_t newWp = (wp + 64) % kRNDmubRbSize;
    wr((dmubDmu + IN_WP) * 4, newWp);
    uint32_t rp = 0;
    for (int i = 0; i < 1000; i++) { rp = rd((dmubDmu + IN_RP) * 4); if (rp == newWp) break; IOSleep(1); }
    for (uint32_t i = 0; i < 16; i++) reply[i] = vramRead(slotAddr + i * 4);
    if (rp != newWp) setProperty("dmub-timeouts", static_cast<uint64_t>(++dmubTimeouts), 32);
    return rp == newWp;
}

// VBIOS command tables executed by the DMCUB (DMUB_CMD__VBIOS), the way dc/bios/command_table2.c does when
// dc->debug.dmub_command_table is set. Here: DIG1_TRANSMITTER_CONTROL with action INIT for path 0
// (DisplayPort, UNIPHY2 enum 1 = transmitter E = phy id 4, HPD pin 5).
void RedNaviProbe::dpInit() {
    uint32_t arg = 0;
    if (!bootArg("rednavi_dp_init", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: DP transmitter init not requested (boot-arg rednavi_dp_init=1)\n");
        return;
    }
    if (!dmubUp) { IOLog("RedNavi: DP init: DMCUB not running\n"); return; }
    if (!board) { IOLog("RedNavi: DP init: no board\n"); return; }
    const struct rn_dp_path &dp = board->dp;
    uint8_t cmd[64] = {};
    // header: type DMUB_CMD__VBIOS (128), sub_type DIG1_TRANSMITTER_CONTROL (1), payload 16 bytes (<< 24)
    cmd[0] = 128; cmd[1] = 1; cmd[3] = 16;
    // struct dig_transmitter_control_parameters_v1_6 at offset 4
    cmd[4 + 0] = dp.phy_id;          // phyid (the RX 7800 XT: 4, UNIPHY E)
    cmd[4 + 1] = 7;       // ATOM_TRANSMITTER_ACTION_INIT
    cmd[4 + 2] = 0;       // digmode: DP
    cmd[4 + 3] = dp.lanes;           // lanenum
    cmd[4 + 8] = dp.hpd_sel;         // hpdsel (the RX 7800 XT: pin id 5)
    cmd[4 + 9] = 0;       // digfe_sel
    cmd[4 + 10] = dp.connector_id;   // connector object id (19: DisplayPort)
    uint32_t reply[16];
    bool ok = dmubSend(cmd, 20, reply);
    IOLog("RedNavi: DP transmitter INIT via DMUB: %s, slot %08x %08x %08x %08x %08x\n", ok ? "consumed" : "NOT consumed", reply[0], reply[1], reply[2], reply[3], reply[4]);
    const char *n[3] = {"consumed", "slot0", "slot1"};
    uint32_t v[3] = {ok, reply[0], reply[1]};
    rnPublish(this, "dp-init", n, v, 3);
}

bool RedNaviProbe::dpcdWrite(uint32_t eng, uint32_t addr, const uint8_t *d, uint32_t n) {
    uint8_t buf[16];
    if (n > 16) return false;
    memcpy(buf, d, n);
    return rn_dp::untilAnswered([&](uint32_t *rep) { uint32_t st; return auxTransfer(eng, 0x80, addr, buf, n, &st, rep); }, [this] { dpDefers++; IOSleep(1); });
}

bool RedNaviProbe::dpcdRead(uint32_t eng, uint32_t addr, uint8_t *d, uint32_t n) {
    return rn_dp::untilAnswered([&](uint32_t *rep) { uint32_t st; return auxTransfer(eng, 0x90, addr, d, n, &st, rep); }, [this] { dpDefers++; IOSleep(1); });
}

// DIG1_TRANSMITTER_CONTROL for the board's DisplayPort path (the RX 7800 XT: phy id 4, HPD 5, connector id 19) through the DMCUB.
bool RedNaviProbe::dpTx(uint8_t action, uint8_t modeOrLane, uint8_t lanes, uint32_t symclk10k) {
    if (!board) return false;
    uint8_t cmd[64] = {};
    cmd[0] = 128; cmd[1] = 1; cmd[3] = 16;
    cmd[4 + 0] = dpNow().phy_id; cmd[4 + 1] = action; cmd[4 + 2] = modeOrLane; cmd[4 + 3] = lanes;
    memcpy(cmd + 4 + 4, &symclk10k, 4);
    cmd[4 + 8] = dpNow().hpd_sel; cmd[4 + 9] = 0; cmd[4 + 10] = dpNow().connector_id;
    if (hdmiPipe) {
        // The firmware of the machine runs the DMCUB here: the 60-byte v1.7 command as Linux fills it (its trace of a move
        // to this connector). Linux selects no stream encoder for DisplayPort (the HDMI commands need one on this firmware).
        cmd[3] = 60;
        cmd[4 + 10] = action == 1 ? 0 : dpNow().connector_id;
        cmd[4 + 11] = action == 11 ? 0xf6 : 0xf4;                  // HPO instance of an output that is not HPO
    }
    uint32_t reply[16];
    const bool ok = dmubSend(cmd, hdmiPipe ? 64 : 20, reply);
    if (!ok && !getProperty("dp-tx-fail")) {             // the first command the DMCUB did not consume in this boot
        char text[96];
        snprintf(text, sizeof(text), "phy%u action %u wptr %x rptr %x", dpNow().phy_id, action,
                 rd((dmubDmu + 0x1d6) * 4), rd((dmubDmu + 0x1d7) * 4));
        setProperty("dp-tx-fail", text);
    }
    return ok;
}

void RedNaviProbe::dpTrain(bool requested) {
    uint32_t arg = 0;
    if (!requested && (!bootArg("rednavi_dp_train", &arg, sizeof(arg)) || arg != 1)) {
        IOLog("RedNavi: DP link training not requested (boot-arg rednavi_dp_train=1)\n");
        return;
    }
    if (!dmubUp) { IOLog("RedNavi: DP training: DMCUB not running\n"); return; }
    if (!board) { IOLog("RedNavi: DP training: no board\n"); return; }
    // Link rate: RBR (0x06, 162000 kHz symbol clock) like Linux uses for 1080p60 8 bpc, which is also the state the replay table
    // was captured in (DP_DTO0, VID_M/N); rednavi_dp_rate=0x14 selects HBR2 as before.
    uint32_t rateArg = selRate;                                             // from the selected mode (RBR for 1080p60)
    bootArg("rednavi_dp_rate", &rateArg, sizeof(rateArg));
    const uint32_t aux = dpNow().aux, rateCode = rateArg, symclk10k = rateCode * 27000 / 10;
    uint32_t dmu = dmubDmu;
    // DP and DIG back end registers of the board's DIG instance (dcn_3_2_0_offset.h, base index 2; the literals are the DP4/DIG4 ones, rn_dig_off moves them)
    const uint8_t dig = dpNow().dig;
    const uint32_t DP_CONFIG = rn_dig_off(0x250b, dig), DP_LINK_CNTL = rn_dig_off(0x2508, dig), DP_DPHY_CNTL = rn_dig_off(0x2517, dig), DP_PATTERN_SEL = rn_dig_off(0x2518, dig), DP_SCRAM = rn_dig_off(0x251e, dig);
    const uint32_t DIG_BE_CNTL = rn_dig_off(0x24b1, dig);
    auto R = [&](uint32_t d) { return rd((dmu + d) * 4); };
    auto W = [&](uint32_t d, uint32_t v) { wr((dmu + d) * 4, v); };
    auto U = [&](uint32_t d, uint32_t mask, uint32_t v) { W(d, (R(d) & ~mask) | (v & mask)); };

    if (requested) dpStep("dp train: DPCD read");
    uint8_t caps[16] = {};
    if (!dpcdRead(aux, 0, caps, 16)) { IOLog("RedNavi: DP training: no DPCD\n"); return; }
    const uint32_t sinkLanes = caps[2] & 0x1f;                               // MAX_LANE_COUNT: a cable or an adapter may carry two
    const uint32_t lanes = (sinkLanes == 1 || sinkLanes == 2) && sinkLanes < dpNow().lanes ? sinkLanes : dpNow().lanes;
    dpLanes = lanes;
    bool tps3 = (caps[2] & 0x40) != 0 && rateCode >= 0x14, enhanced = (caps[2] & 0x80) != 0;
    const bool tps4 = rateCode >= 0x1e;                                      // dpCaps allows HBR3 only with TPS4
    const uint32_t eqWait = (caps[14] & 0x7f) >= 1 && (caps[14] & 0x7f) <= 4 ? (caps[14] & 0x7f) * 4u : 1u;      // TRAINING_AUX_RD_INTERVAL, ms

    // Sink and source setup (dp_enable_link_phy, enc1_configure_encoder, dcn10_link_encoder_setup)
    // A requested training (the HDMI switch) follows the order of the Linux trace: sink to D3, transmitter on, sink to
    // D0, then the link settings. With D0 and the settings sent before the transmitter, training passed once and then
    // failed twice with no lane locked.
    if (requested) dpStep("dp train: sink power");
    uint8_t d0 = requested ? 2 : 1;
    dpcdWrite(aux, 0x600, &d0, 1);                                          // SET_POWER
    // The source side registers. On the firmware's HDMI pipe they are touched only once the transmitter runs: the symbol
    // clock of the PHY is off before that, and a DIG4 access with only the clock gate forced on hung the machine.
    const auto source = [&]() {
        if (requested) {
            dpStep("dp train: first DIG register read");
            setProperty("dp-dig-before", R(DIG_BE_CNTL), 32);
            dpStep("dp train: link encoder hot plug pin");
            U(DIG_BE_CNTL, 7u << 28, static_cast<uint32_t>(dpNow().hpd_sel - 1) << 28);
            dpStep("dp train: DIG_BE_CNTL mode");
        }
        U(DIG_BE_CNTL, 0xFu << 16, 0);                                      // DIG_MODE = DP
        if (requested) dpStep("dp train: DP_CONFIG");
        U(DP_CONFIG, 3, lanes - 1);                                         // DP_UDI_LANES
        if (requested) dpStep("dp train: DP_DPHY_SCRAM_CNTL");
        U(DP_SCRAM, 1u << 4, 1u << 4);                                      // DPHY_SCRAMBLER_ADVANCE
    };
    if (!requested) source();
    uint8_t link[2] = {static_cast<uint8_t>(rateCode), static_cast<uint8_t>(lanes | (enhanced ? 0x80 : 0))};
    if (!requested) {
        dpcdWrite(aux, 0x100, link, 2);                                     // LINK_BW_SET, LANE_COUNT_SET
        uint8_t ds = 0; dpcdWrite(aux, 0x107, &ds, 1);                      // no downspread
        uint8_t enc = 1; dpcdWrite(aux, 0x108, &enc, 1);                    // 8b/10b
    }
    if (requested) dpStep("dp train: transmitter enable");
    bool txOk = dpTx(1, 0, static_cast<uint8_t>(lanes), symclk10k);          // ATOM_TRANSMITTER_ACTION_ENABLE
    if (requested) {
        for (int i = 0; i < 20 && txOk && !dpClocked(); i++) IOSleep(1);
        if (!txOk || !dpClocked()) return;                                  // no symbol clock: leave the DIG registers alone
        source();
        dpStep("dp train: sink link setup");
        uint32_t wrote = 0;
        const auto put = [&](uint32_t bit, uint32_t addr, uint8_t v) {
            for (int i = 0; i < 5; i++) {                                   // a sink just woken may defer
                if (dpcdWrite(aux, addr, &v, 1)) { wrote |= 1u << bit; return; }
                IOSleep(2);
            }
        };
        put(0, 0x600, 1);                                                   // D0
        IOSleep(10);
        put(1, 0x102, 0);
        put(2, 0x108, 1);                                                   // 8b/10b
        put(3, 0x107, 0x10);                                                // downspread, as Linux
        put(4, 0x101, link[1]);
        put(5, 0x100, link[0]);
        if (dpTry.dsc || fecSink) {                                         // FEC_CONFIGURATION and the transmitter's side, before the training (dp_set_fec_ready)
            put(6, 0x120, dpTry.dsc);
            fecSink = dpTry.dsc;
            U(DP_DPHY_CNTL, 3u << 4, dpTry.dsc ? 1u << 5 : 0);
        }
        uint8_t back[2] = {}, power = 0;
        dpcdRead(aux, 0x100, back, 2);
        dpcdRead(aux, 0x600, &power, 1);
        const char *const n[] = {"wrote", "link_bw", "lane_count", "power"};
        const uint32_t v[] = {wrote, back[0], back[1], power};
        rnPublish(this, "dp-sink", n, v, 4);
    }
    IOLog("RedNavi: DP training: transmitter ENABLE %s, DIG4 BE_CNTL=0x%08x, link %02x %02x\n", txOk ? "consumed" : "NOT consumed", R(DIG_BE_CNTL), link[0], link[1]);

    uint8_t vs[4] = {0, 0, 0, 0}, pe[4] = {0, 0, 0, 0};
    uint8_t st[6] = {};
    bool crOk = false, eqOk = false;
    uint32_t crTries = 0, eqTries = 0;
    bool sent = true;                                                       // false: the DMCUB stands, and each further command would wait for its time-out
    auto laneSet = [&](uint32_t i) -> uint8_t { return static_cast<uint8_t>(vs[i] | (pe[i] << 3) | (vs[i] == 3 ? 4 : 0) | (pe[i] == 3 ? 0x20 : 0)); };
    auto applyDrive = [&](void) {
        for (uint32_t i = 0; i < lanes && sent; i++) sent = dpTx(11, laneSet(i), static_cast<uint8_t>(lanes), symclk10k);   // SETUP_VSEMPH
    };
    const uint32_t defersBefore = dpDefers;
    auto readStatus = [&]() { return dpcdRead(aux, 0x202, st, 6); };
    auto adjust = [&]() {
        for (uint32_t i = 0; i < lanes; i++) {
            uint8_t req = st[4 + i / 2];
            uint8_t sh = (i & 1) ? 4 : 0;
            vs[i] = (req >> sh) & 3;
            pe[i] = (req >> (sh + 2)) & 3;
            if (vs[i] + pe[i] > 3) pe[i] = 3 - vs[i];
        }
    };

    // Clock recovery: TPS1
    if (requested) dpStep("dp train: clock recovery registers");
    U(DP_PATTERN_SEL, 3, 0);
    U(DP_LINK_CNTL, 1u << 4, 0);                                            // training not complete
    U(DP_DPHY_CNTL, 1u << 16, 0);                                           // PHY bypass off: send the training pattern
    if (requested) dpStep("dp train: clock recovery");
    for (crTries = 1; crTries <= 8 && !crOk; crTries++) {
        applyDrive();
        uint8_t tr[5] = {0x21, laneSet(0), laneSet(1), laneSet(2), laneSet(3)};   // TPS1, scrambling disabled, lane drive
        dpcdWrite(aux, 0x102, tr, 5);
        IOSleep(1);                                                         // TRAINING_AUX_RD_INTERVAL: 100 us minimum
        const bool answered = readStatus();                                 // without an answer st is from before this drive: neither a success nor a wish
        crOk = answered && rn_dp::lanesHave(st, lanes, 1);
        if (!crOk && answered) adjust();
    }
    if (requested) dpStep("dp train: equalisation");
    if (crOk) {
        // Channel equalisation: TPS3 when the sink has it (HBR2), else TPS2
        U(DP_PATTERN_SEL, 3, tps4 ? 3 : tps3 ? 2 : 1);
        uint8_t pat = tps4 ? 0x07 : tps3 ? 0x23 : 0x22;                     // TPS4 is sent scrambled
        for (eqTries = 1; eqTries <= 6 && !eqOk; eqTries++) {
            applyDrive();
            uint8_t tr[5] = {pat, laneSet(0), laneSet(1), laneSet(2), laneSet(3)};
            dpcdWrite(aux, 0x102, tr, 5);
            IOSleep(tps4 ? eqWait : 1);                                     // 400 us default interval
            const bool answered = readStatus();
            eqOk = answered && rn_dp::lanesHave(st, lanes, 7) && (st[2] & 1);
            if (!eqOk && answered) adjust();
        }
    }
    if (requested) dpStep("dp train: training end");
    uint8_t off = 0;
    dpcdWrite(aux, 0x102, &off, 1);                                         // training pattern off
    if (crOk && eqOk) U(DP_LINK_CNTL, 1u << 4, 1u << 4);                    // DP_LINK_TRAINING_COMPLETE
    if (requested && dpTry.dsc && crOk && eqOk) { IODelay(20); U(DP_DPHY_CNTL, 1u << 4, 1u << 4); }      // DPHY_FEC_EN (dp_set_fec_enable)
    readStatus();
    IOLog("RedNavi: DP training: CR %s after %u tries, EQ %s after %u tries; DPCD 202..207 = %02x %02x %02x %02x %02x %02x; drive vs %u%u%u%u pe %u%u%u%u\n",
          crOk ? "done" : "FAILED", crTries, eqOk ? "done" : "FAILED", eqTries, st[0], st[1], st[2], st[3], st[4], st[5],
          vs[0], vs[1], vs[2], vs[3], pe[0], pe[1], pe[2], pe[3]);
    const char *n[10] = {"tx_ok", "cr_ok", "eq_ok", "cr_tries", "eq_tries", "status_202_203", "status_204_205", "adjust_206_207", "tps3", "defers"};
    uint32_t v[10] = {txOk, crOk, eqOk, crTries, eqTries, static_cast<uint32_t>(st[0] | (st[1] << 8)), static_cast<uint32_t>(st[2] | (st[3] << 8)), static_cast<uint32_t>(st[4] | (st[5] << 8)), tps3, dpDefers - defersBefore};
    rnPublish(this, "dp-train", n, v, 10);
}

// What the screen shows from the moment the pipe is up until WindowServer draws the desktop: the RedNavi splash (assets/splash_1920x1080.png), at its
// own size in the middle of the screen, or with boot-arg rednavi_testpattern=1 the colour test pattern below. A screen that stays on this image is the sign that the boot did not go on.
//
// The test pattern is a recognisable XRGB8888 image: red/green gradient, a checker in blue, a white frame and
// eight colour bars along the bottom, so a wrong pitch, offset or format is obvious on screen.
void RedNaviProbe::fillScanout() {
    static const uint32_t bars[8] = {0xFFFFFF, 0xFFFF00, 0x00FFFF, 0x00FF00, 0xFF00FF, 0xFF0000, 0x0000FF, 0x000000};
    const uint32_t W = selMode.hactive, H = selMode.vactive;
    uint32_t testPattern = 0;
    bootArg("rednavi_testpattern", &testPattern, sizeof(testPattern));
    if (testPattern != 1) {
        const int32_t sw = kSplash1920x1080Width, sh = kSplash1920x1080Height;
        const int32_t x0 = (static_cast<int32_t>(W) - sw) / 2, y0 = (static_cast<int32_t>(H) - sh) / 2;
        const uint32_t ground = kSplash1920x1080Colour[0];                     // the image's first corner, for the margins of a larger mode
        if (x0 > 0 || y0 > 0) {
            for (int32_t y = 0; y < static_cast<int32_t>(H); y++) {
                const bool above = y < y0 || y >= y0 + sh;
                for (int32_t x = 0; x < static_cast<int32_t>(W); x++) {
                    if (!above && x == x0 && x0 >= 0) x += sw;                  // the image covers these
                    if (x < static_cast<int32_t>(W)) vramWrite(kRNScanoutVramOff + (static_cast<uint64_t>(y) * selPitch + x) * 4, ground);
                }
                if ((y & 63) == 0) IOSleep(1);
            }
        }
        int32_t x = 0, y = 0;
        for (uint32_t r = 0; r < kSplash1920x1080Runs; r++) {
            const uint32_t v = kSplash1920x1080Colour[r];
            for (uint32_t n = kSplash1920x1080Length[r]; n; n--) {
                const int32_t px = x0 + x, py = y0 + y;
                if (px >= 0 && py >= 0 && px < static_cast<int32_t>(W) && py < static_cast<int32_t>(H))
                    vramWrite(kRNScanoutVramOff + (static_cast<uint64_t>(py) * selPitch + px) * 4, v);
                if (++x == sw) { x = 0; y++; if ((y & 63) == 0) IOSleep(1); }
            }
        }
        return;
    }
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            uint32_t v;
            if (x < 8 || x + 8 >= W || y < 8 || y + 8 >= H) v = 0xFFFFFF;
            else if (y >= H - H / 6) v = bars[(x * 8) / W];
            else {
                uint32_t r = (x * 255) / W, g = (y * 255) / H, b = (((x >> 4) + (y >> 4)) & 1) ? 200 : 60;
                v = (r << 16) | (g << 8) | b;
            }
            vramWrite(kRNScanoutVramOff + (static_cast<uint64_t>(y) * selPitch + x) * 4, v);
        }
        if ((y & 63) == 0) IOSleep(1);
    }
}

// Opt-in (rednavi_smu=1): first talk to the SMU through the compat layer. Only read-style messages: the
// test message, the firmware version and the driver interface version. Published as "smu-info".
void RedNaviProbe::smuProbe(const char *property, bool send) {
    uint32_t arg = 0;
    if (!bootArg("rednavi_smu", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: SMU messages not requested (boot-arg rednavi_smu=1)\n");
        return;
    }
    uint32_t mp1 = 0;
    if (!ipBase(kRNHwIdMp1, &mp1)) { IOLog("RedNavi: SMU: no MP1 base\n"); return; }

    struct rn_device dev;
    struct rn_device *adev = &dev;       // the RREG32 macros expect a pointer called adev
    rn_device_init(adev, "RedNavi SMU", reinterpret_cast<volatile void *>(regs->getVirtualAddress()), regs->getLength());
    adev->reg_offset[RN_MP1_HWIP][0][0] = mp1;

    OSDictionary *out = OSDictionary::withCapacity(12);
    if (!out) return;
    rnPublishOne(out, "mp1_base", mp1);
    // MP1_FIRMWARE_FLAGS (SMN 0x3b10024: MP1_Public | smnMP1_FIRMWARE_FLAGS) through the NBIO RSMU index/data pair;
    // bit 0 is INTERRUPTS_ENABLED, which smu_v13_0_check_fw_status wants set before messages are sent.
    uint32_t nbif = 0;
    if (ipBase(108, &nbif, 1)) {
        wr((nbif + 0) * 4, 0x03b10024u);
        rnPublishOne(out, "fw_flags", rd((nbif + 1) * 4));
        rnPublishOne(out, "nbif_base1", nbif);
    }
    rnPublishOne(out, "c2pmsg_66_before", RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_66));
    rnPublishOne(out, "c2pmsg_82_before", RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_82));
    rnPublishOne(out, "c2pmsg_90_before", RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90));
    // The whole MP1 mailbox block and the PSP state, to compare with docs/logs/linux-reference/smu_mailbox_normal.txt.
    for (uint32_t n = 66; n <= 90; n++) {
        char key[24];
        snprintf(key, sizeof(key), "m1_%u", n);
        rnPublishOne(out, key, rd((mp1 + 0x282 + (n - 66)) * 4));
    }
    uint32_t mp0 = 0;
    if (ipBase(kRNHwIdMp0, &mp0)) {
        rnPublishOne(out, "m0_33", rd((mp0 + 0x61) * 4));
        rnPublishOne(out, "m0_35", rd((mp0 + 0x63) * 4));
        rnPublishOne(out, "m0_81", rd((mp0 + 0x91) * 4));
    }
    static const struct { const char *name; uint32_t msg; uint32_t arg; } msgs[] = {
        {"smu_version", PPSMC_MSG_GetSmuVersion, 0},
        {"driver_if_version", PPSMC_MSG_GetDriverIfVersion, 0},
        {"test", PPSMC_MSG_TestMessage, 0x12345678},
    };
    for (const auto &m : msgs) {
        if (!send) break;                    // read-only call: only the registers above
        uint32_t result = 0, resp = 0;
        int rc = rn_smu13_send(adev, m.msg, m.arg, &result, &resp, 100000);
        IOLog("RedNavi: SMU %s: rc %d, response 0x%x, argument 0x%08x\n", m.name, rc, resp, result);
        char key[40];
        snprintf(key, sizeof(key), "%s_rc", m.name);
        rnPublishOne(out, key, static_cast<uint64_t>(static_cast<uint32_t>(rc)));
        snprintf(key, sizeof(key), "%s_resp", m.name);
        rnPublishOne(out, key, resp);
        snprintf(key, sizeof(key), "%s_arg", m.name);
        rnPublishOne(out, key, result);
        if (rc == -ETIMEDOUT) WREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90, 1);   // diagnostic only: let the next message try
    }
    rnPublishOne(out, "c2pmsg_90_after", RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90));
    // Experiment (boot-arg rednavi_smu_enable=1): Linux's smu_smc_hw_setup ends with EnableAllSmuFeatures; the RLC autoload may
    // wait for it. Allowed mask first (smu_feature_set_allowed_mask), then the enable, then the features that are running.
    uint32_t en = 0;
    if (send && bootArg("rednavi_smu_enable", &en, sizeof(en)) && en == 1) {
        // smu_smc_hw_setup does these before it enables the features: tell the SMU where the driver and tool tables are (in VRAM, as
        // in Linux), then run the DC BTC. The power firmware stopped answering messages a few seconds after the enable without them.
        const uint64_t drvMc = kRNVramMcBase + RN_SMU_DRIVER_TABLE_OFF, toolMc = kRNVramMcBase + 0x0C320000ull;
        for (uint32_t o = 0; o < 0x40000; o += 4) vramWrite(RN_SMU_DRIVER_TABLE_OFF + o, 0);
        struct { const char *name; uint32_t msg; uint32_t arg; } steps[] = {
            {"drv_hi", PPSMC_MSG_SetDriverDramAddrHigh, static_cast<uint32_t>(drvMc >> 32)},
            {"drv_lo", PPSMC_MSG_SetDriverDramAddrLow, static_cast<uint32_t>(drvMc)},
            {"tool_hi", PPSMC_MSG_SetToolsDramAddrHigh, static_cast<uint32_t>(toolMc >> 32)},
            {"tool_lo", PPSMC_MSG_SetToolsDramAddrLow, static_cast<uint32_t>(toolMc)},
            {"run_btc", PPSMC_MSG_RunDcBtc, 0},
            {"allow_hi", PPSMC_MSG_SetAllowedFeaturesMaskHigh, 0xFFFFFFFFu},
            {"allow_lo", PPSMC_MSG_SetAllowedFeaturesMaskLow, 0xFFFFFFFFu},
            {"enable_all", PPSMC_MSG_EnableAllSmuFeatures, 0},
            {"running_lo", PPSMC_MSG_GetRunningSmuFeaturesLow, 0},
            {"running_hi", PPSMC_MSG_GetRunningSmuFeaturesHigh, 0},
            {"disallow_gfxoff", PPSMC_MSG_DisallowGfxOff, 0},
        };
        // SDMA0_VERSION reads 0x600 on a healthy card and 0 while the graphics block is power gated (GFXOFF); sample it around the
        // messages to see when it goes dark. absolute dword 0x1295 (GC base 0x1260 + 0x35, as in the Linux reference in docs/logs).
        const uint32_t sdmaVersion = 0x1295 * 4;
        rnPublishOne(out, "sdma_version_before_enable", rd(sdmaVersion));
        for (auto &st : steps) {
            uint32_t result = 0, resp = 0;
            int rc = rn_smu13_send(adev, st.msg, st.arg, &result, &resp, 3000000);   // RunDcBtc can take a while
            if (st.msg == PPSMC_MSG_DisallowGfxOff && rc == 0 && resp == PPSMC_Result_OK) gfxOffAllowed = false;
            if (st.msg == PPSMC_MSG_AllowGfxOff && rc == 0 && resp == PPSMC_Result_OK) gfxOffAllowed = true;
            IOLog("RedNavi: SMU %s: rc %d, response 0x%x, argument 0x%08x\n", st.name, rc, resp, result);
            char key[40];
            snprintf(key, sizeof(key), "%s_rc", st.name); rnPublishOne(out, key, static_cast<uint64_t>(static_cast<uint32_t>(rc)));
            snprintf(key, sizeof(key), "%s_arg", st.name); rnPublishOne(out, key, result);
            snprintf(key, sizeof(key), "%s_sdma_version", st.name); rnPublishOne(out, key, rd(sdmaVersion));
            if (rc == -ETIMEDOUT) break;
        }
        smuEnabled = true;
        // Opt-in (rednavi_gfxclk=<MHz>): pin the graphics clock (PPCLK_GFX 0) with soft min and max, what Linux's smu_v13_0_set_soft_freq_limited_range sends for the
        // 'high' performance level. Without it the DPM state is left to the firmware: measured 2026-11-08, a compositor render pass of a few draws takes 3 to 5 ms on the card
        // (an empty submit and wait takes 34 us), and the DPM table of this card has GFX levels of 500 and 2675 MHz.
        uint32_t gfxclk = 0;
        // The kernel keeps only the first 1024 characters of the boot-args and the desktop's are at that limit, so the value can also be a property of the kext's personality.
        if (!bootArg("rednavi_gfxclk", &gfxclk, sizeof(gfxclk))) { OSNumber *n = OSDynamicCast(OSNumber, getProperty("rednavi_gfxclk")); if (n) gfxclk = n->unsigned32BitValue(); }
        if (gfxclk >= 500 && gfxclk <= 2800) {
            gfxPinRequested = true;
            gfxPinMhz = gfxclk;
            uint32_t result = 0, resp = 0;
            int rc1 = rn_smu13_send(adev, PPSMC_MSG_SetSoftMaxByFreq, (0u << 16) | gfxclk, &result, &resp, 1000000);
            int rc2 = rn_smu13_send(adev, PPSMC_MSG_SetSoftMinByFreq, (0u << 16) | gfxclk, &result, &resp, 1000000);
            IOLog("RedNavi: SMU gfxclk %u MHz: soft max rc %d, soft min rc %d, response 0x%x\n", gfxclk, rc1, rc2, resp);
            rnPublishOne(out, "gfxclk_request_mhz", gfxclk);
            rnPublishOne(out, "gfxclk_soft_max_rc", static_cast<uint64_t>(static_cast<uint32_t>(rc1)));
            rnPublishOne(out, "gfxclk_soft_min_rc", static_cast<uint64_t>(static_cast<uint32_t>(rc2)));
        }
        // Opt-in (rednavi_uclk=<MHz>): pin the memory clock (PPCLK_UCLK 2) the same way. The value is a level of the card's own DPM table (96 to 1218 MHz on the 7800 XT).
        // When a display is active (rednavi_fb=1) and no explicit rednavi_uclk is given, raise the UCLK soft minimum to the card's top UCLK DPM level so UCLK P-state switches do not
        // starve DCHUBBUB (static watermarks in dcn_replay.h). From then on the level follows the display mode (uclkApply); rednavi_uclk_lock=1 keeps it at the top, 0 never raises it.
        uint32_t uclk = 0;
        if (!bootArg("rednavi_uclk", &uclk, sizeof(uclk))) { OSNumber *n = OSDynamicCast(OSNumber, getProperty("rednavi_uclk")); if (n) uclk = n->unsigned32BitValue(); }
        if (uclk >= 96 && uclk <= 1300) {
            uint32_t result = 0, resp = 0;
            int rc1 = rn_smu13_send(adev, PPSMC_MSG_SetSoftMaxByFreq, (2u << 16) | uclk, &result, &resp, 1000000);
            int rc2 = rn_smu13_send(adev, PPSMC_MSG_SetSoftMinByFreq, (2u << 16) | uclk, &result, &resp, 1000000);
            IOLog("RedNavi: SMU uclk %u MHz: soft max rc %d, soft min rc %d, response 0x%x\n", uclk, rc1, rc2, resp);
            uclkPinMhz = uclk;
            rnPublishOne(out, "uclk_request_mhz", uclk);
            rnPublishOne(out, "uclk_soft_max_rc", static_cast<uint64_t>(static_cast<uint32_t>(rc1)));
            rnPublishOne(out, "uclk_soft_min_rc", static_cast<uint64_t>(static_cast<uint32_t>(rc2)));
        } else {
            uint32_t fbOn = 0, uclkLock = 2;
            bootArg("rednavi_fb", &fbOn, sizeof(fbOn));
            bootArg("rednavi_uclk_lock", &uclkLock, sizeof(uclkLock));
            if ((fbOn == 1 || inheritPipe || fbReady) && uclkLock != 0) {
                uint32_t cnt = 0, resp = 0;
                int crc = rn_smu13_send(adev, PPSMC_MSG_GetDpmFreqByIndex, (2u << 16) | 0xff, &cnt, &resp, 1000000);
                uint32_t n = cnt & 0x7fffffffu;
                if (crc == 0 && n > 0 && n <= 16) {
                    uint32_t mhz = 0;
                    int frc = rn_smu13_send(adev, PPSMC_MSG_GetDpmFreqByIndex, (2u << 16) | (n - 1), &mhz, &resp, 1000000);
                    mhz &= 0x7fffffffu;
                    if (frc == 0 && mhz >= 96 && mhz <= 1500) {
                        uint32_t result = 0;
                        int mrc = rn_smu13_send(adev, PPSMC_MSG_SetSoftMinByFreq, (2u << 16) | mhz, &result, &resp, 1000000);
                        IOLog("RedNavi: SMU uclk floor %u MHz (DPM %u/%u): soft min rc %d, response 0x%x\n", mhz, n - 1, n, mrc, resp);
                        if (mrc == 0) {
                            uclkTopMhz = mhz; uclkLocked = true;
                            uint32_t low = 0;
                            if (uclkLock != 1 && rn_smu13_send(adev, PPSMC_MSG_GetDpmFreqByIndex, 2u << 16, &low, &resp, 1000000) == 0) {
                                uclkLowMhz = low & 0x7fffffffu;
                                uclkAuto = uclkLowMhz >= 50 && uclkLowMhz < uclkTopMhz;
                            }
                        }
                        rnPublishOne(out, "uclk_floor_mhz", mhz);
                        rnPublishOne(out, "uclk_floor_rc", static_cast<uint64_t>(static_cast<uint32_t>(mrc)));
                    }
                }
            }
        }
        // Opt-in (rednavi_smu_setup=1): the rest of what Linux's smu_smc_hw_setup/smu_hw_init/smu_late_init send after the features
        // are on and that we did not: the combo pptable transfer, the DPM tables (level count and frequency of every clock), the power
        // source. With SCPM the allowed mask is rejected by the firmware, as above, so Linux does not send it either.
        uint32_t setup = 0;
        if (bootArg("rednavi_smu_setup", &setup, sizeof(setup)) && setup == 1) {
            struct { const char *name; uint32_t msg; uint32_t arg; } tail[] = {
                {"combo_pptable", PPSMC_MSG_TransferTableSmu2Dram, 1},   // TABLE_COMBO_PPTABLE, argument 0 in the upper half
            };
            for (auto &st : tail) {
                uint32_t result = 0, resp = 0;
                int rc = rn_smu13_send(adev, st.msg, st.arg, &result, &resp, 3000000);
                char key[40];
                snprintf(key, sizeof(key), "setup_%s_rc", st.name); rnPublishOne(out, key, static_cast<uint64_t>(static_cast<uint32_t>(rc)));
                snprintf(key, sizeof(key), "setup_%s_arg", st.name); rnPublishOne(out, key, result);
                if (rc == -ETIMEDOUT) break;
            }
            // PPCLK_e: GFX 0, SOC 1, UCLK 2, FCLK 3, DCLK_0 4, VCLK_0 5, DCFCLK 11. GetDpmFreqByIndex with level 0xff is the level count.
            static const struct { const char *name; uint32_t id; } clks[] = {
                {"soc", 1}, {"gfx", 0}, {"uclk", 2}, {"fclk", 3}, {"vclk", 5}, {"dclk", 4}, {"dcef", 11},
            };
            bool dead = false;
            for (const auto &c : clks) {
                if (dead) break;
                uint32_t count = 0, resp = 0;
                int rc = rn_smu13_send(adev, PPSMC_MSG_GetDpmFreqByIndex, (c.id << 16) | 0xff, &count, &resp, 1000000);
                char key[40];
                snprintf(key, sizeof(key), "setup_%s_count_rc", c.name); rnPublishOne(out, key, static_cast<uint64_t>(static_cast<uint32_t>(rc)));
                snprintf(key, sizeof(key), "setup_%s_count", c.name); rnPublishOne(out, key, count);
                if (rc == -ETIMEDOUT) { dead = true; break; }
                if (rc || (count & 0x7fffffff) > 16) continue;
                for (uint32_t lvl = 0; lvl < (count & 0x7fffffff); lvl++) {
                    uint32_t mhz = 0;
                    rc = rn_smu13_send(adev, PPSMC_MSG_GetDpmFreqByIndex, (c.id << 16) | lvl, &mhz, &resp, 1000000);
                    snprintf(key, sizeof(key), "setup_%s_%u", c.name, lvl); rnPublishOne(out, key, rc ? 0xdead0000u | (rc & 0xffff) : (mhz & 0x7fffffff));
                    if (rc == -ETIMEDOUT) { dead = true; break; }
                }
            }
            if (!dead) {
                uint32_t result = 0, resp = 0;
                int rc = rn_smu13_send(adev, PPSMC_MSG_NotifyPowerSource, 0, &result, &resp, 1000000);   // POWER_SOURCE_AC
                rnPublishOne(out, "setup_power_source_rc", static_cast<uint64_t>(static_cast<uint32_t>(rc)));
            }
            rnPublishOne(out, "setup_sdma_version", rd(sdmaVersion));
        }
        // When does the block go dark again? Only SDMA0_VERSION and the mailbox response are read, so nothing else can disturb it.
        const uint32_t waits[] = {0, 100, 400};   // the block was still alive 7 s later; the SMU stops answering some seconds after that
        for (uint32_t w : waits) {
            IOSleep(w);
            char key[40];
            snprintf(key, sizeof(key), "tick_%u_sdma_version", w); rnPublishOne(out, key, rd(sdmaVersion));
            snprintf(key, sizeof(key), "tick_%u_c2pmsg_90", w); rnPublishOne(out, key, RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90));
        }
        gcStatus(out, "after_enable_", 2000);
    }
    setProperty(property, out);
    out->release();
}

// Opt-in (rednavi_hdmi_survey=1), read only: the display pipe as the firmware of the machine (GOP) left it, for a monitor on HDMI. Published as "hdmi-survey".
// Reading a clock-gated DCN block hangs the machine, so a block is read only after its clock register says it runs: the DIG registers of a back end whose SYMCLK is
// enabled (and of the front end it names), the OTG and HUBP of a pipe whose OTG clock is on. DC_I2C_DATA is never read. Offsets are those of dcn_3_2_0_offset.h.
void RedNaviProbe::hdmiSurvey() {
    uint32_t b1 = 0, b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2)) { IOLog("RedNavi: HDMI survey: no DMU base\n"); return; }
    OSDictionary *out = OSDictionary::withCapacity(64);
    if (!out) return;
    const auto get = [&](const char *name, int index, uint32_t base, uint32_t reg) -> uint32_t {
        const uint32_t v = rd((base + reg) * 4);
        char key[48];
        if (index < 0) snprintf(key, sizeof(key), "%s", name);
        else snprintf(key, sizeof(key), "%s_%d", name, index);
        if (OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(v), 32)) { out->setObject(key, n); n->release(); }
        return v;
    };
    for (uint32_t be = 0; be < 5; be++) {
        const uint32_t sym = get("SYMCLK_CLOCK_ENABLE", static_cast<int>(be), b1, 0xa0 + be);
        if (sym == 0xffffffffu || !(sym & 1u)) continue;
        get("DIG_BE_CNTL", static_cast<int>(be), b2, 0x20b1 + be * 0x100);
        get("DIG_BE_EN_CNTL", static_cast<int>(be), b2, 0x20b2 + be * 0x100);
        const uint32_t fe = (sym >> 8) & 7u;                    // front end that drives this back end
        if (fe >= 5) continue;
        get("DIG_FE_CNTL", static_cast<int>(fe), b2, 0x208b + fe * 0x100);
        get("DIG_FIFO_CTRL0", static_cast<int>(fe), b2, 0x2091 + fe * 0x100);
        get("DIG_HDMI_CONTROL", static_cast<int>(fe), b2, 0x2094 + fe * 0x100);
    }
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t clk = get("OTG_CLOCK_CONTROL", static_cast<int>(i), b2, 0x1b85 + i * 0x80);
        if (clk == 0xffffffffu || !(clk & 0x100u)) continue;
        const uint32_t ctl = get("OTG_CONTROL", static_cast<int>(i), b2, 0x1b41 + i * 0x80);
        if (ctl == 0xffffffffu || !(ctl & 1u)) continue;
        get("OTG_H_TOTAL", static_cast<int>(i), b2, 0x1b2a + i * 0x80);
        get("OTG_H_BLANK_START_END", static_cast<int>(i), b2, 0x1b2b + i * 0x80);
        get("OTG_V_TOTAL", static_cast<int>(i), b2, 0x1b2f + i * 0x80);
        get("OTG_V_BLANK_START_END", static_cast<int>(i), b2, 0x1b36 + i * 0x80);
        get("HUBP_CNTL", static_cast<int>(i), b2, 0x05f3 + i * 0xdc);
        get("HUBP_SURFACE_CONFIG", static_cast<int>(i), b2, 0x05e5 + i * 0xdc);
        get("HUBP_TILING_CONFIG", static_cast<int>(i), b2, 0x05e7 + i * 0xdc);
        get("HUBP_VIEWPORT_DIMENSION", static_cast<int>(i), b2, 0x05ea + i * 0xdc);
        get("HUBP_SURFACE_PITCH", static_cast<int>(i), b2, 0x0607 + i * 0xdc);
        get("HUBP_SURFACE_ADDRESS", static_cast<int>(i), b2, 0x060a + i * 0xdc);
        get("HUBP_SURFACE_ADDRESS_HIGH", static_cast<int>(i), b2, 0x060b + i * 0xdc);
    }
    get("DMCUB_REGION4_OFFSET", -1, b2, 0x0196);
    get("DMCUB_REGION4_TOP_ADDRESS", -1, b2, 0x01a1);
    get("DMCUB_INBOX1_BASE_ADDRESS", -1, b2, 0x01d4);
    get("DMCUB_INBOX1_SIZE", -1, b2, 0x01d5);
    get("DMCUB_INBOX1_WPTR", -1, b2, 0x01d6);
    get("DMCUB_INBOX1_RPTR", -1, b2, 0x01d7);
    get("DMCUB_SCRATCH0", -1, b2, 0x01e3);
    get("DMCUB_CNTL", -1, b2, 0x01f6);
    get("DC_I2C_ARBITRATION", -1, b2, 0x1e99);
    get("DC_I2C_SW_STATUS", -1, b2, 0x1e9b);
    for (uint32_t i = 0; i < 5; i++) get("DC_I2C_DDC_SPEED", static_cast<int>(i), b2, 0x1ea2 + i * 2);
    setProperty("hdmi-survey", out);
    out->release();
}

// One EDID block (up to 128 bytes) read through the I2C engine of the display on DDC line `line`; `segment` selects the 256-byte E-DDC segment.
// Ported from darrenintr's Navi 33 driver (RedNaviProbe::i2cReadBlock, github.com/darrenintr/RedNavi_navi33 commit bb66e41), the sequence of Linux dce_i2c_hw.c.
// DC_I2C_DATA is touched only while software owns the engine and its memory is powered: reading it otherwise took an RX 7600 off the bus.
// Offsets and fields of dcn_3_2_0_offset.h / sh_mask.h (the same ones as DCN 3.2.1).
bool RedNaviProbe::i2cReadBlock(uint32_t line, uint8_t segment, uint8_t offset, uint8_t *buf, uint32_t len) {
    constexpr uint32_t kControl = 0x1e98, kArbitration = 0x1e99, kSwStatus = 0x1e9b, kDdcSpeed = 0x1ea2, kDdcSetup = 0x1ea3, kTransaction = 0x1eae, kData = 0x1eb2;
    constexpr uint32_t kMemPwrStatus = 0x1edd, kMemPwrCtrl = 0x1ede;
    constexpr uint32_t kGo = 1u << 0, kSoftReset = 1u << 1, kSendReset = 1u << 2, kSwStatusReset = 1u << 3, kDdcSelect = 7u << 8, kTransactionCount = 3u << 20;
    constexpr uint32_t kSwPriority = 3u << 0, kRwStatus = 3u << 2, kRwDmcuOnly = 2u << 2, kNoQueuedSwGo = 1u << 4, kAbort = (1u << 8) | (1u << 12);
    constexpr uint32_t kSwUseReq = 1u << 20, kSwDoneUsing = 1u << 21, kDmcuUseReq = 1u << 24;
    constexpr uint32_t kStatus = 3u << 0, kUsedBySw = 1u, kDone = 1u << 2, kFail = 0x1f0u;
    constexpr uint32_t kSetupEnable = 1u << 6, kSetupDriveAndDelay = 0x00ffff83u, kSetupTimeLimit = 0xff000000u;
    constexpr uint32_t kForceSleep = 1u << 0, kSleepDisable = 1u << 1, kAsleep = 1u << 0;
    if (line >= 5 || !buf || len == 0 || len > 128) return false;
    uint32_t b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return false;
    bool dead = false;
    auto R = [&](uint32_t d) -> uint32_t {
        const uint32_t v = rd((b2 + d) * 4);
        if (v == 0xffffffffu) dead = true;
        return v;
    };
    auto W = [&](uint32_t d, uint32_t v) { if (!dead) wr((b2 + d) * 4, v); };
    // Refuse while the engine is busy or owned by the DMCU.
    const uint32_t arb = R(kArbitration), st = R(kSwStatus);
    if (dead || (st & kStatus) != 0 || (arb & kDmcuUseReq) || (arb & kRwStatus) == kRwDmcuOnly) return false;
    // Save what is changed, and wake the memory of the block if it sleeps.
    const uint32_t speed0 = R(kDdcSpeed + line * 2), setup0 = R(kDdcSetup + line * 2), ctl0 = R(kControl), pwr0 = R(kMemPwrCtrl), pwrSt0 = R(kMemPwrStatus);
    if (dead) return false;
    const bool speedChanged = (speed0 >> 16) == 0u;
    bool pwrChanged = false;
    if ((pwr0 & kForceSleep) || (pwrSt0 & kAsleep)) {
        W(kMemPwrCtrl, (pwr0 & ~kForceSleep) | kSleepDisable);
        pwrChanged = true;
        bool powered = false;
        for (int i = 0; i < 5 && !powered; i++) { powered = !(R(kMemPwrStatus) & kAsleep); if (!powered) IOSleep(1); }
        if (dead) return false;
        if (!powered) { W(kMemPwrCtrl, pwr0); return false; }
    }
    // Own the engine for software (written twice, as setup_engine does) and check that the DMCU did not take it.
    const uint32_t acquire = (arb & ~(kSwDoneUsing | kAbort)) | kSwUseReq;
    W(kArbitration, acquire);
    W(kArbitration, acquire);
    const uint32_t owner = R(kArbitration);
    if (dead || (owner & kRwStatus) == kRwDmcuOnly) { if (pwrChanged) W(kMemPwrCtrl, pwr0); return false; }
    W(kControl, (ctl0 & ~(kGo | kSoftReset | kSendReset | kTransactionCount | kDdcSelect)) | kSwStatusReset | (line << 8));
    if (speedChanged) W(kDdcSpeed + line * 2, 0x03e80002u);          // about 100 kHz, for a line the firmware never set up
    W(kDdcSetup + line * 2, (setup0 & ~kSetupDriveAndDelay) | kSetupEnable | ((setup0 & kSetupTimeLimit) ? 0u : (0x30u << 24)));
    W(kArbitration, R(kArbitration) & ~(kNoQueuedSwGo | kSwPriority | kSwDoneUsing | kAbort));
    if (dead) return false;
    // The transactions: the segment select when there is one, the offset, the read.
    uint32_t n = 0, written = 0;
    const auto transaction = [](bool read, bool stop, uint32_t count) -> uint32_t {
        return (read ? 1u : 0u) | (1u << 8) | (1u << 12) | (stop ? (1u << 13) : 0u) | (count << 16);
    };
    auto data = [&](uint8_t byte) {
        W(kData, (written == 0 ? (1u << 31) : 0u) | (static_cast<uint32_t>(byte) << 8));
        written++;
    };
    if (segment != 0) { W(kTransaction + n++, transaction(false, false, 1)); data(0x60); data(segment); }
    W(kTransaction + n++, transaction(false, false, 1));
    data(0xA0);
    data(offset);
    W(kTransaction + n++, transaction(true, true, len));
    data(0xA1);
    W(kControl, (R(kControl) & ~(kGo | kSoftReset | kSendReset | kSwStatusReset | kTransactionCount)) | ((n - 1) << 20));
    W(kControl, R(kControl) | kGo);
    // Sleep before every poll: a 0 read right after GO is the engine not started yet.
    uint32_t end = 0;
    for (int i = 0; i < 300 && !dead; i++) {
        IOSleep(1);
        end = R(kSwStatus);
        if ((end & kStatus) != kUsedBySw && (end & (kDone | kFail))) break;
    }
    if (dead) return false;
    const bool ok = (end & kDone) && !(end & kFail);
    if (ok) {
        W(kData, (1u << 31) | (written << 16) | 1u);                  // index of the reply, read direction
        for (uint32_t i = 0; i < len; i++) {
            const uint32_t v = R(kData);
            if (v == 0xffffffffu) return false;                       // the device went away mid-read
            buf[i] = static_cast<uint8_t>((v >> 8) & 0xffu);
        }
    }
    // Release the engine and put every saved register back, whatever the outcome.
    const uint32_t last = R(kSwStatus);
    W(kControl, (R(kControl) & ~kGo) | kSwStatusReset | (((last & kStatus) == kUsedBySw) ? kSoftReset : 0u));
    W(kControl, ctl0 & ~kGo);
    W(kDdcSetup + line * 2, setup0);
    if (speedChanged) W(kDdcSpeed + line * 2, speed0);
    W(kArbitration, (R(kArbitration) & ~(kSwUseReq | kAbort)) | kSwDoneUsing);
    if (pwrChanged) W(kMemPwrCtrl, pwr0);
    return ok && !dead;
}

static bool edidBaseValid(const uint8_t *block) {
    static const uint8_t kHeader[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++) sum = static_cast<uint8_t>(sum + block[i]);
    return sum == 0 && memcmp(block, kHeader, sizeof(kHeader)) == 0;
}

// The EDID over DDC: the base block (checked: header and checksum) and the extension blocks that fit in maxLen.
bool RedNaviProbe::readEdidI2c(uint32_t line, uint8_t *out, uint32_t maxLen, uint32_t *outLen) {
    if (maxLen < 128 || (!i2cReadBlock(line, 0, 0, out, 128) && !i2cReadBlock(line, 0, 0, out, 128))) return false;
    if (!edidBaseValid(out)) return false;
    uint32_t got = 128;
    for (uint32_t b = 1; b <= out[126] && got + 128 <= maxLen; b++) {
        const uint8_t segment = static_cast<uint8_t>(b / 2), offset = static_cast<uint8_t>((b % 2) * 128);
        if (!i2cReadBlock(line, segment, offset, out + got, 128) && !i2cReadBlock(line, segment, offset, out + got, 128)) break;
        got += 128;
    }
    *outLen = got;
    return true;
}

// The inbox1 ring of the DMCUB the firmware of the machine runs (VRAM offset and write pointer): the DMCUB is enabled with
// its mailbox ready, and inbox1 is an idle ring of our size in region 4, in VRAM. `step` is 2 or 3 on failure.
bool RedNaviProbe::dmubFirmwareRing(uint32_t b2, uint64_t *ring, uint32_t *wptr, uint32_t *step) {
    const auto R = [&](uint32_t d) { return rd((b2 + d) * 4); };
    *step = 2;
    const uint32_t base = R(0x1d4), size = R(0x1d5), wp = R(0x1d6), rp = R(0x1d7), top = R(0x1a1);
    if (!(R(0x1f6) & (1u << 16)) || !(R(0x1e3) & 2u) || size != kRNDmubRbSize || wp != rp || wp >= size || (wp & 63)) return false;
    *step = 3;
    if (base < 0x80000000u || base >= 0xa0000000u || !(top & 0x80000000u) || base - 0x80000000u + size - 1 > (top & 0x1fffffffu)) return false;
    const uint64_t mc = (static_cast<uint64_t>(R(0x197)) << 32 | R(0x196)) + (base - 0x80000000u);
    if (mc < kRNVramMcBase || mc - kRNVramMcBase + size > static_cast<uint64_t>(vramMbytes) << 20) return false;
    *ring = mc - kRNVramMcBase;
    *wptr = wp;
    return true;
}

// Read only: the commands the firmware of the machine (GOP) sent its DMCUB to light the display of this boot, as they are
// still in the ring before the driver adds its own. Published as "dmub-boot-ring" (64 bytes each, oldest first).
void RedNaviProbe::dmubDumpBootRing() {
    uint32_t b2 = 0, wp = 0, step = 0;
    uint64_t ring = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2) || !dmubFirmwareRing(b2, &ring, &wp, &step)) return;
    static uint32_t words[1024];
    const uint32_t n = wp < sizeof(words) ? wp / 4 : sizeof(words) / 4;
    for (uint32_t i = 0; i < n; i++) words[i] = vramRead(ring + i * 4);
    if (n) setProperty("dmub-boot-ring", words, n * 4);
}

// Read only: the pipe the firmware of the machine lit in this boot, on whatever connector, so that boots with the cable on
// HDMI and on DisplayPort can be compared. Only blocks whose clock says they run are read: the back ends with their symbol
// clock on, and, if OTG0 runs, the registers a DisplayPort switch writes (groups 1 to 4 of the replay table), plane 0 and
// the display clocks. Published as "boot-pipe" (base:dword=value).
void RedNaviProbe::publishBootPipe() {
    uint32_t base[4] = {};
    for (uint32_t i = 0; i < 4; i++) if (!ipBase(kRNHwIdDmu, &base[i], i)) return;
    if (!board || !board->replay) return;
    static char text[3000];
    size_t at = 0;
    const auto add = [&](uint32_t bank, uint32_t d) -> uint32_t {
        const uint32_t v = rd((base[bank] + d) * 4);
        if (at < sizeof(text) - 20) at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "%u:%x=%x ", bank, d, v));
        return v;
    };
    for (uint32_t be = 0; be < 5; be++) {
        const uint32_t sym = add(1, 0xa0 + be);
        if (sym == 0xffffffffu || !(sym & 1u)) continue;
        static const uint16_t kDig[] = {0x20b1, 0x20b2, 0x2108, 0x2109, 0x210b, 0x210c, 0x2110, 0x2111, 0x2112, 0x2113};   // DIG0/DP0
        for (uint16_t d : kDig) add(2, d + be * 0x100);
        // The stream encoder of an HDMI back end (the lowest one selected in DIG_BE_CNTL bits 8:14).
        const uint32_t beCntl = rd((base[2] + 0x20b1 + be * 0x100) * 4), feMask = (beCntl >> 8) & 0x1f;
        if (((beCntl >> 16) & 7u) == 3u && feMask)
            for (uint16_t d : rn_hdmi::kStreamEncoderRegs) add(2, d + static_cast<uint32_t>(__builtin_ctz(feMask)) * 0x100);
    }
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t clk = add(2, 0x1b85 + i * 0x80);                       // OTGi_OTG_CLOCK_CONTROL
        if (clk != 0xffffffffu && (clk & 0x100u)) add(2, 0x1b41 + i * 0x80);  // OTG_CONTROL
    }
    const uint32_t clk0 = rd((base[2] + 0x1b85) * 4);
    if (clk0 != 0xffffffffu && (clk0 & 0x100u) && (rd((base[2] + 0x1b41) * 4) & 1u)) {
        for (uint32_t i = 0; i < board->replay_count; i++) {
            const RNReplayReg &e = board->replay[i];
            if (e.group >= 1 && e.group <= 4 && !(e.baseIdx == 2 && e.dword >= 0x2000 && e.dword < 0x2600)) add(e.baseIdx, e.dword);
        }
        static const uint16_t kPipe[] = {0x1b2a, 0x1b2b, 0x1b2f, 0x1b36, 0x05e5, 0x05e7, 0x05ea, 0x0607, 0x060a, 0x060b, 0x1aca};
        for (uint16_t d : kPipe) add(2, d);
    }
    setProperty("boot-pipe", text);
}

// Take over the HDMI pipe the firmware of the machine (GOP) lit: OTG0, HUBP0, a TMDS back end. Nothing of the output is reprogrammed; the mode is the one that is on the
// screen, found among the EDID modes by its totals and its frame rate, and the plane is pointed at the scanout surface the rest of the driver draws into (surface 0).
// The firmware's DMCUB stays loaded unless rednavi_dmub_load=1; the DisplayPort boot stages are not run. Published as "hdmi-inherit".
// What a mode change needs, read from the pipe and the DMCUB while they are still as the firmware left them: the
// link (DIG back end `be`), the mailbox of the running firmware and the baseline of pipe 0. Boot-arg
// rednavi_hdmi_modes=0 keeps the one mode. Method from darrenintr's Navi 33 port.
static const uint32_t kHdmiFailRoundsMax = 3;

bool RedNaviProbe::hdmiPrepare(const rn_hdmi::Link &link) {
    uint32_t arg = 1, b2 = 0;
    if (bootArg("rednavi_hdmi_modes", &arg, sizeof(arg)) && !arg) return false;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return false;
    const auto R = [&](uint32_t d) { return rd((b2 + d) * 4); };
    uint32_t step = 1;
    uint64_t mailbox = 0;
    const auto finish = [&](bool ok) {
        const char *const n[] = {"ok", "step", "phy", "stream_encoder", "hpd", "mailbox_low", "mailbox_high", "wptr"};
        const uint32_t v[] = {ok, step, hdmiLink.phy, hdmiLink.fe, hdmiLink.hpd, static_cast<uint32_t>(mailbox),
                              static_cast<uint32_t>(mailbox >> 32), R(0x1d6)};
        rnPublish(this, "hdmi-modeset", n, v, 8);
        return ok;
    };
    hdmiLink = link;
    // The firmware is enabled with its mailbox ready, and inbox1 is an idle ring of our size in region 4, in VRAM.
    uint32_t wp = 0;
    if (!dmubFirmwareRing(b2, &mailbox, &wp, &step)) return finish(false);
    // The slot before the write pointer holds a command the firmware of the machine sent (type DMUB_CMD__VBIOS).
    step = 4;
    if ((vramRead(mailbox + (wp + kRNDmubRbSize - 64) % kRNDmubRbSize) & 0xff) != 128) return finish(false);
    dmubUp = true;
    dmubDmu = b2;
    dmubMailbox = mailbox;
    hdmiBase = {selMode, R(0x1b2d), R(0x1b38), R(0x1b86), R(0x1b87), R(0x1b88), R(0x052e),
                R(0x0607), R(0x0643), R(0x0644), R(0x0645), R(0x0646), R(0x064a), R(0x064c), R(0x0652), R(0x0656),
                R(0x0629), R(0x062a), R(0x062b), R(0x062c), R(0x065a), R(0x0659), R(0x065c), R(0x0d15)};
    step = 5;
    return finish(true);
}

// A step of the display that did not end as it should: counted, and the last one named, in "display-waits-missed" and "display-waits-last".
void RedNaviProbe::missed(const char *what, uint32_t value) {
    char t[96];
    snprintf(t, sizeof(t), "%s: %08x%s", what, value, rn::gone(value) && rn::gone(rd(kRNRccConfigMemsize)) ? " (the card is gone)" : "");
    setProperty("display-waits-last", t);
    setProperty("display-waits-missed", static_cast<uint64_t>(++waitsMissed), 32);
    static char list[2048];                                                 // too large for the stack; the caller holds modeLock, or is alone in start() or stop()
    waitMisses.add(what, rnUptimeMs(), value);
    waitMisses.text(list, sizeof(list));
    setProperty("display-waits-list", list);
    IOLog("RedNavi: display: %s\n", t);
}

// A moment of the screens for "display-timeline": milliseconds since the start of the Mac, what, and a value in hex. modeLock held.
void RedNaviProbe::mark(const char *what, uint32_t value) {
    static char text[3584];                                                 // too large for the stack
    timeline.add(what, rnUptimeMs(), value);
    timeline.text(text, sizeof(text));
    setProperty("display-timeline", text);
}

// Every wait of the display paths. A miss is always recorded, whatever the caller does with the answer: until 2026-12-26 several were dropped,
// so nobody knows whether they ever ran out on a picture that worked, and stopping there now could cost that picture.
bool RedNaviProbe::settle(const char *what, uint32_t off, uint32_t mask, uint32_t want, uint32_t ms) {
    const auto r = rn::waitBits<rn::SleepClock>(ms, [&] { return rd(off); }, mask, want);
    setProperty("display-waits", static_cast<uint64_t>(++waitsDone), 32);
    if (!r) missed(what, rd(off));
    return static_cast<bool>(r);
}

// The inbox must be idle first. A command dmubSend gave up on stays queued (the write pointer is past it, and the firmware may still read the
// slot, so it is not taken back): a firmware that is only slow consumes it later. The wait is no shorter than dmubSend's, so one slow command
// does not make every later one fail, as it did with a 50 ms wait.
bool RedNaviProbe::hdmiCmd(const uint8_t *cmd) {
    const uint32_t wp = (dmubDmu + 0x1d6) * 4, rp = (dmubDmu + 0x1d7) * 4;
    const auto idle = rn::waitUntil<rn::SleepClock>(2000, [&] { return rd(rp); }, [&](uint32_t v) { return v == rd(wp); });
    uint32_t reply[16];
    return idle && dmubSend(cmd, 64, reply);
}

// DENTIST_DISPCLK_CNTL: raised when the mode needs more.
void RedNaviProbe::dispclkRaise(const rn_mode &m) {
    uint32_t b1 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1)) return;
    const uint32_t dentist = rd((b1 + 0x64) * 4);
    int changed = 0;
    const uint32_t raised = rn_dispclk_register(dentist, &m, &changed);
    if (!changed) return;
    wr((b1 + 0x64) * 4, raised);
    IOSleep(5);
    for (int i = 0; i < 50 && (rd((b1 + 0x64) * 4) & 0x00180000u) != 0x00180000u; i++) IOSleep(1);     // DISPCLK and DPPCLK _CHG_DONE
}

// Timing generator and plane of pipe 0 for the mode of r, the plane at surface 0. The timing generator must be off.
void RedNaviProbe::pipeTiming(const rn_hdmi::PipeRegs &r) {
    uint32_t b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return;
    const auto R = [&](uint32_t d) { return rd((b2 + d) * 4); };
    const auto W = [&](uint32_t d, uint32_t v) { wr((b2 + d) * 4, v); };
    const uint32_t regsOtg[][2] = {{0x1b2a, r.hTotal}, {0x1b2b, r.hBlank}, {0x1b2c, r.hSync}, {0x1b2d, r.hSyncCntl},
        {0x1b2f, r.vTotal}, {0x1b36, r.vBlank}, {0x1b37, r.vSync}, {0x1b38, r.vSyncCntl},
        {0x1b86, r.vStartup}, {0x1b87, r.vUpdate}, {0x1b88, r.vReady}};
    for (const auto &x : regsOtg) W(x[0], x[1]);
    const uint32_t regsHub[][2] = {{0x0643, r.blankOff0}, {0x0644, r.blankOff1}, {0x0645, r.dstDim}, {0x0646, r.dstAfterScaler},
        {0x064a, r.vblank1}, {0x064c, r.vblank3}, {0x0652, r.nom1}, {0x0656, r.nom5}, {0x0629, r.ttuQosWm}, {0x062a, r.globalTtuCntl},
        {0x062b, r.ttuCntl0}, {0x062c, r.ttuCntl1}, {0x0659, r.perLineDelPre}, {0x065a, r.perLineDel}, {0x065c, r.refToPix},
        {0x05ea, r.viewport}, {0x05ee, r.viewport}, {0x0607, r.pitch}, {0x0d12, r.viewport}, {0x0d13, r.viewport}, {0x0d15, r.lbCtrl}};
    for (const auto &x : regsHub) W(x[0], x[1]);
    W(0x04fc, rn_hdmi::dramStateCntl(R(0x04fc), r.globalTtuCntl, R(0x0503), uclkLocked));
    const uint64_t mc = kRNVramMcBase + kRNScanoutVramOff;   // applyMode made surface 0 the front one
    W(0x061b, R(0x061b) & ~(1u << 1));
    W(0x060b, static_cast<uint32_t>(mc >> 32));
    W(0x060a, static_cast<uint32_t>(mc));
    W(0x1aca, (R(0x1aca) & 0x300u) | (1u << 12));       // OPTC underflow clear
}

// Program pipe 0 and the link for the mode m, under modeLock. Order of Linux dcn32 as run in darrenintr's port: plane
// blank, timing generator off (it is clocked by the PHY, so before the transmitter), transmitter off, pixel clock,
// timing, plane delivery, timing generator on, stream encoder FIFO, transmitter on, unblank. A step that fails skips
// the programming left but not the re-enabling. With moveTo the link goes to the other connector, in the order of a
// register and DMUB command trace of Linux moving a cable on this card (tools/linux_hotplug_trace.sh). On hardware the
// new link then still reported DIG_FIFO_ERROR and gave no signal until a second, plain call. Result in
// "hdmi-modeset-last".
bool RedNaviProbe::hdmiProgram(const rn_mode &m, const rn_hdmi::Link *moveTo) {
    uint32_t b1 = 0, b2 = 0;
    if (!hdmiModeset || !ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2)) return false;
    if (!hdmiKeep) dualStop();                              // the second head was admitted beside the mode that ends here
    const auto R = [&](uint32_t d) { return rd((b2 + d) * 4); };
    const auto W = [&](uint32_t d, uint32_t v) { wr((b2 + d) * 4, v); };
    const auto waitFor = [&](const char *what, uint32_t d, uint32_t mask, uint32_t want, unsigned ms) { return settle(what, (b2 + d) * 4, mask, want, ms); };
    liveSwitch = true;                                      // no page flips while the pipe is down
    {   // Before the first register is written: a hang inside this function leaves who asked for which mode, not the previous mode set's record.
        char t[96];
        snprintf(t, sizeof(t), "%s %ux%u@%u%s: started (last step in rednavi-trace)", hdmiCaller, m.hactive, m.vactive, m.refresh_hz, moveTo ? " move" : "");
        traceKey("rednavi-trace-modeset", t);
    }
    applyMode(m);
    // The steps of a move are spaced out a little: the move has run with long pauses between them, never back to back.
    const auto step = [&](const char *name) {
        trace(name);
        if (moveTo) IOSleep(20);
    };
    uint32_t stream[sizeof(rn_hdmi::kStreamEncoderRegs) / sizeof(rn_hdmi::kStreamEncoderRegs[0])] = {};
    if (moveTo && hdmiFresh) {
        static_assert(sizeof(stream) == sizeof(rn_hdmi::kStreamEncoderValues), "one value per stream encoder register");
        memcpy(stream, rn_hdmi::kStreamEncoderValues, sizeof(stream));
    } else if (moveTo) {
        step("hdmi: read stream encoder");
        for (size_t i = 0; i < sizeof(stream) / sizeof(stream[0]); i++) stream[i] = R(rn_hdmi::kStreamEncoderRegs[i] + hdmiLink.fe * 0x100);
        if (!rn_hdmi::fromFirstPipe(stream[0])) memcpy(stream, rn_hdmi::kStreamEncoderValues, sizeof(stream));     // it was the second screen's: nothing to copy
    }
    const rn_hdmi::PipeRegs r = rn_hdmi::computeRegs(hdmiBase, m);
    static uint8_t cmd[64];
    uint32_t failed = 0;
    const auto failAt = [&](uint32_t step) { if (!failed) failed = step; };
    step("hdmi: blank");
    const uint32_t hubp = R(0x05f3) & 0x0b00f7f1u & ~((1u << 0) | (1u << 12));
    W(0x05f3, hubp | 1u);                                   // DCHUBP_CNTL: blank
    waitFor("hdmi blank", 0x05f3, (1u << 1) | (1u << 3), (1u << 1) | (1u << 3), 100);   // no request outstanding, in blank (not fatal)
    step("hdmi: timing generator off");
    const uint32_t otg = R(0x1b41) & 0x00007300u, vtg = R(0x052e);
    W(0x1b41, otg | (3u << 8));
    W(0x052e, vtg & ~rn_hdmi::kVtgEnable);
    if (!waitFor("hdmi OTG_BUSY", 0x1b85, 1u << 16, 0, 400)) failAt(1);      // OTG_BUSY
    if (!failed && moveTo && !hdmiFresh) {
        // The firmware pairs the stream encoder with the link encoder of the connector, so both change. Take the old pair apart.
        step("hdmi: old encoders off");
        const uint32_t oldBe = 0x20b1 + hdmiLink.phy * 0x100, oldFifo = 0x2091 + hdmiLink.fe * 0x100;
        W(oldFifo, R(oldFifo) & ~1u);                       // DIG_FIFO_ENABLE
        W(oldBe, R(oldBe) & ~((7u << 28) | (0x7fu << 8)));  // no hot plug pin, no stream encoder
    }
    bool linkOff = false;
    if (hdmiFresh) linkOff = !failed;                       // no link yet
    else if (!failed) {
        step("hdmi: link off");
        rn_hdmi::transmitterCmd(cmd, hdmiLink, false, 0);
        linkOff = hdmiCmd(cmd);
        if (!linkOff) failAt(2);
    }
    if (!failed && moveTo) {
        if (!hdmiFresh) {
            step("hdmi: old pixel clock off");
            rn_hdmi::pixelClockOffCmd(cmd, hdmiLink);
            if (!hdmiCmd(cmd)) failAt(9);
        }
        hdmiLink = *moveTo;
    }
    if (!failed) {
        step("hdmi: pixel clock");
        dispclkRaise(m);
        rn_hdmi::setPixelClockCmd(cmd, hdmiLink, m.pclk_khz);
        if (!hdmiCmd(cmd)) failAt(3);
        else if (moveTo) wr((b1 + rn_hdmi::kPllResyncRegs[hdmiLink.phy]) * 4, rn_hdmi::kPllResync);
    }
    if (!failed) {
        step("hdmi: timing");
        pipeTiming(r);
    }
    step("hdmi: timing generator on");
    W(0x052e, (failed ? vtg : r.vtgControl) | rn_hdmi::kVtgEnable);
    W(0x1b41, otg | 1u);
    if (!waitFor("hdmi OTG on", 0x1b41, 1u << 16, 1u << 16, 400)) failAt(4);
    const uint32_t beReg = 0x20b1 + hdmiLink.phy * 0x100, fifoReg = 0x2091 + hdmiLink.fe * 0x100;
    const uint32_t feBit = 1u << (8 + hdmiLink.fe);
    if (!failed && moveTo) {
        // The new pair, only now that its PHY has a pixel clock and the timing generator runs from it.
        step("hdmi: symbol clock");
        const uint32_t symclk = (b1 + 0xa0 + hdmiLink.phy) * 4;
        wr(symclk, rd(symclk) | 1u);
        step("hdmi: link encoder mode and hot plug pin");
        W(beReg, (R(beReg) & ~((7u << 28) | (7u << 16) | (0x7fu << 8))) |
                     (static_cast<uint32_t>(hdmiLink.hpd) << 28) | (3u << 16));
        step("hdmi: stream encoder source");
        W(rn_hdmi::kStreamEncoderRegs[0] + hdmiLink.fe * 0x100, stream[0]);
        step("hdmi: stream encoder setup command");
        rn_hdmi::encoderSetupCmd(cmd, hdmiLink, m.pclk_khz);
        if (!hdmiCmd(cmd)) failAt(10);
        step("hdmi: stream encoder registers");
        for (size_t n = 1; n < sizeof(stream) / sizeof(stream[0]); n++) W(rn_hdmi::kStreamEncoderRegs[n] + hdmiLink.fe * 0x100, stream[n]);
        step("hdmi: connect encoders");
        W(beReg, R(beReg) | feBit);
        hdmiFresh = false;
    }
    const auto resetFifo = [&]() {
        const uint32_t fifo = ((R(fifoReg) & 0x1ffu & ~(0x7cu | 2u)) | (7u << 2));   // read start level 7
        // As Linux: without its symbol clock (DIG_SYMCLK_FE_ON) the FIFO never reports the reset. That is so before the transmitter is on.
        const auto symclk = [&] { return (R(0x208b + hdmiLink.fe * 0x100u) & rn_hdmi::kFeSymclkOn) != 0; };
        W(fifoReg, fifo | 2u);
        if (symclk()) waitFor("hdmi FIFO in reset", fifoReg, 1u << 20, 1u << 20, 20); else IODelay(10);
        W(fifoReg, fifo);
        if (symclk()) waitFor("hdmi FIFO out of reset", fifoReg, 1u << 20, 0, 20); else IODelay(10);
        W(fifoReg, fifo | 1u);
    };
    step("hdmi: stream FIFO");
    if (!hdmiFresh || !failed) resetFifo();
    if (linkOff) {
        // After a failed step the pixel clock and timing may be the old ones; the caller programs the old mode again.
        step("hdmi: link on");
        rn_hdmi::transmitterCmd(cmd, hdmiLink, true, m.pclk_khz);
        if (!hdmiCmd(cmd)) failAt(5);
    }
    if (!failed && moveTo) {
        step("hdmi: reconnect encoders");
        W(beReg, R(beReg) & ~feBit);
        W(beReg, R(beReg) | feBit);
        W(fifoReg, R(fifoReg) & ~1u);
        resetFifo();
    }
    IOSleep(20);
    step("hdmi: unblank");
    W(0x05f3, hubp | (1u << 31));                           // unblank, clear the plane's underflow
    const uint32_t frameMs = static_cast<uint32_t>(static_cast<uint64_t>(m.htotal) * m.vtotal / m.pclk_khz) + 1;
    IOSleep(3 * frameMs);
    const uint32_t first = R(0x1b4c);
    IOSleep(3 * frameMs);
    if (R(0x1b4c) == first) failAt(6);                      // the frame counter stands
    const uint32_t optc = R(0x1aca);
    if (optc & (1u << 13)) failAt(7);                       // underflow now
    // DIG_FIFO_ERROR (bits 29:28). The picture was black once with the value 1; with 2 it has been on the screen every time it
    // was looked at, and failing the mode set for it undid every mode change. The register is in "hdmi-modeset-last".
    if (R(fifoReg) & (1u << 28)) failAt(8);
    liveSwitch = false;
    step(failed ? "hdmi: done, failed" : "hdmi: done");
    {
        char t[96];
        snprintf(t, sizeof(t), "%s %ux%u@%u%s: %s %u (dmcub %s, %u timeouts)", hdmiCaller, m.hactive, m.vactive, m.refresh_hz, moveTo ? " move" : "",
                 failed ? "failed step" : "ok", failed, dmubUp ? "up" : "down", dmubTimeouts);
        traceKey("rednavi-trace-modeset", t);
    }
    const char *const n[] = {"ok", "failed_step", "width", "height", "pclk_khz", "optc", "fifo", "hubp", "dispclk", "encoder"};
    const uint32_t v[] = {!failed, failed, m.hactive, m.vactive, m.pclk_khz, optc, R(fifoReg), R(0x05f3), rd((b1 + 0x64) * 4), R(0x208b + hdmiLink.fe * 0x100u)};
    rnPublish(this, "hdmi-modeset-last", n, v, 10);
    IOLog("RedNavi: HDMI: %ux%u@%u: failed step %u\n", m.hactive, m.vactive, m.refresh_hz, failed);
    return !failed;
}

// The step of the DisplayPort probe about to run, as the property "dp-step". The long pause lets a loop over SSH read it (the NVRAM
// trace did not survive the hangs of this path); a replug passed about 60 of them, nine seconds with both screens held.
void RedNaviProbe::dpStep(const char *what) {
    setProperty("dp-step", what);
    if (!dpQuick) IOSleep(stepsShort && !stepsLong ? kStepShortMs : kStepLongMs);
}

// The firmware leaves the DisplayPort connector's pads as it likes (the first run got no AUX answer), so they are put in
// AUX mode and the engine is reset, as in the Linux trace. Handled: AUX 3 and 4 (DDC4, DDC5). old: the three registers
// as they were.
void RedNaviProbe::dpAuxPads(const struct rn_dp_path &dp, uint32_t old[3]) {
    uint32_t b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return;
    if (dp.aux == 3 || dp.aux == 4) {
        // DC_GPIO_DDC4_MASK or DDC5_MASK, and DC_GPIO_AUX_CTRL_5 with the I2C mode bit of the pad
        const uint32_t maskReg = (b2 + 0x28e0 - (4u - dp.aux) * 4) * 4, ctrlReg = (b2 + 0x291d) * 4;
        const uint32_t cntlReg = (b2 + 0x1f50 + dp.aux * 0x1c) * 4, rxReg = cntlReg + 0x0b * 4;   // DP_AUXn_AUX_CONTROL, _AUX_DPHY_RX_CONTROL1
        const uint32_t padMask = rd(maskReg), padCtrl = rd(ctrlReg), auxCntl = rd(cntlReg);
        old[0] = padMask;
        old[1] = padCtrl;
        old[2] = auxCntl;
        wr(maskReg, (padMask & ~((1u << 0) | (1u << 8))) | (1u << 4) | (1u << 12) | (1u << 16));   // pull-downs on, AUX_PAD_MODE
        wr(ctrlReg, padCtrl & ~(1u << (12 + dp.aux)));                               // DDC_PADn_I2CMODE off
        wr(rxReg, rd(rxReg) | (1u << 16));
        // The engine ends a transfer as "disconnected" when the pin it watches (AUX_HPD_SEL) is low; the firmware leaves it
        // on HPD0, which is an HDMI connector.
        const uint32_t cntl = (auxCntl & ~(7u << 20)) | (static_cast<uint32_t>(dp.hpd_sel - 1) << 20);
        wr(cntlReg, cntl | (1u << 0) | (1u << 4));                                   // AUX_EN, AUX_RESET
        settle("aux in reset", cntlReg, 1u << 5, 1u << 5, 3);                        // AUX_RESET_DONE
        wr(cntlReg, (rd(cntlReg) | (1u << 0)) & ~(1u << 4));
        settle("aux out of reset", cntlReg, 1u << 5, 0, 3);
    }
}

// Switching from HDMI to DisplayPort (RX 7800 XT, boot-arg rednavi_dp_switch=N), under modeLock, with the monitor on the
// board's DisplayPort connector. The DPCD is read over AUX, which works only with the pad and engine setup below (on
// hardware: DPCD 1.2, HBR2, four lanes). N=1 runs the transmitter commands only, N=2 trains the link and turns the
// transmitter off again, N=3 goes on to the picture (dpEnter). A DIG4 register access before the transmitter ran hung
// the machine. Results in "dp-probe", "dp-note", "dp-train" and "dp-stream"; "dp-step" names the step running.
void RedNaviProbe::dpProbe() {
    uint32_t b1 = 0, b2 = 0;
    if (!board || !ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2)) return;
    const struct rn_dp_path &dp = dpNow();
    const uint32_t symclk = rd((b1 + 0xa0 + dp.phy_id) * 4);   // SYMCLKx_CLOCK_ENABLE, not written: Linux leaves it to the DMCUB
    dpStep("dp probe: aux pads");
    uint32_t pads[3] = {};
    dpAuxPads(dp, pads);
    dpStep("dp probe: aux");
    uint8_t caps[16] = {};
    uint32_t auxStatus = 0, auxReply = 0;
    bool aux = false;
    for (int i = 0; i < 5 && !aux; i++) {
        aux = auxTransfer(dp.aux, 0x90, 0, caps, 16, &auxStatus, &auxReply);
        if (!aux) IOSleep(2);
    }
    char note[96];
    snprintf(note, sizeof(note), "aux %u status %x dpcd %02x %02x %02x", aux, auxStatus, caps[0], caps[1], caps[2]);
    setProperty("dp-note", note);
    int stage = 1;
    bootArg("rednavi_dp_switch", &stage, sizeof(stage));
    // Stage 1 touches no DIG register: init, enable and off, with the symbol clock registers read after each (seen on
    // hardware: the enable sets bit 0 of SYMCLKE_CLOCK_ENABLE, the off clears it). Stage 2 trains the link (seen on hardware:
    // HBR2, four lanes, clock recovery and equalisation done); stage 3 then starts the stream (dpEnter).
    if (aux && stage == 1) {
        const auto clocks = [&](const char *when) {
            char key[24], text[64];
            snprintf(key, sizeof(key), "dp-symclk-%s", when);
            snprintf(text, sizeof(text), "%x %x %x %x %x", rd((b1 + 0xa0) * 4), rd((b1 + 0xa1) * 4), rd((b1 + 0xa2) * 4), rd((b1 + 0xa3) * 4), rd((b1 + 0xa4) * 4));
            setProperty(key, text);
        };
        clocks("before");
        dpStep("dp probe: transmitter init");
        const bool init = dpTx(7, 0, dp.lanes, 0);                       // ATOM_TRANSMITTER_ACTION_INIT
        clocks("init");
        dpStep("dp probe: transmitter enable");
        const bool on = dpTx(1, 0, dp.lanes, selRate * 27000 / 10);      // ATOM_TRANSMITTER_ACTION_ENABLE
        clocks("enabled");
        dpStep("dp probe: transmitter off");
        const bool off = dpTx(0, 0, dp.lanes, 0);
        clocks("off");
        snprintf(note, sizeof(note), "stage 1: init %u enable %u off %u rate %x", init, on, off, selRate);
        setProperty("dp-note", note);
    }
    if (aux && (stage == 2 || stage == 3)) {
        dpStep("dp probe: train");
        selRate = (caps[1] >= 0x14) ? 0x14 : caps[1];                   // HBR2: the rate seen to train here
        // Training passes on some tries and leaves lanes unlocked on others (cause not known; in the two switches that
        // reached the picture the first try failed and the second passed): up to four tries with the transmitter off in
        // between, as long as the monitor stays plugged in and the DMCUB takes the commands. As Linux when the cable moves,
        // no INIT is sent and no transmitter is turned off before the first try.
        uint8_t lane[3] = {};                              // DPCD 202..204: lane status and alignment
        uint32_t tries = 0;
        bool trained = false;
        while (!trained && tries < 4) {
            if (tries++) {
                dpStep("dp probe: transmitter off, next try");
                if (!dpTx(0, 0, dp.lanes, 0)) break;
                IOSleep(500);
                if ((rd((b2 + 0x1f14 + (dp.hpd_sel - 1) * 8) * 4) & 0x12) != 0x12) break;     // DC_HPDn_INT_STATUS: gone
            }
            dpTrain(true);
            memset(lane, 0, sizeof(lane));
            dpcdRead(dp.aux, 0x202, lane, 3);
            trained = rn_dp::lanesHave(lane, dpLanes, 7) && (lane[2] & 1);
            // The DIG and DP registers of this try, if the DMCUB took the commands (else the block may be unclocked).
            const auto dg = [&](uint32_t dig4) -> uint32_t { return getProperty("dp-tx-fail") ? 0 : rd((b2 + rn_dig_off(dig4, dp.dig)) * 4); };
            size_t at = strlen(dpLog);
            if (at > sizeof(dpLog) - 200) { dpLog[0] = 0; at = 0; }
            snprintf(dpLog + at, sizeof(dpLog) - at, "phy%u try%u lanes %02x%02x%02x be %x,%x dp %x,%x,%x,%x symclk %x; ", dp.phy_id, tries,
                     lane[0], lane[1], lane[2], dg(0x24b1), dg(0x24b2), dg(0x2508), dg(0x250b), dg(0x2517), dg(0x2518),
                     rd((b1 + 0xa0 + dp.phy_id) * 4));
            setProperty("dp-log", dpLog);
        }
        snprintf(note, sizeof(note), "link %02x %02x %02x rate %x tries %u symclk was %x", lane[0], lane[1], lane[2], selRate, tries, symclk);
        setProperty("dp-note", note);
        if (stage == 3 && trained) {
            mark("DP trained", tries);
            if (!dpArrive()) dpEnter();
        } else {
            dpStep("dp probe: transmitter off");
            dpTx(0, 0, dp.lanes, 0);
        }
    }
    dpStep("dp probe: done");
    const char *const n[] = {"aux_ok", "dpcd_rev", "max_rate", "max_lanes", "aux_status", "aux_reply", "pad_mask_before", "pad_ctrl_before", "aux_control_before"};
    const uint32_t v[] = {aux, caps[0], caps[1], static_cast<uint32_t>(caps[2] & 0x1f), auxStatus, auxReply, pads[0], pads[1], pads[2]};
    rnPublish(this, "dp-probe", n, v, 9);
}

// From dpProbe, the link just trained: straight to the mode of dpArriveIndex, instead of the pipe's mode first and a mode change after it.
// False: nothing was touched. Whether there is a picture is in dpActive and dpSinkSync, as after dpEnter.
bool RedNaviProbe::dpArrive() {
    if (dpArriveIndex < 0) return false;
    const rn_mode m = edidInfo.modes[dpArriveIndex];
    rn_dp::Try ways[3] = {};
    if (rn_dual::same_timing(m, selMode) || !dpTries(m, ways) || ways[0].dsc || ways[0].rate != selRate || !dispclkFloor(m)) return false;
    uclkApply(true);                                                        // at the top before the timing changes
    liveSwitch = true;                                                      // no page flips while the pipe is down
    applyMode(m);
    selIndex = dpArriveIndex;
    selRate = ways[0].rate;
    dpTry = ways[0];
    dpEnter(true, true);
    return true;
}

// What the monitor on a DisplayPort connector can do, read while the firmware's picture is still on: "dp-caps" has the DPCD ranges
// 000 (receiver), 060 (DSC), 090 (FEC), 100 (the link as the firmware set it up), 120 (FEC on), 160 (DSC on), 200 (link and sink
// status with a good picture) and 2200 (extended receiver capabilities, which name HBR3). Reads only. Sets dpMaxRate.
void RedNaviProbe::dpCaps(uint32_t eng) {
    static const struct { uint16_t addr; uint8_t len; } ranges[] = {{0x000, 16}, {0x060, 16}, {0x090, 2}, {0x100, 16}, {0x120, 1}, {0x160, 1},
                                                                     {0x200, 8}, {0x2200, 16}, {0x2210, 4}};
    static char text[640];
    uint8_t caps[16] = {}, ext[16] = {};
    size_t at = 0;
    for (const auto &r : ranges) {
        uint8_t d[16] = {};
        bool ok = false;
        for (int i = 0; i < 3 && !ok; i++) { if (i) IOSleep(2); ok = dpcdRead(eng, r.addr, d, r.len); }
        at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "%x:", r.addr));
        if (!ok) { at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "- ")); continue; }
        for (uint32_t i = 0; i < r.len && at < sizeof(text) - 8; i++) at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "%02x", d[i]));
        at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, " "));
        if (r.addr == 0x000) memcpy(caps, d, 16);
        if (r.addr == 0x2200) memcpy(ext, d, 16);
    }
    setProperty("dp-caps", text);
    const uint8_t *const use = (caps[14] & 0x80) && ext[1] ? ext : caps;      // EXTENDED_RECEIVER_CAPABILITY_FIELD_PRESENT
    dpMaxRate = rn_dp::maxRateOf(use[1], use[3] & 0x80);
    uint32_t limit = 0;
    if (bootArg("rednavi_dp_max_rate", &limit, sizeof(limit)) && limit >= 0x14 && limit < dpMaxRate) dpMaxRate = 0x14;
    setProperty("dp-max-rate", static_cast<uint64_t>(dpMaxRate), 32);
    setProperty("dp-dsc", static_cast<uint64_t>(dpDsc), 32);
    uint32_t fast = 0;                                                       // opt-in: macOS may pick a fast mode by itself at login
    dpFast = bootArg("rednavi_dp_modes", &fast, sizeof(fast)) && fast == 1;
    // Which modes the link could carry, whether they are offered or not: "WxH@R pclk rate/bits per colour" (0/0: not without compression).
    static char list[1200];
    at = 0;
    for (unsigned i = 0; i < edidInfo.mode_count && at < sizeof(list) - 48; i++) {
        const rn_mode &m = edidInfo.modes[i];
        rn_dp::Try t[3] = {};
        const unsigned n = rn_dp::tries(m, dpMaxRate, t, dpLanes);
        at += static_cast<size_t>(snprintf(list + at, sizeof(list) - at, "%ux%u@%u %u %x/%u; ", m.hactive, m.vactive, m.refresh_hz, m.pclk_khz, n ? t[0].rate : 0, n ? t[0].bpc : 0));
    }
    setProperty("dp-modes", list);
}

// How a mode can be sent (rn_dp::tries), nothing for a mode above the HDMI limit unless rednavi_dp_modes=1. As the first screen beside HDMI (rednavi_dp_first=1)
// DisplayPort also has the rates Linux ran there, with exactly that timing: 165 Hz is above the limit.
unsigned RedNaviProbe::dpTries(const rn_mode &m, rn_dp::Try out[3]) const {
    unsigned n = dpFast || rn_hdmi::modeSupported(m) || (dpFirst && rn_dual::first_rate(m)) ? rn_dp::tries(m, dpMaxRate, out, dpLanes) : 0;
    if (dpDsc && dpLanes == 4 && rn_dsc::find(m.hactive, m.vactive, dpDsc & 0xffu)) n = rn_dp::compressedFirst(out, n, static_cast<uint8_t>(dpDsc & 0xffu));
    return n;
}

// A mode change on the DisplayPort pipe, modeLock held: each way to send the mode in turn, until the monitor reports a valid
// stream (DPCD 205h bit 0, which this monitor sets with the firmware's picture). The attempts of the last change are in "dp-tries".
bool RedNaviProbe::dpProgram(const rn_mode &m) {
    if (head2Tmds) dualStop();                                              // the HDMI head was admitted beside the mode that ends here
    static char log[900];
    size_t at = strlen(log);
    if (at > sizeof(log) / 2) at = 0;                                        // keeps the change before a restore
    log[at] = 0;
    rn_dp::Try t[3] = {};
    const unsigned n = dpTries(m, t);
    uint32_t b2 = 0;
    if (!n || !ipBase(kRNHwIdDmu, &b2, 2)) return false;
    bool ok = false;
    bootMark("DP mode");
    // When every way failed with the short pauses, the first one is tried again with the long ones, which this path has always run with.
    // Once for each cable: a monitor that shows nothing would hold both screens for that time at every fallback.
    const bool again = stepsShort && !stepsLong && !stepsRetried;
    for (unsigned k = 0; k < (again ? n + 1 : n) && !ok; k++) {
        const unsigned i = k % n;
        if (k == n) { stepsLong = stepsRetried = true; mark("DP again, long pauses"); }
        if (t[i].dsc && !dscReady(m, t[i].bpc)) continue;                    // the next way is without
        liveSwitch = true;                                                   // no page flips while the pipe is down
        applyMode(m);
        selRate = t[i].rate;
        dpTry = t[i];
        const bool up = dpEnter(true);
        ok = up && dpSinkSync;
        if (at < sizeof(log) - 120)
            at += static_cast<size_t>(snprintf(log + at, sizeof(log) - at, "%ux%u@%u %x/%u/%u%s: pipe %u sink %u hubp %x optc %x; ", m.hactive, m.vactive, m.refresh_hz,
                                               t[i].rate, t[i].bpc, t[i].onePixel ? 1 : 2, t[i].dsc ? " DSC" : "", up, dpSinkSync, rd((b2 + 0x05f3) * 4), rd((b2 + 0x1aca) * 4)));
        setProperty("dp-tries", log);
        IOLog("RedNavi: DP mode %ux%u@%u rate %x, %u bits, try %u: %s\n", m.hactive, m.vactive, m.refresh_hz, t[i].rate, t[i].bpc, i + 1, ok ? "picture" : up ? "the monitor sees no stream" : "the pipe did not start");
    }
    if (!ok && again) stepsLong = false;                              // the pauses were not the reason
    mark(ok ? "DP picture" : "DP no picture", m.refresh_hz);
    bootMark(ok ? "DP mode ok" : "DP mode FAILED");
    return ok;
}

bool RedNaviProbe::dualBoard(uint32_t *base) {
    return asic == &kRNAsicNavi32 && board && board->write_ok && board->vram_mb == 16384 && pci->configRead16(kIOPCIConfigDeviceID) == 0x747e &&
           modeLock && ipBase(kRNHwIdDmu, base, 2) && *base == 0x34c0;
}

// One try at the link of the board's first DisplayPort connector with HDMI on the screen, modeLock held. The transmitter is off again at the end,
// so nothing is left on. out: lanes 0 and 1, lanes 2 and 3, alignment, rate, lane count, frames of HDMI meanwhile, the first changed guard register + 1, ms.
// With keep the link stays up after a success, for dualPipeOn().
rn_dual::Train RedNaviProbe::dualTrainOnce(uint32_t (&out)[8], bool keep) {
    using namespace rn_dual;
    uint32_t b1 = 0, b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2)) return train_dmcub_down;
    const struct rn_dp_path &dp = head2Dp();
    const auto sensed = [&](uint32_t pin) { return (rd((b2 + 0x1f14 + pin * 8) * 4) & 0x12) == 0x12; };
    const auto failedBefore = [&]() { return dmubTimeouts || getProperty("dp-tx-fail"); };
    TrainState state {};
    state.dmcubUp = dmubUp;
    state.dmcubFailed = failedBefore();
    state.onHdmi = hdmiPipe && hdmiModeset && !dpActive && !hdmiRelink && !hdmiLost;
    state.hdmiPhy = hdmiLink.phy;
    state.dpPhy = dp.phy_id;
    state.hdmiSymclk = rd((b1 + 0xa0 + hdmiLink.phy) * 4);
    state.dpSymclk = rd((b1 + 0xa0 + dp.phy_id) * 4);
    state.hdmiSensed = sensed(hdmiLink.hpd);
    state.dpSensed = sensed(dp.hpd_sel - 1u);
    const Train refused = admit_training(state);
    if (refused != train_ok) return refused;

    uint32_t before[guard_count];
    for (uint32_t i = 0; i < guard_count; i++) before[i] = dualGuard(i);
    const uint32_t frame = rd((b2 + reg_frame_count) * 4);
    uint64_t t0, t1, ns = 0;
    clock_get_uptime(&t0);

    // What the training code keeps about "the" DisplayPort link belongs to the primary: put back before the lock is released.
    const struct rn_dp_path *const path = dpPath;
    const uint32_t rate = selRate, lanes = dpLanes;
    const rn_dp::Try way = dpTry;
    const bool fec = fecSink;
    dpPath = &dp;
    dpTry.dsc = fecSink = false;
    dpQuick = true;
    Train result = train_ok;
    uint32_t pads[3] = {};
    dpAuxPads(dp, pads);
    uint8_t caps[16] = {}, lane[3] = {};
    bool aux = false;
    for (int i = 0; i < 5 && !aux; i++) { if (i) IOSleep(2); aux = dpcdRead(dp.aux, 0, caps, 16); }
    if (!aux) result = train_no_dpcd;
    else {
        selRate = caps[1] >= 0x14 ? 0x14 : caps[1];                         // HBR2: the rate seen to train here
        dpTrain(true);
        if (failedBefore()) result = train_transmitter;                     // the DMCUB stands: not one more command
        else {
            dpcdRead(dp.aux, 0x202, lane, 3);
            if (!rn_dp::lanesHave(lane, dpLanes, 7) || !(lane[2] & 1)) result = train_no_lock;
            if (!(keep && result == train_ok) && !dualTxOff()) result = train_transmitter_off;
        }
    }
    out[0] = lane[0]; out[1] = lane[1]; out[2] = lane[2]; out[3] = selRate; out[4] = dpLanes;
    dpPath = path; selRate = rate; dpLanes = lanes; dpTry = way; fecSink = fec;
    dpQuick = false;

    clock_get_uptime(&t1);
    absolutetime_to_nanoseconds(t1 - t0, &ns);
    out[7] = static_cast<uint32_t>(ns / 1000000);
    // A frame that starts now, not one from before the transmitter came on: two frame times at 60 Hz.
    const uint32_t last = rd((b2 + reg_frame_count) * 4);
    uint32_t next = last;
    for (int i = 0; i < 40 && next == last; i++) { IOSleep(1); next = rd((b2 + reg_frame_count) * 4); }
    out[5] = (next - frame) & 0xffffffu;
    out[6] = 0;
    for (uint32_t i = guard_count; i--;) if (dualGuard(i) != before[i]) out[6] = i + 1;
    const Train found = next == last ? train_primary_stopped : out[6] ? train_primary_changed : result;
    if (keep && result == train_ok) {
        if (found != train_ok) dualTxOff();
        else {
            head2 = head2_link;
            head2Rate = out[3];
            head2Lanes = out[4];
            head2Gone = 0;
            dual.second = &dp == &board->dp_other ? dp2 : dp1;       // from here on the hot-plug code of the primary leaves this connector alone
        }
    }
    return found;
}

// The transmitter of the second head off, whatever connector dpPath names. modeLock held.
bool RedNaviProbe::dualTxOff() {
    uint32_t b1 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1)) return false;
    const struct rn_dp_path *const path = dpPath;
    dpPath = &head2Dp();
    const bool sent = dpTx(0, 0, head2Dp().lanes, 0);
    dpPath = path;
    return sent && !(rd((b1 + 0xa0 + head2Dp().phy_id) * 4) & 1u);
}

uint32_t RedNaviProbe::dualGuard(uint32_t i) {
    uint32_t base = 0;
    const rn_dual::GuardReg &g = rn_dual::guard_regs[i];
    if (!ipBase(kRNHwIdDmu, &base, g.base)) return 0xffffffffu;
    const uint32_t v = rd((base + g.dword + g.perPhy * (head2Tmds && dpActive ? head2Dp().phy_id : hdmiLink.phy)) * 4);
    return g.base == 1 && g.dword == 0x6f ? v & ~rn_dual::rate_div_mask : v;
}

// The hot plug pins with a monitor, as in hpdStep(). modeLock held.
uint32_t RedNaviProbe::hpdSensed() {
    uint32_t b2 = 0, levels = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return 0;
    for (uint32_t i = 0; i < 5; i++) if ((rd((b2 + 0x1f14 + i * 8) * 4) & 0x12) == 0x12) levels |= 1u << i;
    return levels;
}

// rednavi_dual_hdmi=1: HDMI runs on the first pipe, the other HDMI connector has a monitor and no DisplayPort connector does. DisplayPort always goes first, so nothing changes beside it.
bool RedNaviProbe::dualPair(uint32_t levels) const {
    if (!dualHdmi || !board || dpActive || !hdmiPipe || hdmiLost || hdmiRelink) return false;
    if (levels & (1u << (board->dp.hpd_sel - 1))) return false;
    if (board->dp_other.lanes && (levels & (1u << (board->dp_other.hpd_sel - 1)))) return false;
    for (const auto &c : board->hdmi) if (c.phy != hdmiLink.phy && (levels & (1u << c.hpd))) return true;
    return false;
}

// Which DisplayPort connector goes with HDMI, from the sensed hot plug pins (rn_dual::second_is_dp2). Writes nothing to the card. modeLock held.
void RedNaviProbe::dualChoose(uint32_t levels) {
    if (!dualDp2 || !board || !board->dp_other.lanes) return;
    const bool now = head2Path == &board->dp_other;
    const bool held = head2 != rn_dual::head2_off || headStarting || stage.heads[1].on;
    const bool next = rn_dual::second_is_dp2(now, held, dpActive, &dpNow() == &board->dp_other, levels);
    if (next == now) return;
    head2Path = next ? &board->dp_other : nullptr;
    headAuto.tries = 0;                                                     // another cable: what failed on the last one does not count
    dpFirstGaveUp = false;
    mark(next ? "DisplayPort beside HDMI: DP-2" : "DisplayPort beside HDMI: DP-1");
    setProperty("dual-dp", next ? "DP-2" : "DP-1");
}

// Trains the link of the board's first DisplayPort connector while HDMI runs, up to four tries. Result in "dual-train" (rn_dual::Train, 0 is good).
rn_dual::Train RedNaviProbe::dualLink(bool keep) {
    traceKey("rednavi-trace-dual", "train");
    uint32_t out[8] = {}, tries = 0, longest = 0;
    rn_dual::Train result = rn_dual::train_no_lock;
    // Training fails on some tries (dpProbe). Only a link without lock is worth another one.
    while (result == rn_dual::train_no_lock && tries < 4 && !dualCancelled()) {
        if (tries++) IOSleep(500);
        IOLockLock(modeLock);
        result = dualTrainOnce(out, keep);
        IOLockUnlock(modeLock);
        if (out[7] > longest) longest = out[7];
    }
    char text[40];
    snprintf(text, sizeof(text), "train done, result %u", result);
    traceKey("rednavi-trace-dual", text);
    const char *const n[] = {"result", "tries", "lanes01", "lanes23", "align", "rate", "lane_count", "hdmi_frames", "changed", "longest_ms"};
    const uint32_t v[] = {result, tries, out[0], out[1], out[2], out[3], out[4], out[5], out[6], longest};
    rnPublish(this, "dual-train", n, v, sizeof(v) / sizeof(v[0]));
    return result;
}

// Property dual-train-ask = 1 (root): WRITES to the DisplayPort side of the card and sends DMCUB commands. The link is switched off again. No picture.
IOReturn RedNaviProbe::dualTrain() {
    uint32_t base = 0;
    if (!dualBoard(&base)) return kIOReturnUnsupported;
    return dualLink(false) == rn_dual::train_ok ? kIOReturnSuccess : kIOReturnError;
}

// HDMI after a step of the second head: a new frame has started and its registers read as before. modeLock held.
rn_dual::Picture RedNaviProbe::dualPrimary(const uint32_t (&before)[rn_dual::guard_count]) {
    uint32_t b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return rn_dual::picture_primary_stopped;
    const uint32_t last = rd((b2 + rn_dual::reg_frame_count) * 4);
    bool moving = false;
    for (int i = 0; i < 40 && !moving; i++) { IOSleep(1); moving = rd((b2 + rn_dual::reg_frame_count) * 4) != last; }
    if (!moving) return rn_dual::picture_primary_stopped;
    for (uint32_t i = 0; i < rn_dual::guard_count; i++) if (dualGuard(i) != before[i]) return rn_dual::picture_primary_changed;
    return rn_dual::picture_ok;
}

// The picture of the second head, in the part of the aperture that is kept free for the surfaces of large modes (rn_scanout_layout.h). At 1080p nothing uses it.
bool RedNaviProbe::dualImage(bool black) {
    using namespace rn_dual;
    const uint64_t bytes = static_cast<uint64_t>(image_width) * image_height * 4, mapped = (bytes + 4095) & ~4095ull;
    static_assert(static_cast<uint64_t>(image_width) * image_height * 4 <= kRNScanoutHighBytes, "the image fits in the reserved range");
    IODeviceMemory *bar0 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
    if (!bar0 || kRNHighVramOff + mapped > bar0->getLength()) return false;
    IODeviceMemory *md = IODeviceMemory::withSubRange(bar0, kRNHighVramOff, mapped);
    IOMemoryMap *map = md ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    bool good = false;
    const auto pixel = [black](uint32_t x, uint32_t y) { return black ? 0u : image_pixel(x, y); };
    if (map) {
        volatile uint32_t *const p = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        for (uint32_t y = 0; y < image_height; y++) for (uint32_t x = 0; x < image_width; x++) p[y * image_width + x] = pixel(x, y);
        good = p[0] == pixel(0, 0) && p[image_width * 500 + 700] == pixel(700, 500) &&
               p[image_width * image_height - 1] == pixel(image_width - 1, image_height - 1);
        map->release();
    }
    if (md) md->release();
    return good;
}

// HDMI as the second head: beside DisplayPort on pipe 0 at 1080p, or beside the other HDMI connector (dualPair), with a monitor that takes 1080p60. Writes nothing. modeLock held.
bool RedNaviProbe::dualHdmiAdmit() {
    uint32_t b2 = 0, len = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2) || !hdmiModeset || !dmubUp || dmubTimeouts || getProperty("dp-tx-fail")) return false;
    if (!firstOk() || (dpActive ? &dpNow() != &head2Dp() : !dualHdmi || !dualPair(hpdSensed()))) return false;
    const struct rn_hdmi_path *to = nullptr;
    for (const auto &c : board->hdmi) if ((dpActive || c.phy != hdmiLink.phy) && (rd((b2 + 0x1f14 + c.hpd * 8) * 4) & 0x12) == 0x12) to = &c;
    static uint8_t edid[512];                                               // too large for the stack
    static rn_edid_info info;
    bool got = false;
    for (int i = 0; to && i < 3 && !got; i++) {
        if (i) IOSleep(50);
        got = readEdidI2c(to->hpd, edid, sizeof(edid), &len);
    }
    if (!got || rn_edid_parse(edid, len, &info)) return false;
    rn_dual::hdmi_rates(info, hdmiFast, hdmiRates[1]);
    if (!hdmiRates[1].count) return false;
    head2Link = {to->phy, to->fe, to->hpd};
    return true;
}

// The HDMI link of the second head, with OTG1 running: the order of hdmiProgram() for a link that is built anew, which is also Linux's. modeLock held.
bool RedNaviProbe::dualHdmiOn() {
    using namespace rn_dual;
    uint32_t b1 = 0, b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2)) return false;
    const auto R = [&](uint32_t d) { return rd((b2 + d) * 4); };
    const auto W = [&](uint32_t d, uint32_t v) { wr((b2 + d) * 4, v); };
    const auto waitFor = [&](const char *what, uint32_t d, uint32_t mask, uint32_t want, unsigned ms) { return settle(what, (b2 + d) * 4, mask, want, ms); };
    const uint32_t fe = head2Link.fe * 0x100u, beReg = 0x20b1 + head2Link.phy * 0x100u, fifoReg = 0x2091 + fe, feBit = 1u << (8 + head2Link.fe);
    static uint8_t cmd[64];
    traceKey("rednavi-trace-dual", "hdmi: stream encoder source");
    W(rn_hdmi::kStreamEncoderRegs[0] + fe, hdmi_stream_values[0]);
    const uint32_t symclk = (b1 + 0xa0 + head2Link.phy) * 4;
    wr(symclk, rd(symclk) | 1u);
    traceKey("rednavi-trace-dual", "hdmi: link encoder");
    W(beReg, (R(beReg) & ~((7u << 28) | (7u << 16) | (0x7fu << 8))) | (static_cast<uint32_t>(head2Link.hpd) << 28) | (3u << 16));
    rn_hdmi::encoderSetupCmd(cmd, head2Link, head2Mode.pclk_khz);
    if (!hdmiCmd(cmd)) return false;
    traceKey("rednavi-trace-dual", "hdmi: stream encoder");
    for (size_t n = 1; n < sizeof(hdmi_stream_values) / sizeof(hdmi_stream_values[0]); n++) W(rn_hdmi::kStreamEncoderRegs[n] + fe, hdmi_stream_values[n]);
    W(beReg, R(beReg) | feBit);
    const auto resetFifo = [&]() {
        const uint32_t fifo = ((R(fifoReg) & 0x1ffu & ~(0x7cu | 2u)) | (7u << 2));   // read start level 7
        const auto symclkOn = [&] { return (R(0x208b + fe) & rn_hdmi::kFeSymclkOn) != 0; };     // see hdmiProgram()
        W(fifoReg, fifo | 2u);
        if (symclkOn()) waitFor("head 2 hdmi FIFO in reset", fifoReg, 1u << 20, 1u << 20, 20); else IODelay(10);
        W(fifoReg, fifo);
        if (symclkOn()) waitFor("head 2 hdmi FIFO out of reset", fifoReg, 1u << 20, 0, 20); else IODelay(10);
        W(fifoReg, fifo | 1u);
    };
    resetFifo();
    traceKey("rednavi-trace-dual", "hdmi: link on");
    rn_hdmi::transmitterCmd(cmd, head2Link, true, head2Mode.pclk_khz);
    head2TxOn = true;
    if (!hdmiCmd(cmd)) return false;
    W(beReg, R(beReg) & ~feBit);
    W(beReg, R(beReg) | feBit);
    W(fifoReg, R(fifoReg) & ~1u);
    resetFifo();
    IOSleep(60);
    return !(R(fifoReg) & (1u << 28));                                      // as hdmiProgram() judges it
}

// Pipe 1 and the stream to DP-1 with the colour pattern of the output block. Reads no memory. The link is up (head2_link), modeLock held.
// Order: clocks and timing, stream encoder, timing generator on, video on (Linux; the FIFO part as in dpEnter). A failure takes everything down again.
rn_dual::Picture RedNaviProbe::dualPipeOn() {
    using namespace rn_dual;
    uint32_t base[4] = {};
    for (uint32_t i = 1; i < 4; i++) if (!ipBase(kRNHwIdDmu, &base[i], i)) return picture_gone;
    const auto R = [&](uint32_t d) { return rd((base[2] + d) * 4); };
    const auto W = [&](uint32_t d, uint32_t v) { wr((base[2] + d) * 4, v); };
    const auto waitFor = [&](const char *what, uint32_t d, uint32_t mask, uint32_t want, unsigned ms) { return settle(what, (base[2] + d) * 4, mask, want, ms); };
    const auto failed = [&](Picture why) { dualStop(); return why; };
    if (!head2Tmds && !mode_ok(selMode)) return failed(picture_mode);       // the primary may have changed since the training
    const uint8_t dig = head2Dp().dig;
    const auto S = [&](uint32_t d) { return rn_dig_off(d, dig); };          // a DIG4/DP4 register, on the block of this connector
    if (!head2Tmds) {
        if (!(rd((base[1] + 0xa0 + head2Dp().phy_id) * 4) & 1u)) return failed(picture_no_link);
        if (mode_ready(head2Mode, head2Capture, head2Rate, head2Lanes) != ready) return failed(picture_rate);
    }
    if (head2Tmds && !mode_ok(head2Mode) && !head2Capture) return failed(picture_rate);
    const auto forMode = [&](uint8_t b, uint16_t d) { uint32_t v = 0; value(head2Mode, head2Capture, b, d, head2Rate, &v); return head2Tmds ? hdmi_pipe_value(d, b, v) : v; };
    if (head2Capture) {                                                     // Linux raises it under a running HDMI too
        // shortcut: stays up when the second head goes, until the next boot; lower it again when the power it costs is measured.
        if (!dispclkFloor(head2Mode)) return failed(picture_smu_silent);
        dispclkRaise(head2Mode);
    }
    if (head2Tmds && !mode_ok(selMode)) {                                   // two pipes with DisplayPort above 60 Hz: the clock the other way round needs for it
        if (!dispclkFloor(selMode)) return failed(picture_smu_silent);
        dispclkRaise(selMode);
    }
    uint32_t before[guard_count];
    for (uint32_t i = 0; i < guard_count; i++) before[i] = dualGuard(i);
    traceKey("rednavi-trace-dual", "pipe: timing");
    const uint32_t div = (base[1] + 0x6f) * 4;
    head2RateDiv = rd(div) & rate_div_mask;
    head2 = head2_pipe;
    wr(div, (rd(div) & ~rate_div_mask) | (head2Tmds ? hdmi_rate_div : rate_div_value));
    if (head2Tmds) {                                                        // the PHY's pixel clock first: OTG1 runs from it
        static uint8_t cmd[64];
        W(0x1adf, 3);                                                       // the clocks of what dualStop() writes, should a step below fail
        W(0x1c05, 3);
        W(0x18e6, 3);
        wr((base[1] + 0x84) * 4, hdmi_otg1_rate);
        rn_hdmi::setPixelClockCmd(cmd, head2Link, head2Mode.pclk_khz);
        cmd[12] = 1;                                                        // for OTG1
        head2ClockOn = true;
        if (!hdmiCmd(cmd)) return failed(picture_no_timing);
        wr((base[1] + rn_hdmi::kPllResyncRegs[head2Link.phy]) * 4, hdmi_pll_resync);
    }
    for (const RegValue &r : pipe_regs) {
        if (head2Tmds && r.base == 1 && (r.dword == 0x85 || r.dword == 0x86)) continue;     // the DP DTO
        wr((base[r.base] + r.dword) * 4, forMode(r.base, r.dword));
    }
    W(0x1ada, (R(0x1ada) & 0x300u) | (1u << 12));                           // OPTC1 underflow clear
    traceKey("rednavi-trace-dual", "pipe: stream encoder");
    if (!head2Tmds) for (const RegValue &r : stream_regs) wr((base[r.base] + S(r.dword)) * 4, stream_value(dig, head2Pin(), r.dword, forMode(r.base, r.dword)));
    if (!head2Tmds) W(S(0x2512), forMode(2, 0x2512));                          // DP_VID_M
    traceKey("rednavi-trace-dual", "pipe: timing generator on");
    W(0x52f, forMode(2, 0x52f) | rn_hdmi::kVtgEnable);
    W(0x1bc1, head2Tmds ? hdmi_otg1_cntl | 1u : 0x1201u);
    if (!waitFor("head 2 OTG on", 0x1bc1, 1u << 16, 1u << 16, 400)) return failed(picture_no_timing);
    const auto resetFifo = [&]() {
        W(S(0x2491), 0x11e);
        waitFor("head 2 dp FIFO in reset", S(0x2491), 1u << 20, 1u << 20, 20);
        W(S(0x2491), 0x11c);
        waitFor("head 2 dp FIFO out of reset", S(0x2491), 1u << 20, 0, 20);
        W(S(0x2491), 0x11d);
    };
    traceKey("rednavi-trace-dual", "pipe: video on");
    if (head2Tmds) {
        if (!dualHdmiOn()) return failed(picture_no_video);
    } else {
    resetFifo();
    W(S(0x250c), 0x00100200u);
    W(S(0x250d), 0x3f000001u);
    W(S(0x250d), 0x3f000000u);
    resetFifo();
    W(S(0x250c), 0x00100201u);
    if (!waitFor("head 2 dp video on", S(0x250c), 1u << 16, 1u << 16, 200)) return failed(picture_no_video);
    }
    const uint32_t frame = R(0x1bcc);                                       // the frame count of OTG1
    bool moving = false;
    for (int i = 0; i < 40 && !moving; i++) { IOSleep(1); moving = R(0x1bcc) != frame; }
    if (!moving) return failed(picture_no_frames);
    const Picture primary = dualPrimary(before);
    return primary == picture_ok ? picture_ok : failed(primary);
}

// The plane of pipe 1 on the image in VRAM, in place of the pattern. The pipe runs (head2_pipe), modeLock held. The watermarks for two heads go
// in first, because from here on two planes share the memory. A failure takes the whole second head down.
rn_dual::Picture RedNaviProbe::dualPlaneOn() {
    using namespace rn_dual;
    uint32_t base[4] = {};
    for (uint32_t i = 1; i < 4; i++) if (!ipBase(kRNHwIdDmu, &base[i], i)) return picture_gone;
    const auto R = [&](uint32_t d) { return rd((base[2] + d) * 4); };
    const auto W = [&](uint32_t d, uint32_t v) { wr((base[2] + d) * 4, v); };
    const auto failed = [&](Picture why) { dualStop(); return why; };
    const auto forMode = [&](uint8_t b, uint16_t d) { uint32_t v = 0; value(head2Mode, head2Capture, b, d, head2Rate, &v); return v; };
    if (!uclkLocked) return failed(picture_memory_clock);                   // no buffer outlasts a memory clock change with two heads
    if (smuSilent) return failed(picture_smu_silent);
    uint32_t values[read_count] = {};
    if (read_once(values, [](const ReadReg &) {}, R) != read_count || admit_second(values) != admit_ok) return failed(picture_not_admitted);
    uint32_t before[guard_count];
    for (uint32_t i = 0; i < guard_count; i++) before[i] = dualGuard(i);
    traceKey("rednavi-trace-dual", "plane: watermarks");
    for (uint32_t i = 0; i < two_head_count; i++) head2Marks[i] = R(two_head_first + i);
    const uint32_t dppCtrl = (base[1] + 0xb6) * 4;
    head2DppCtrl = rd(dppCtrl) & dpp_dto1;
    head2 = head2_plane;
    for (uint32_t i = 0; i < two_head_count; i++) if (const uint32_t v = forMode(2, static_cast<uint16_t>(two_head_first + i)); v > head2Marks[i]) W(two_head_first + i, v);
    // Two heads that are not in step are seldom in their vertical blanks together, so the hub never allows a memory clock change and the SMU stalls
    // about a second after the plane starts (2026-12-25, twice). With the clock held, allow it always, as dramStateCntl() does for HDMI.
    head2Pstate = R(0x4fc) & rn_hdmi::pstateForce;
    W(0x4fc, R(0x4fc) | rn_hdmi::pstateForce);
    traceKey("rednavi-trace-dual", "plane: clocks");
    wr((base[1] + 0x9a) * 4, 0x00ff00ffu);                                  // DPPCLK1 at the full rate
    wr(dppCtrl, rd(dppCtrl) | dpp_dto1);
    W(0x6d0, 0x500001);                                                     // HUBP1 clock, before anything else of it
    W(0x6cf, 0x800f000bu);                                                  // blank, underflow cleared
    W(0xe30, 0x70000010);                                                   // DPP1 clock
    W(0x6cf, 0xf001b);                                                      // blank, from OTG1
    traceKey("rednavi-trace-dual", "plane: registers");
    W(0x1c11, 0x2000000);
    W(0x1c0a, 1);                                                           // OTG1 takes all of it over at once
    for (const RegValue &r : plane_regs) wr((base[r.base] + r.dword) * 4, forMode(r.base, r.dword));
    const uint64_t mc = kRNVramMcBase + (stage.heads[1].on ? scanoutOff(stage.heads[1].front) : kRNHighVramOff);
    W(0x6e7, static_cast<uint32_t>(mc >> 32));
    W(0x6e6, static_cast<uint32_t>(mc));
    W(0x6cf, 0xf001a);
    W(0x18ae, 0);                                                           // pattern off
    W(0x1c0a, 0);
    traceKey("rednavi-trace-dual", "plane: on");
    const uint32_t frame = R(0x1bcc);
    uint32_t frames = 0;
    for (int i = 0; i < 100 && frames < 3; i++) { IOSleep(1); frames = (R(0x1bcc) - frame) & 0xffffffu; }
    if (frames < 3) return failed(picture_no_frames);
    const Picture primary = dualPrimary(before);
    if (primary != picture_ok) return failed(primary);
    // OPTC1 underflow now, or the plane's own underflow status.
    if ((R(0x1ada) & (1u << 13)) || (R(0x6cf) & (7u << 28))) return failed(picture_underflow);
    return picture_ok;
}

// Takes down whatever of the second head is up. modeLock held. Called before anything else reprograms the primary, when the monitor is gone, on
// request and after a failure. Order as dpLeave, with the plane first (Linux). The watermarks go back last, with no second pipe left that needs them.
// keepDesktop: only the picture goes, for a change of the rate; macOS keeps the screen and the frames stay.
void RedNaviProbe::dualStop(bool keepDesktop) {
    using namespace rn_dual;
    uint32_t base[4] = {};
    const auto desktopOff = [&] {
        stage.heads[1] = {};
        headConnected(false);                                               // RedNaviFB tells macOS within a second
    };
    if (head2 == head2_off) {
        if (stage.heads[1].on) desktopOff();                                // in the middle of a change of the rate
        if (head2Tmds) { head2Tmds = false; dual.second = no_connector; }       // a start that got no further
        return;
    }
    for (uint32_t i = 1; i < 4; i++) if (!ipBase(kRNHwIdDmu, &base[i], i)) return;
    const auto R = [&](uint32_t d) { return rd((base[2] + d) * 4); };
    const auto W = [&](uint32_t d, uint32_t v) { wr((base[2] + d) * 4, v); };
    const uint32_t symclk = rd((base[1] + 0xa0 + (head2Tmds ? head2Link.phy : head2Dp().phy_id)) * 4);
    const bool clocked = symclk != 0xffffffffu && (symclk & 1u);            // else its DIG block must not be touched
    const auto S = [&](uint32_t d) { return rn_dig_off(d, head2Dp().dig); };
    traceKey("rednavi-trace-dual", "off: start");
    mark("second screen off", keepDesktop);
    headKeptPin = keepDesktop ? static_cast<int>(head2Pin()) : -1;
    if (head2 == head2_plane) {
        if (cursor[1].attrsDone) {
            W(0x754, R(0x754) & ~1u);                                       // the pointer of the second desktop
            W(0xe5c, R(0xe5c) & ~1u);
        }
        W(0x1c11, 0x2000000);
        W(0x1c0a, 1);
        W(0x18ae, 0x41);                                                    // black
        for (const RegValue &r : plane_off_regs) wr((base[r.base] + r.dword) * 4, r.value);
        W(0x1c0a, 0);
        const uint32_t frame = R(0x1bcc);
        for (int i = 0; i < 40 && ((R(0x1bcc) - frame) & 0xffffffu) < 2; i++) IOSleep(1);
        W(0x6cf, 0xf001b);                                                  // plane blank
        settle("head 2 blank", (base[2] + 0x6cf) * 4, 0xau, 0xau, 100);      // in blank, no request outstanding
    }
    if (head2 >= head2_pipe && head2Tmds) {
        static uint8_t cmd[64];
        const bool talk = !dmubTimeouts && !getProperty("dp-tx-fail");     // a DMCUB that stands gets no more commands
        if (clocked) {
            const uint32_t fifoReg = 0x2091 + head2Link.fe * 0x100u, beReg = 0x20b1 + head2Link.phy * 0x100u;
            W(fifoReg, R(fifoReg) & ~1u);
            W(beReg, R(beReg) & ~((7u << 28) | (0x7fu << 8)));
        }
        traceKey("rednavi-trace-dual", "off: hdmi transmitter");
        if (head2TxOn && talk) { rn_hdmi::transmitterCmd(cmd, head2Link, false, 0); hdmiCmd(cmd); }
        traceKey("rednavi-trace-dual", "off: timing generator");
        W(0x1bc1, (R(0x1bc1) & 0x00007300u) | (3u << 8));
        uint32_t vtg = 0;
        formula(head2Mode, 2, 0x52f, head2Rate, &vtg);
        W(0x52f, vtg);
        settle("head 2 OTG_BUSY", (base[2] + 0x1c05) * 4, 1u << 16, 0, 400);
        if (head2ClockOn && talk) { rn_hdmi::pixelClockOffCmd(cmd, head2Link); hdmiCmd(cmd); }
        W(0x18ae, 0);
    } else if (head2 >= head2_pipe) {
        if (clocked) {
            W(S(0x250c), R(S(0x250c)) & ~1u);
            settle("head 2 dp video off", (base[2] + S(0x250c)) * 4, 1u << 16, 0, 200);
        }
        traceKey("rednavi-trace-dual", "off: timing generator");
        W(0x1bc1, (R(0x1bc1) & 0x00007300u) | (3u << 8));
        uint32_t vtg = 0;
        formula(head2Mode, 2, 0x52f, head2Rate, &vtg);
        W(0x52f, vtg);                                                      // its enable off
        settle("head 2 OTG_BUSY", (base[2] + 0x1c05) * 4, 1u << 16, 0, 400);
        if (clocked) {
            W(S(0x2491), R(S(0x2491)) & ~1u);
            W(S(0x24b1), R(S(0x24b1)) & ~(0x7fu << 8));
        }
        W(0x18ae, 0);
    }
    traceKey("rednavi-trace-dual", "off: transmitter");
    if (!head2Tmds && !dmubTimeouts && !getProperty("dp-tx-fail")) dualTxOff();           // a DMCUB that stands gets no more commands
    if (head2 == head2_plane) {
        const uint32_t dppCtrl = (base[1] + 0xb6) * 4;
        wr(dppCtrl, (rd(dppCtrl) & ~dpp_dto1) | head2DppCtrl);
        W(0x4fc, (R(0x4fc) & ~rn_hdmi::pstateForce) | head2Pstate);
        for (uint32_t i = 0; i < two_head_count; i++) W(two_head_first + i, head2Marks[i]);
    }
    if (head2 >= head2_pipe) {
        const uint32_t div = (base[1] + 0x6f) * 4;
        wr(div, (rd(div) & ~rate_div_mask) | head2RateDiv);
    }
    head2 = head2_off;
    head2Tmds = head2TxOn = head2ClockOn = false;
    cursor[1].attrsDone = false;
    if (!keepDesktop) desktopOff();
    dual.second = no_connector;
    traceKey("rednavi-trace-dual", "off: done");
    setProperty("dual-head", static_cast<uint64_t>(head2), 32);
}

// Property dual-picture-ask (root): 1 shows a colour pattern on DP-1 beside HDMI, 2 an image from VRAM (also straight after 1), 0 takes it away.
// WRITES to the card and sends DMCUB commands. Not a desktop: macOS does not know of this screen. Result in "dual-picture" (rn_dual::Picture, 0 is good).
IOReturn RedNaviProbe::dualPicture(uint32_t want, bool black) {
    using namespace rn_dual;
    uint32_t b2 = 0;
    if (!dualBoard(&b2)) return kIOReturnUnsupported;
    if (!want) {
        IOLockLock(modeLock);
        dualStop();
        IOLockUnlock(modeLock);
        return kIOReturnSuccess;
    }
    Picture result = picture_ok;
    IOLockLock(modeLock);
    uint32_t have = head2;
    const bool image = want == 2 && have != head2_plane && !stage.heads[1].on;      // a desktop has its own frames
    // HDMI as the second head comes from the hand-typed command, and with rednavi_dp_first from the desktop (black) too.
    const bool tmds = have == head2_off ? (dpActive ? !black || dpFirst : dualHdmi && dualPair(hpdSensed())) : head2Tmds;
    const bool kept = have == head2_off && stage.heads[1].on && headKeptPin >= 0;          // the cables may have changed since
    if (kept && !tmds && static_cast<int>(head2Pin()) != headKeptPin) result = picture_not_admitted;
    else if (!tmds && have == head2_off && !mode_ok(selMode) && hdmiFirst()) {     // a DisplayPort screen joins an HDMI one above 60 Hz: they have only run with that at 60
        if (hdmiFirstSetRate(60)) { dpFirstPublish(); if (cursor[0].have) cursorProgram(0, true); }
    }
    if (result != picture_ok) {}
    else if (!tmds && !mode_ok(selMode)) result = picture_mode;
    else if (want == 2 && !uclkLocked) result = picture_memory_clock;
    else if (image && !rn_stage::high_free(stage, scannedSurface())) result = picture_no_image;      // the image goes where surface 3 is
    IOLockUnlock(modeLock);
    if (result == picture_ok && image && !dualImage(black)) result = picture_no_image;
    if (result == picture_ok && have == head2_off && tmds) {
        IOLockLock(modeLock);
        if (head2 != head2_off || !dualHdmiAdmit() || (kept && static_cast<int>(head2Link.hpd) != headKeptPin)) result = picture_not_admitted;
        else {
            head2Tmds = true;
            if (!dpActive && !pairMode) { pairMode = true; pairKept = head2Mode; pairKeptCapture = head2Capture; }
            const rn_mode *const same = stage.heads[1].on ? hdmiRates[1].find(head2Mode.refresh_hz) : nullptr;      // macOS keeps the desktop: its picture comes back at its rate
            head2Use(same && same_timing(*same, head2Mode) ? head2Mode : mode_60, nullptr, true);
            head2Gone = 0;
            dual.second = head2Link.hpd == 2 ? hdmi_a3 : hdmi_a4;
            result = dualPipeOn();
        }
        IOLockUnlock(modeLock);
    } else if (result == picture_ok && have == head2_off) {
        IOLockLock(modeLock);
        if (pairMode && head2 == head2_off) { pairMode = false; head2Mode = pairKept; head2Capture = pairKeptCapture; }
        if (head2Capture == &hdmiValues.capture) head2Use(mode_60, nullptr, false);     // an HDMI timing is not one of this link's
        IOLockUnlock(modeLock);
        if (dualLink(true) != train_ok) result = picture_no_link;
        else {
            IOLockLock(modeLock);
            result = head2 == head2_link && !dualCancelled() ? dualPipeOn() : picture_gone;     // the lock was free: the primary may have needed the link gone
            IOLockUnlock(modeLock);
        }
    }
    if (result == picture_ok && want == 2 && have != head2_plane) {
        IOLockLock(modeLock);
        result = head2 == head2_pipe && !dualCancelled() ? dualPlaneOn() : picture_gone;
        IOLockUnlock(modeLock);
    }
    // What the monitor says: DPCD 205h bit 0, it receives a valid stream. Up to 1.5 s, with the lock free in between.
    uint8_t sink = 0;
    for (int i = 0; i < 15 && result == picture_ok && !(sink & 1u); i++) {
        IOSleep(100);
        IOLockLock(modeLock);
        if (head2 < head2_pipe || dualCancelled()) result = picture_gone;
        else if (head2Tmds) sink = 1;                                       // HDMI says nothing back: look at the screen
        else dpcdRead(head2Dp().aux, 0x205, &sink, 1);
        IOLockUnlock(modeLock);
    }
    if (result == picture_ok && !(sink & 1u)) result = picture_no_sync;
    IOLockLock(modeLock);
    have = head2;
    const uint32_t optc = have >= head2_pipe ? rd((b2 + 0x1ada) * 4) : 0, plane = have == head2_plane ? rd((b2 + 0x6cf) * 4) : 0;
    IOLockUnlock(modeLock);
    const char *const n[] = {"result", "head", "sink", "optc1", "hubp1", "at_ms"};
    const uint32_t v[] = {result, have, sink, optc, plane, rnUptimeMs()};
    rnPublish(this, "dual-picture", n, v, sizeof(v) / sizeof(v[0]));
    setProperty("dual-head", static_cast<uint64_t>(have), 32);
    return result == picture_ok ? kIOReturnSuccess : kIOReturnError;
}

// Property dual-read-ask = 1 (root): the sizes of the display buffers and the power state of the four planes, read once and published as "dual-read".
// "dual-admit" says whether a second head could run on them (rn_dual::Admit, 0 is yes). It starts nothing.
// Writes no register. The NVRAM variable rednavi-trace-dual names the register about to be read, so a hang leaves its name behind.
IOReturn RedNaviProbe::dualRead() {
    uint32_t base = 0;
    if (!dualBoard(&base)) return kIOReturnUnsupported;
    IOLockLock(modeLock);                                   // no mode set and no move to another connector meanwhile
    if (!hdmiPipe && !pipeReady) { IOLockUnlock(modeLock); return kIOReturnNotReady; }     // no lit pipe, so nothing says the display block is clocked
    uint32_t values[rn_dual::read_count] = {};
    const uint32_t count = rn_dual::read_once(values, [&](const rn_dual::ReadReg &r) {
        char step[40];
        snprintf(step, sizeof(step), "read %s", r.name);
        traceKey("rednavi-trace-dual", step);
        IOSleep(20);
    }, [&](uint32_t dword) { return rd((base + dword) * 4); });
    uint32_t marks[rn_dual::watermark_count] = {}, marksRead = 0;
    if (count == rn_dual::read_count) {
        traceKey("rednavi-trace-dual", "read watermarks");
        IOSleep(20);
        while (marksRead < rn_dual::watermark_count && (marks[marksRead] = rd((base + rn_dual::watermark_first + marksRead) * 4)) != 0xffffffffu) marksRead++;
    }
    const bool complete = marksRead == rn_dual::watermark_count;
    traceKey("rednavi-trace-dual", complete ? "read done" : "read stopped at 0xffffffff");
    IOLockUnlock(modeLock);
    setProperty("dual-watermarks", marks, marksRead * sizeof(marks[0]));       // little-endian dwords in register order
    const char *names[rn_dual::read_count];
    for (uint32_t i = 0; i < rn_dual::read_count; i++) names[i] = rn_dual::read_regs[i].name;
    removeProperty("dual-read");
    rnPublish(this, "dual-read", names, values, count);
    setProperty("dual-admit", static_cast<uint64_t>(count == rn_dual::read_count ? rn_dual::admit_second(values) : rn_dual::admit_dead_read), 32);
    return complete ? kIOReturnSuccess : kIOReturnNotResponding;
}

// From user space (IORegistryEntrySetCFProperties, tools/rn_probe_set.c), for tests. dp-dsc needs no privilege, as changing the display mode
// needs none. dp-clock-ask can stop the SMU until the next restart, so it is for root only.
IOReturn RedNaviProbe::setProperties(OSObject *properties) {
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    if (OSNumber *ask = d && d->getCount() == 1 ? OSDynamicCast(OSNumber, d->getObject("dp-clock-ask")) : nullptr) {
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
        if (ask->unsigned32BitValue() > 3) return kIOReturnBadArgument;
        dpClockAsk = ask->unsigned32BitValue();
        setProperty("dp-clock-ask", static_cast<uint64_t>(dpClockAsk), 32);
        return kIOReturnSuccess;
    }
    if (OSNumber *ask = d && d->getCount() == 1 ? OSDynamicCast(OSNumber, d->getObject("dual-read-ask")) : nullptr) {
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
        return ask->unsigned32BitValue() == 1 ? dualRead() : kIOReturnBadArgument;
    }
    if (OSNumber *ask = d && d->getCount() == 1 ? OSDynamicCast(OSNumber, d->getObject("dual-train-ask")) : nullptr) {
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
        return ask->unsigned32BitValue() == 1 ? dualTrain() : kIOReturnBadArgument;
    }
    if (OSNumber *ask = d && d->getCount() == 1 ? OSDynamicCast(OSNumber, d->getObject("dual-picture-ask")) : nullptr) {
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
        headAuto.want = false;                                               // a test by hand: the desktop does not come back by itself before dual-desktop-ask 1
        return ask->unsigned32BitValue() <= 2 ? dualPicture(ask->unsigned32BitValue()) : kIOReturnBadArgument;
    }
    if (OSNumber *ask = d && d->getCount() == 1 ? OSDynamicCast(OSNumber, d->getObject("dual-desktop-ask")) : nullptr) {
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
        return ask->unsigned32BitValue() <= 1 ? dualDesktop(ask->unsigned32BitValue() != 0) : kIOReturnBadArgument;
    }
    if (OSNumber *dsc = d && d->getCount() == 1 ? OSDynamicCast(OSNumber, d->getObject("dp-dsc")) : nullptr) {
        const uint32_t v = dsc->unsigned32BitValue();
        if ((v & 0xffu) != 8 && (v & 0xffu) != 10 && v) return kIOReturnBadArgument;
        if (v & ~0x1ffu) return kIOReturnBadArgument;
        dpDsc = v;                                                           // from the next mode change on
        setProperty("dp-dsc", static_cast<uint64_t>(v), 32);
        return kIOReturnSuccess;
    }
    if (OSString *fan = d && d->getCount() == 1 ? OSDynamicCast(OSString, d->getObject("fan")) : nullptr) {          // "read", "factory" or a curve (rn_fan::parse)
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
        return fanCommand(fan->getCStringNoCopy());
    }
    return kIOReturnUnsupported;
}

// The registers of the DisplayPort pipe in use as base:offset=value (DIG and DP registers under their DIG4/DP4 names). The
// transmitter must be on.
void RedNaviProbe::dpPublishRegs(const char *key) {
    uint32_t base[4] = {};
    for (uint32_t i = 0; i < 4; i++) if (!ipBase(kRNHwIdDmu, &base[i], i)) return;
    if (!dpClocked()) return;
    static const uint16_t kDig[] = {0x248b, 0x2491, 0x2492, 0x24b1, 0x24b2, 0x2508, 0x2509, 0x250a, 0x250b, 0x250c, 0x250d, 0x250e, 0x2510, 0x2511,
                                    0x2512, 0x2513, 0x2515, 0x2517, 0x2518, 0x251e, 0x254c, 0x254d, 0x254e, 0x254f, 0x2552};
    static const uint16_t kPipe[] = {0x1b2a, 0x1b2e, 0x1b2f, 0x1b41, 0x1b49, 0x1b85, 0x1aca, 0x1acb, 0x1acc, 0x1acf, 0x188c, 0x1841, 0x183f, 0x1840, 0x1845,
                                     0x05f3, 0x0647, 0x0649, 0x0643, 0x0644, 0x0645, 0x0646, 0x0629, 0x062a, 0x1b86, 0x1b87, 0x1b88, 0x052e, 0x04ba, 0x04bb};
    static const uint16_t kClk[] = {0x64, 0x6f, 0x80, 0x81, 0x82, 0x83, 0x99, 0xa4, 0xb6};
    static char text[1400];
    const uint8_t dig = dpNow().dig;
    size_t at = 0;
    const auto add = [&](uint32_t bank, uint32_t name, uint32_t d) {
        if (at < sizeof(text) - 24) at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "%u:%x=%x ", bank, name, rd((base[bank] + d) * 4)));
    };
    for (uint16_t d : kDig) add(2, d, rn_dig_off(d, dig));
    for (uint16_t d : kPipe) add(2, d, d);
    for (uint16_t d : kClk) add(1, d, d);
    setProperty(key, text);
}

// Before the display clock goes up for m. By default the SMU is only checked to be alive and its clocks and voltages are noted: dispclkRaise then
// changes the divider alone. On an RX 7700 XT the SMU stopped answering for good after DCFCLK, DPPCLK and DISPCLK minimums sent back to back with
// NumOfDisplays (the memory clock, which these modes keep at its top, holds the SoC voltage up meanwhile). dp-clock-ask (setProperties) turns
// messages on: bit 0 the deep sleep minimum of DCFCLK, bit 1 DPPCLK and DISPCLK, each waited for as Linux does. The record is in "disp-clock".
bool RedNaviProbe::dispclkFloor(const rn_mode &m) {
    uint32_t b1 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1)) return false;
    int changed = 0;
    const uint32_t before = rd((b1 + 0x64) * 4), wanted = rn_dispclk_register(before, &m, &changed);
    if (!changed) return true;
    const uint32_t mhz = rn_dispclk_khz(wanted) / 1000;
    if (!smuEnabled || !smuLock) { setProperty("disp-clock", "no SMU"); return false; }
    static char text[600];
    size_t at = static_cast<size_t>(snprintf(text, sizeof(text), "%u MHz, divider %x -> %x, ask %u: ", mhz, before, wanted, dpClockAsk));
    const auto room = [&] { return at < sizeof(text) - 110; };
    const auto send = [&](const char *what, uint32_t msg, uint32_t arg) {
        uint32_t resp = 0, got = 0;
        const int rc = rn_smu13_dal_send(&gpu, msg, arg, &got, &resp);
        if (room()) at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "%s rc %d/%x %x; ", what, rc, resp, got));
        return rc == 0;
    };
    const auto reached = [&](uint32_t bit) {                                 // the SMU has the clock at its minimum; Linux goes on after two seconds too
        uint32_t resp = 0, done = 0;
        int rc = 0;
        unsigned i = 0;
        for (; i < 500; i++) {
            rc = rn_smu13_dal_send(&gpu, DALSMC_MSG_ReturnHardMinStatus, 0, &done, &resp);
            if (rc || (done & bit)) break;
            IOSleep(1);
        }
        if (room()) at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "status rc %d/%x %x after %u; ", rc, resp, done, i));
        return rc == 0;
    };
    const auto look = [&](const char *when) {                                // also the test that the SMU answers
        rn_smu13_metrics x {};
        const int rc = rn_smu13_read_metrics(&gpu, 0x0C300000ull, &x);
        if (room()) at += static_cast<size_t>(rc ? snprintf(text + at, sizeof(text) - at, "%s: no metrics %d; ", when, rc)
                                                 : snprintf(text + at, sizeof(text) - at, "%s disp %u dpp %u dcf %u uclk %u fclk %u soc %u mV; ", when, x.currClock[8], x.currClock[9],
                                                            x.currClock[11], x.currClock[2], x.currClock[3], x.voltage[1]));
        return rc == 0;
    };
    IOLockLock(smuLock);
    bool ok = mhz <= 1950 && look("before");                                 // 1950: the limit Linux keeps on DCN 3.2
    if (ok && (dpClockAsk & 1u)) ok = send("dcf-sleep", DALSMC_MSG_SetMinDeepSleepDcfclk, rn_dp::deepSleepMhz(m));
    if (ok && (dpClockAsk & 2u) && mhz > dispMinMhz) {
        ok = send("dppclk", DALSMC_MSG_SetHardMinByFreq, (9u << 16) | mhz) && reached(2) &&
             send("dispclk", DALSMC_MSG_SetHardMinByFreq, (8u << 16) | mhz) && reached(1);
        if (ok) dispMinMhz = mhz;
    }
    if (ok && dpClockAsk) ok = look("after");
    IOLockUnlock(smuLock);
    snprintf(text + at, sizeof(text) - at, "%s", ok ? "go" : "refused");
    setProperty("disp-clock", text);
    IOLog("RedNavi: display clock %s\n", text);
    return ok;
}

// The symbol clock of the path's PHY runs. Without it an access to the path's DIG and DP registers can hang the machine.
bool RedNaviProbe::dpClocked() {
    uint32_t b1 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1)) return false;
    const uint32_t v = rd((b1 + 0xa0 + dpNow().phy_id) * 4);
    return v != 0xffffffffu && (v & 1u);
}

// Whether a mode can go out compressed: the numbers for it exist, the monitor decodes them and takes FEC, the DSC engine 0 has power
// (dcn32_dsc_pg_control). Nothing of the picture changes here. modeLock held.
bool RedNaviProbe::dscReady(const rn_mode &m, unsigned bpc) {
    uint32_t b1 = 0, b2 = 0;
    const char *why = nullptr;
    uint8_t caps[16] = {}, fec = 0;
    if (!board || !ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2)) return false;
    const auto R = [&](uint32_t d) { return rd((b2 + d) * 4); };
    const auto W = [&](uint32_t d, uint32_t v) { wr((b2 + d) * 4, v); };
    const uint32_t before = R(0x008a);                                       // DOMAIN16_PG_STATUS: 31:30 0 = on
    if (!rn_dsc::find(m.hactive, m.vactive, bpc)) why = "no numbers for this mode";
    else if (!dpcdRead(dpNow().aux, 0x60, caps, 16) || !dpcdRead(dpNow().aux, 0x90, &fec, 1)) why = "the monitor does not answer";
    else if (!rn_dsc::sinkOk(caps, fec, bpc)) why = "the monitor cannot";
    else if (before >> 30) {
        const uint32_t request = R(0x0095);                                  // DC_IP_REQUEST_CNTL
        W(0x0095, request | 1u);
        W(0x0089, R(0x0089) & ~(1u << 8));                                   // DOMAIN16_PG_CONFIG: power gate off
        for (int i = 0; i < 100 && (R(0x008a) >> 30); i++) IOSleep(1);
        W(0x0095, request);
        if (R(0x008a) >> 30) why = "the engine has no power";
    }
    // DSCCLK is a third of the display clock unless its DTO is on, which a firmware uses to stop it: the engine's registers would then hang the
    // bus (dccg31_disable_dscclk, dccg31_enable_dscclk).
    const uint32_t dto = rd((b1 + 0xa7) * 4), phase = rd((b1 + 0x6c) * 4);
    // dp-dsc bit 8 turns it on at full rate instead, in case the clock without it is not the display clock's.
    if (!why && (dpDsc & 0x100u)) {
        wr((b1 + 0x6c) * 4, 0x00010001u);
        wr((b1 + 0xa7) * 4, dto | 1u);
        IOSleep(1);
        dscDto = true;
    } else if (!why && (dto & 1u) && (dscDto || !(phase & 0xffu))) {
        dscDto = false;
        wr((b1 + 0x6c) * 4, 0);
        wr((b1 + 0xa7) * 4, dto & ~1u);
        IOSleep(1);
        if (rd((b1 + 0xa7) * 4) & 1u) why = "the engine has no clock";
    }
    char note[160];
    snprintf(note, sizeof(note), "%s; %u bits, sink %02x %02x fec %02x, power %x -> %x, clock dto %x %x", why ? why : "ready", bpc, caps[0], caps[1], fec, before, R(0x008a), dto, phase);
    setProperty("dsc-ready", note);
    IOLog("RedNavi: DSC %s\n", note);
    return !why;
}

// The DSC engine 0 behind output formatter 0, and the timing generator told what comes out of it (dsc2_set_config, dsc2_enable, optc3_set_dsc_config).
// While the timing generator is stopped.
void RedNaviProbe::dscPipe(const rn_dsc::Setup &d, const rn_mode &m) {
    uint32_t b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return;
    const auto R = [&](uint32_t o) { return rd((b2 + o) * 4); };
    const auto W = [&](uint32_t o, uint32_t v) { wr((b2 + o) * 4, v); };
    dscLive = true;
    for (const rn_dsc::Reg &x : d.regs) W(x.offset, x.value);
    W(0x3000, R(0x3000) | 1u);                                               // DSC_TOP_CONTROL: clock
    W(0x1a64, (R(0x1a64) & ~0x71u) | 1u);                                    // DSCRM_DSC_FORWARD_CONFIG: from output formatter 0
    W(0x1acd, d.bytesPerPixel);
    W(0x1ace, (R(0x1ace) & 0xffffu) | (static_cast<uint32_t>(d.sliceWidth) << 16));
    W(0x1acc, (R(0x1acc) & ~0x33u) | 0x10u);                                 // OPTC_DATA_FORMAT_CONTROL: DSC, 4:4:4
    W(0x1b38, R(0x1b38) & ~(1u << 8));                                       // OTG_V_SYNC_MODE
    W(0x0646, rn_dsc::dstAfterScaler(d, m.hactive, m.htotal, m.pclk_khz));   // the plane has to be that much earlier
}

// The monitor's decoder and the picture parameter set in every frame (dp_set_dsc_on_rx, enc3_dp_set_dsc_pps_info_packet, vpg3_update_generic_info_packet).
// The timing generator runs, the FIFOs of the stream encoder and the video do not yet.
void RedNaviProbe::dscStream(const rn_dsc::Setup &d) {
    uint32_t b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return;
    const uint8_t dig = dpNow().dig;
    const auto R = [&](uint32_t o) { return rd((b2 + rn_dig_off(o, dig)) * 4); };
    const auto W = [&](uint32_t o, uint32_t v) { wr((b2 + rn_dig_off(o, dig)) * 4, v); };
    uint8_t on = 1;
    dscSink = true;
    for (int i = 0; i < 5 && !dpcdWrite(dpNow().aux, 0x160, &on, 1); i++) IOSleep(2);
    W(0x2553, R(0x2553) | (1u << 28));                                       // DP_SEC_CNTL2: generic packets 11 to 14 are one PPS
    W(0x24b0, R(0x24b0) | 1u);                                               // AFMT_CNTL: clock
    for (uint32_t i = 0; i < 4; i++) {
        for (int k = 0; k < 50 && (R(0x246c) & 2u); k++) IODelay(10);        // VPG_GENERIC_STATUS: conflict
        W(0x246c, R(0x246c) | (1u << 4));
        W(0x2468, (R(0x2468) & ~0xffu) | ((11 + i) * 9));
        W(0x2469, 0x007f1000u);                                              // header: 0, 10h (PPS), 127, 0
        for (uint32_t k = 0; k < 8; k++) {
            const uint8_t *const b = d.pps + i * 32 + k * 4;
            W(0x2469, b[0] | (static_cast<uint32_t>(b[1]) << 8) | (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24));
        }
        W(0x246b, R(0x246b) | (0x800u << i));                                // VPG_GSP_IMMEDIATE_UPDATE_CTRL
    }
    W(0x2561, (R(0x2561) & 0xffffu) | (2u << 16));                           // DP_GSP11_CNTL: sent on line 2
    dscVbid = R(0x255a);
    W(0x255a, (dscVbid & 0x7fffu) | (3u << 16));                             // DP_MSA_VBID_MISC: "compressed" flag from line 3
    W(0x2561, R(0x2561) | (1u << 4));
    W(0x252b, R(0x252b) | 1u);                                               // DP_SEC_CNTL: secondary data
}

// The monitor goes back to uncompressed video. It may keep the setting over a reset of the machine and then show nothing of the firmware's picture.
void RedNaviProbe::dscSinkOff() {
    if (!dscSink || !board) return;
    uint8_t off = 0;
    for (int i = 0; i < 5; i++) {
        if (dpcdWrite(dpNow().aux, 0x160, &off, 1)) { dscSink = false; return; }
        IOSleep(2);
    }
}

// Takes the engine out of the pipe (link_set_dsc_on_stream, off). The video and the timing generator are stopped.
void RedNaviProbe::dscStop() {
    uint32_t b2 = 0;
    if (!dscLive || !ipBase(kRNHwIdDmu, &b2, 2)) return;
    const auto R = [&](uint32_t o) { return rd((b2 + o) * 4); };
    const auto W = [&](uint32_t o, uint32_t v) { wr((b2 + o) * 4, v); };
    if (dpClocked()) {
        const uint8_t dig = dpNow().dig;
        const auto off = [&](uint32_t o, uint32_t bits) { W(rn_dig_off(o, dig), R(rn_dig_off(o, dig)) & ~bits); };
        off(0x2552, 1u);
        off(0x2561, 1u << 4);
        off(0x252b, 1u);
        off(0x2553, 1u << 28);
        W(rn_dig_off(0x255a, dig), dscVbid);
        off(0x2517, 1u << 4);                                                // DP_DPHY_CNTL: FEC off, then not ready
        IODelay(100);
        off(0x2517, 1u << 5);
    }
    W(0x1acc, R(0x1acc) & ~0x30u);
    W(0x1acd, 0);
    W(0x1ace, R(0x1ace) & 0xffffu);
    W(0x1a64, R(0x1a64) & ~1u);
    IOSleep(1);
    W(0x3000, R(0x3000) & ~1u);
    dscLive = false;
}

// "dp-dsc-regs": the registers of the engine and of the compressed stream, base:offset=value with the DP4/DIG4 names, and what the monitor says:
// DPCD 120h (FEC), 160h (DSC), 205h (stream), 280h (bit 0: it saw FEC start). 1:6c, 1:a7, 1:74 and 1:7c are the DSC clock and the clock gates.
void RedNaviProbe::dscPublish() {
    uint32_t base[4] = {};
    for (uint32_t i = 0; i < 4; i++) if (!ipBase(kRNHwIdDmu, &base[i], i)) return;
    if (!dpClocked()) return;
    static const uint16_t kDig[] = {0x24b0, 0x2468, 0x246b, 0x246c, 0x246d, 0x2517, 0x252b, 0x2552, 0x2553, 0x255a, 0x2561};
    static const uint16_t kPipe[] = {0x0089, 0x008a, 0x0095, 0x1a64, 0x1acc, 0x1acd, 0x1ace, 0x1aca, 0x0646, 0x1b38, 0x1b9e};
    static const uint16_t kEngine[] = {0x3000, 0x3005, 0x3006, 0x300a, 0x300b, 0x300c, 0x300d, 0x300e, 0x3024, 0x3025};
    static const uint16_t kClk[] = {0x64, 0x6c, 0x74, 0x7c, 0xa7};
    static char text[900];
    size_t at = 0;
    const auto add = [&](uint32_t bank, uint32_t name, uint32_t d) {
        if (at < sizeof(text) - 24) at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "%u:%x=%x ", bank, name, rd((base[bank] + d) * 4)));
    };
    for (uint16_t d : kDig) add(2, d, rn_dig_off(d, dpNow().dig));
    for (uint16_t d : kPipe) add(2, d, d);
    if (dscLive) for (uint16_t d : kEngine) add(2, d, d);
    for (uint16_t d : kClk) add(1, d, d);
    static const uint16_t kSink[] = {0x120, 0x160, 0x205, 0x280};
    for (uint16_t d : kSink) {
        uint8_t v = 0;
        const bool ok = dpcdRead(dpNow().aux, d, &v, 1);
        if (at < sizeof(text) - 24) at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, ok ? "sink:%x=%02x " : "sink:%x=? ", d, v));
    }
    setProperty("dp-dsc-regs", text);
}

// The machine is switched off or restarted: the video stops and the monitor is told to expect uncompressed video again.
IOReturn RedNaviProbe::powerChange(void *target, void *, UInt32 message, IOService *, void *, vm_size_t) {
    if (message != kIOMessageSystemWillPowerOff && message != kIOMessageSystemWillRestart) return kIOReturnUnsupported;
    RedNaviProbe *const me = static_cast<RedNaviProbe *>(target);
    me->fanEnd();
    uint32_t b2 = 0;
    me->headAuto.want = false;                              // also a start under way ends there
    if (!me->modeLock || (!me->dscSink && !me->head2 && !me->headStarting) || !me->ipBase(kRNHwIdDmu, &b2, 2)) return kIOReturnSuccess;
    for (int i = 0; i < 200 && me->headStarting; i++) IOSleep(5);
    bool locked = false;
    for (int i = 0; i < 200 && !(locked = IOLockTryLock(me->modeLock)); i++) IOSleep(5);
    if (locked) me->dualStop();                             // the firmware of the next boot finds one screen lit, not two
    if (!me->dscSink) { if (locked) IOLockUnlock(me->modeLock); return kIOReturnSuccess; }
    if (me->dpClocked()) {
        const uint32_t video = (b2 + rn_dig_off(0x250c, me->dpNow().dig)) * 4;
        me->wr(video, me->rd(video) & ~1u);
        for (int i = 0; i < 50 && (me->rd(video) & (1u << 16)); i++) IOSleep(1);
    }
    me->dscSinkOff();
    if (locked) IOLockUnlock(me->modeLock);
    return kIOReturnSuccess;
}

// The cards, for the driver of another PCI function of the same card (kern_audio.cpp). A card is used with the lock held, so displayRemove, the first thing
// stop() does, waits for the last user. Order of the locks: this one, then modeLock.
static struct Displays {
    IOLock *lock;
    RedNaviProbe *card[4];
    Displays() : lock(IOLockAlloc()), card() {}
    ~Displays() { if (lock) IOLockFree(lock); }
} displays;

void RedNaviProbe::displayAdd() {
    if (!displays.lock || !modeLock) return;
    IOLockLock(displays.lock);
    for (RedNaviProbe *&c : displays.card) if (!c) { c = this; break; }
    IOLockUnlock(displays.lock);
}

void RedNaviProbe::displayRemove() {
    if (!displays.lock) return;
    IOLockLock(displays.lock);
    for (RedNaviProbe *&c : displays.card) if (c == this) c = nullptr;
    IOLockUnlock(displays.lock);
}

// displays.lock held. The functions of one PCI device have the same bridge and the same device number.
RedNaviProbe *RedNaviProbe::displayOf(IOPCIDevice *function) {
    for (RedNaviProbe *c : displays.card)
        if (c && c->pci && function && c->pci->getProvider() == function->getProvider() && c->pci->getDeviceNumber() == function->getDeviceNumber()) return c;
    return nullptr;
}

rn_audio::Sink RedNaviProbe::audioSink() {
    rn_audio::Sink s {};
    if (OSObject *o = copyProperty("edid")) {
        if (OSData *e = OSDynamicCast(OSData, o)) s = rn_audio::sink(static_cast<const uint8_t *>(e->getBytesNoCopy()), e->getLength());
        o->release();
    }
    return s;
}

// Sound of the audio endpoint 0 in the DisplayPort stream, modeLock held, with the link up. The order of Linux: dce_aud_hw_init, dce_aud_az_configure,
// dce_aud_wall_dto_setup, afmt3_se_audio_setup, dce_aud_az_enable, enc1_se_dp_audio_enable, afmt3_audio_mute_control. The picture's registers are not
// touched; DP_SEC_CNTL is shared with the parameter packet of DSC, so its bit 0 stays when that is on.
void RedNaviProbe::audioPipe(bool on) {
    uint32_t b1 = 0, b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2) || !dpClocked()) { audioLive = false; return; }
    const uint8_t dig = dpNow().dig;
    const auto R = [&](uint32_t o) { return rd((b2 + o) * 4); };
    const auto W = [&](uint32_t o, uint32_t v) { wr((b2 + o) * 4, v); };
    const auto D = [&](uint32_t o, uint32_t clear, uint32_t set) { W(rn_dig_off(o, dig), (R(rn_dig_off(o, dig)) & ~clear) | set); };
    const auto azR = [&](uint32_t i) { W(0x0386, i); return R(0x0387); };
    const auto azW = [&](uint32_t i, uint32_t v) { W(0x0386, i); W(0x0387, v); };
    if (!on) {
        if (!audioLive) return;
        D(0x2482, 1u, 0);                                                    // no samples
        D(0x252b, 0x11110u, 0);
        if (!(R(rn_dig_off(0x252b, dig)) & ~1u)) D(0x252b, 1u, 0);
        D(0x24b0, 1u, 0);
        audioLive = false;
        return;
    }
    const rn_audio::Sink s = audioSink();
    if (!s.channels) return;
    // Endpoint: its clock kept on while it is written, capabilities, the monitor's formats.
    azW(0x54, azR(0x54) | 1u);
    W(0x040b, (R(0x040b) & ~0xfffu) | 0x70u);
    W(0x040d, R(0x040d) | 0xc0000000u);
    azW(0x25, (azR(0x25) & ~(0x7fu | (3u << 16) | (1u << 18))) | 1u | (1u << 17));     // front left and right, DisplayPort
    azW(0x28, rn_audio::descriptor(s));
    for (uint32_t i = 1; i < 14; i++) if (i != 8 && i != 12) azW(0x28 + i, 0);          // no compressed formats
    // 24 MHz from the 716.67 MHz reference: DTO1.
    const uint32_t src = (b1 + 0xab) * 4;
    wr(src, (rd(src) & ~(7u << 4)) | (1u << 4));
    wr((b1 + 0xaf) * 4, 0x006d5ac4u);
    wr((b1 + 0xae) * 4, 0x0003a980u);
    wr(src, rd(src) | (1u << 20));
    // Endpoint 0 to this stream encoder, two channels.
    W(rn_dig_off(0x2485, dig), 0);
    D(0x2475, 0xff00u, 0x0300u);
    D(0x2487, 0x30u, 0);
    azW(0x54, azR(0x54) | 1u | (1u << 31));
    azW(0x54, azR(0x54) & ~1u);
    // Audio packets.
    D(0x24b0, 0, 1u);
    D(0x2482, 0, 1u << 26);
    D(0x2475, (1u << 28) | 1u, 0);
    D(0x2483, 0, 1u << 7);
    D(0x2478, 3u << 28, 0);
    W(rn_dig_off(0x2531, dig), 0x8000);
    W(rn_dig_off(0x2535, dig), 1);
    D(0x252b, 0, 1u << 4);
    D(0x252b, 0, (1u << 8) | (1u << 12));
    D(0x252b, 0, 1u);
    D(0x2482, 0, 1u);
    audioLive = true;
}

bool rn_audio_display(IOPCIDevice *audio, bool on) {
    if (!displays.lock) return false;
    bool ok = false;
    IOLockLock(displays.lock);
    if (RedNaviProbe *const p = RedNaviProbe::displayOf(audio)) {
        IOLockLock(p->modeLock);
        if (p->dpActive && !p->liveSwitch) p->audioPipe(on);
        ok = p->audioLive == on;
        p->audioWant = on && ok;
        IOLockUnlock(p->modeLock);
    }
    IOLockUnlock(displays.lock);
    return ok;
}

bool rn_audio_display_live(IOPCIDevice *audio) {
    if (!displays.lock) return false;
    IOLockLock(displays.lock);
    RedNaviProbe *const p = RedNaviProbe::displayOf(audio);
    const bool live = p && p->audioLive;
    IOLockUnlock(displays.lock);
    return live;
}

rn_audio::Sink rn_audio_display_sink(IOPCIDevice *audio) {
    rn_audio::Sink s {};
    if (!displays.lock) return s;
    IOLockLock(displays.lock);
    RedNaviProbe *const p = RedNaviProbe::displayOf(audio);
    if (p && p->dpActive) s = p->audioSink();
    IOLockUnlock(displays.lock);
    return s;
}

// The registers audioPipe uses: base index 2 below 10000h (the stream encoder's by their DIG4 offsets), base index 1 from there on.
bool RedNaviProbe::audioReg(uint32_t which, uint32_t *off) {
    static const uint32_t kAllowed[] = {0x03c2, 0x03c3, 0x03ee, 0x040b, 0x040d, 0x2475, 0x2478, 0x247b, 0x2481, 0x2482, 0x2483, 0x2485, 0x2487, 0x24b0,
        0x252b, 0x2531, 0x2532, 0x2533, 0x2534, 0x2535, 0x2536, 0x100ab, 0x100ac, 0x100ad, 0x100ae, 0x100af};
    for (uint32_t a : kAllowed) {
        uint32_t b = 0;
        if (a != which) continue;
        if (!ipBase(kRNHwIdDmu, &b, a >> 16 ? 1 : 2)) return false;
        *off = (b + (a >> 16 ? a & 0xffffu : a >= 0x2475 ? rn_dig_off(a, dpNow().dig) : a)) * 4;
        return true;
    }
    return false;
}

// For finding faults without a restart, administrators only (kern_audio.cpp). 20000h + n: register n of the endpoint.
bool rn_audio_display_register(IOPCIDevice *audio, uint32_t which, uint32_t *value, bool write) {
    if (!displays.lock) return false;
    IOLockLock(displays.lock);
    RedNaviProbe *const p = RedNaviProbe::displayOf(audio);
    uint32_t b2 = 0, off = 0;
    if (!p || !p->ipBase(kRNHwIdDmu, &b2, 2)) { IOLockUnlock(displays.lock); return false; }
    IOLockLock(p->modeLock);
    bool ok = p->dpActive && !p->liveSwitch && p->dpClocked();
    if (ok && which >= 0x20000 && which < 0x20070) {
        p->wr((b2 + 0x0386) * 4, which & 0xffu);
        off = (b2 + 0x0387) * 4;
    } else ok = ok && p->audioReg(which, &off);
    if (ok && write) p->wr(off, *value);
    else if (ok) *value = p->rd(off);
    IOLockUnlock(p->modeLock);
    IOLockUnlock(displays.lock);
    return ok;
}

// modeLock is held for this one request, so a page flip or a mode change waits for one of them and not for a slow monitor.
rn::Result<rn_ddc::Reply> rn_display_ddc(IOService &probe, uint8_t code, rn::Span<uint8_t> data) {
    RedNaviProbe *const p = OSDynamicCast(RedNaviProbe, &probe);
    if (!p || !p->modeLock) return rn::Err{kIOReturnNoDevice};
    IOLockLock(p->modeLock);
    const rn::Defer unlock([p] { IOLockUnlock(p->modeLock); });
    if (!p->dpActive || p->liveSwitch) return rn::Err{kIOReturnNoDevice};
    uint32_t status = 0, reply = 0;
    p->auxTransfer(p->dpNow().aux, code, rn_ddc::kAddress, data.data(), static_cast<uint32_t>(data.size()), &status, &reply);
    const uint32_t count = (status >> 24) & 0x1fu;                           // bytes of the reply, its code included
    if (reply > 0xfu || !count) return rn_ddc::Reply {rn_ddc::kNone, 0};
    return rn_ddc::Reply {static_cast<uint8_t>(reply), count - 1};
}

// The slider of macOS for the monitor on DisplayPort: the HID device, and its container ID in the EDID that the framebuffer passes on (fb-edid; edid stays as the monitor gave it).
// Before the probe is registered, because the framebuffer reads the EDID once.
rn::Result<void> RedNaviProbe::monitorStart() {
    const auto property = rn::Ref<OSObject>::adopt(copyProperty("edid"));
    const OSData *const edid = OSDynamicCast(OSData, property.get());
    if (!edid) return rn::Err{kIOReturnNoDevice};
    const rn::Span<const uint8_t> own(static_cast<const uint8_t *>(edid->getBytesNoCopy()), edid->getLength());
    auto room = rn::Buffer<uint8_t>::make(own.size() + rn_monitor::kBlock);
    if (!room) return rn::Err{room.error()};
    const rn::Span<uint8_t> longer = room.value().span();
    const auto display = rn_monitor::addContainer(own, longer);
    if (!display) return rn::Err{display.error()};
    const auto data = rn::Ref<OSData>::adopt(OSData::withBytes(longer.data(), static_cast<unsigned>(longer.size())));
    if (!data) return rn::Err{kIOReturnNoMemory};
    if (const auto r = rn_monitor_start(*this, display.value(), edidInfo.name); !r) return r;
    setProperty("fb-edid", data.get());
    return {};
}

// Takes the DisplayPort link down and trains it again at selRate, for a mode change: stream and timing generator stopped,
// modeLock held. Same tries as dpProbe, but the transmitter goes off before the first one too, since the link is up. False when
// no try locked all lanes; dpClocked() then tells whether the DIG registers may still be touched.
bool RedNaviProbe::dpRelink() {
    uint32_t b2 = 0;
    if (!board || !ipBase(kRNHwIdDmu, &b2, 2)) return false;
    const struct rn_dp_path &dp = dpNow();
    uint8_t lane[3] = {};
    uint32_t tries = 0;
    bool trained = false;
    while (!trained && tries < 4) {
        dpStep("dp relink: transmitter off");
        if (!dpTx(0, 0, dp.lanes, 0)) break;
        IOSleep(tries++ ? 500 : 50);
        if ((rd((b2 + 0x1f14 + (dp.hpd_sel - 1) * 8) * 4) & 0x12) != 0x12) break;     // DC_HPDn_INT_STATUS: the monitor is gone
        dpTrain(true);
        memset(lane, 0, sizeof(lane));
        dpcdRead(dp.aux, 0x202, lane, 3);
        trained = rn_dp::lanesHave(lane, dpLanes, 7) && (lane[2] & 1);
    }
    char note[96];
    snprintf(note, sizeof(note), "relink %u: %02x %02x %02x rate %x tries %u clock %u", trained, lane[0], lane[1], lane[2], selRate, tries, dpClocked());
    setProperty("dp-relink", note);
    IOLog("RedNavi: DP %s\n", note);
    return trained;
}

// Moves the lit pipe (OTG0 and its plane, untouched) from the HDMI encoders to DIG4/DP4, whose link is trained. The
// clock, timing generator, formatter and stream values are those of the Linux replay table, which the DisplayPort boot
// path runs; the timing is the one the HDMI path computes for the plane. The stream order is that of the Linux trace.
// modeLock held. Seen on hardware: picture on DisplayPort at 1920x1080@144, twice in one boot.
// modeSet: selMode is new to the pipe, all of its timing is written. arriving: with it, the pipe is still HDMI's and the link was trained
// just now, so nothing is trained again and what HDMI had is kept. That pair has never run on hardware.
bool RedNaviProbe::dpEnter(bool modeSet, bool arriving) {
    const bool running = modeSet && !arriving;              // the pipe is DisplayPort's already
    uint32_t base[4] = {};
    for (uint32_t i = 0; i < 4; i++) if (!ipBase(kRNHwIdDmu, &base[i], i)) return false;
    if (!hdmiModeset || !board || !board->replay) return false;
    const uint32_t b2 = base[2];
    const auto R = [&](uint32_t d) { return rd((b2 + d) * 4); };
    const auto W = [&](uint32_t d, uint32_t v) { wr((b2 + d) * 4, v); };
    const auto waitFor = [&](const char *what, uint32_t d, uint32_t mask, uint32_t want, unsigned ms) { return settle(what, (b2 + d) * 4, mask, want, ms); };
    if (!modeSet)                                           // the cable moved here: the table's own format, or 8 bits when that does not fit the link
        dpTry = {static_cast<uint8_t>(selRate), static_cast<uint8_t>(rn_dp::fits(selMode, selRate, 10, dpLanes) ? 10 : 8), false};
    const rn_mode m = selMode;
    rn_hdmi::PipeRegs r = rn_hdmi::computeRegs(hdmiBase, m);
    uint32_t prefetch = dpPrefetchBase;
    if (modeSet && dpPrefetchBase) rn_dp::keepStartupTime(r, hdmiBase, m, dpPrefetchBase, &prefetch);
    const rn_mode_ctx ctx = {&m, selPitch, 4};
    const rn_dsc::Setup *const dsc = modeSet && dpTry.dsc ? rn_dsc::find(m.hactive, m.vactive, dpTry.bpc) : nullptr;
    const uint8_t dig = dpNow().dig;
    const uint32_t fifoReg = rn_dig_off(0x2491, dig), vidReg = rn_dig_off(0x250c, dig), steerReg = rn_dig_off(0x250d, dig);
    static uint8_t cmd[64];
    liveSwitch = true;                                      // no page flips while the pipe is down
    dpSinkSync = false;
    bool relinked = true;
    if (running && dpClocked()) {                           // a mode change: the stream stops, then the link is trained again
        audioPipe(false);
        dpStep("dp stream: video off");
        W(vidReg, R(vidReg) & ~1u);
        waitFor("dp video off", vidReg, 1u << 16, 0, 200);
        dscSinkOff();
    }
    dpStep("dp stream: blank");
    const uint32_t hubp = R(0x05f3) & 0x0b00f7f1u & ~((1u << 0) | (1u << 12));
    W(0x05f3, hubp | 1u);
    waitFor("dp blank", 0x05f3, (1u << 1) | (1u << 3), (1u << 1) | (1u << 3), 100);
    dpStep("dp stream: timing generator off");
    const uint32_t otg = R(0x1b41) & 0x00007300u, vtg = R(0x052e);
    W(0x1b41, otg | (3u << 8));
    W(0x052e, vtg & ~rn_hdmi::kVtgEnable);
    waitFor("dp OTG_BUSY", 0x1b85, 1u << 16, 0, 400);
    if (dscLive) { dpStep("dp stream: DSC off"); dscStop(); }
    if (running) {
        if (dpClocked()) W(fifoReg, R(fifoReg) & ~1u);
        // Every DisplayPort picture seen on hardware came right after a training. On an RX 7700 XT whose link was the firmware's,
        // restarting only the stream left the lanes trained but the monitor without a valid stream (DPCD 205h = 0).
        relinked = dpRelink();
        if (!dpClocked()) {                                 // no transmitter: the stream encoder must not be touched
            dpStep("dp stream: no symbol clock");
            liveSwitch = false;
            return false;
        }
    }
    if (!hdmiRelink) {                                      // else they are apart already (DisplayPort to DisplayPort)
    dpStep("dp stream: HDMI encoders off");
    const uint32_t oldBe = 0x20b1 + hdmiLink.phy * 0x100, oldFifo = 0x2091 + hdmiLink.fe * 0x100;
    W(oldFifo, R(oldFifo) & ~1u);
    W(oldBe, R(oldBe) & ~((7u << 28) | (0x7fu << 8)));
    hdmiRelink = true;
    dpStep("dp stream: HDMI link off");
    rn_hdmi::transmitterCmd(cmd, hdmiLink, false, 0);
    if (!hdmiCmd(cmd)) missed("dp: HDMI transmitter off, no answer from the DMCUB", dmubTimeouts);
    dpStep("dp stream: HDMI pixel clock off");
    rn_hdmi::pixelClockOffCmd(cmd, hdmiLink);
    if (!hdmiCmd(cmd)) missed("dp: HDMI pixel clock off, no answer from the DMCUB", dmubTimeouts);
    }
    // Groups 1 to 4: clocks (not SYMCLKx_CLOCK_ENABLE, which the DMCUB owns), timing generator, output formatter.
    dpStep("dp stream: clocks and timing generator");
    if (!running) dpSavedCount = 0;                         // a mode change keeps what HDMI had
    const auto table = [&](uint32_t first, uint32_t last, bool save) {
        for (uint32_t i = 0; i < board->replay_count; i++) {
            const RNReplayReg &e = board->replay[i];
            if (e.group < first || e.group > last || (e.baseIdx == 1 && e.dword >= 0xa0 && e.dword <= 0xa4)) continue;
            // The stream encoder and DP registers of the table (DIG4 on the RX 7800 XT, DIG0 on the RX 7700 XT) move to the path's DIG instance.
            const uint32_t dig4 = e.baseIdx == 2 ? rn_dig4_off(e.dword) : 0;
            const uint32_t off = (base[e.baseIdx] + (dig4 ? rn_dig_off(dig4, dig) : e.dword)) * 4;
            if (save && dpSavedCount < sizeof(dpSaved) / sizeof(dpSaved[0])) dpSaved[dpSavedCount++] = {off, rd(off)};
            uint32_t v = e.value;
            rn_mode_register(e.name, e.value, &ctx, &v);
            if (dig4 == 0x24b1)                    // DIG_BE_CNTL: the path's hot plug pin and stream encoder
                v = (v & ~((7u << 28) | (0x7fu << 8))) | (static_cast<uint32_t>(dpNow().hpd_sel - 1) << 28) | (1u << (8 + dig));
            wr(off, v);
        }
    };
    table(1, 4, !running);
    if (modeSet) {
        dispclkRaise(m);
        // A DPP clock divided further than the display clock (DPPCLK_DTO_CTRL bit 0, phase below modulo) would not follow it: full rate, Linux's value.
        if (rd((base[1] + 0xb6) * 4) & 1u) wr((base[1] + 0x99) * 4, 0x00ff00ffu);
        pipeTiming(r);
        if (dpPrefetchBase) W(0x0647, prefetch);
        if (dsc) { dpStep("dp stream: DSC engine"); dscPipe(*dsc, m); }
    } else {
        const uint32_t regsOtg[][2] = {{0x1b2a, r.hTotal}, {0x1b2b, r.hBlank}, {0x1b2c, r.hSync}, {0x1b2d, r.hSyncCntl},
            {0x1b2f, r.vTotal}, {0x1b36, r.vBlank}, {0x1b37, r.vSync}, {0x1b38, r.vSyncCntl},
            {0x1b86, r.vStartup}, {0x1b87, r.vUpdate}, {0x1b88, r.vReady}};
        for (const auto &x : regsOtg) W(x[0], x[1]);
    }
    dpStep("dp stream: stream encoder registers");
    table(6, 6, false);
    // The pixel format of this stream over the table's (10 bits, two pixels a cycle). MISC1 is 0 on every board: the RX 7700 XT capture
    // has bit 6 set, "the colour format is in a VSC packet", which Linux sent and this driver does not; the monitor showed nothing.
    const rn_dp::Format f = rn_dp::format(m, dpTry.bpc, dpTry.onePixel);
    wr((base[1] + 0x81) * 4, f.dtoPhase);
    wr((base[1] + 0x6f) * 4, (rd((base[1] + 0x6f) * 4) & ~7u) | f.rateDiv);
    W(0x183f, f.dynExp);
    W(0x1840, f.fmtControl);
    W(0x1841, f.fmtDepth);
    W(rn_dig_off(0x2509, dig), f.pixelFormat);
    W(rn_dig_off(0x250a, dig), f.msa);
    W(rn_dig_off(0x250e, dig), 0);
    W(rn_dig_off(0x2510, dig), f.vidTiming);
    W(fifoReg, (R(fifoReg) & 0xffu & ~3u) | f.fifoMode);
    W(rn_dig_off(0x2512, dig), static_cast<uint32_t>(static_cast<uint64_t>(m.pclk_khz) * 0x8000 / (selRate * 27000)));   // DP_VID_M
    if (dsc) W(rn_dig_off(0x2552, dig), 1);                 // DP_DSC_CNTL, before anything runs through the encoder
    dpStep("dp stream: timing generator on");
    W(0x052e, r.vtgControl | rn_hdmi::kVtgEnable);
    W(0x1b41, otg | 1u);
    const bool otgOn = waitFor("dp OTG on", 0x1b41, 1u << 16, 1u << 16, 400);
    const auto resetFifo = [&]() {
        const uint32_t fifo = R(fifoReg) & 0x1ffu & ~2u;
        W(fifoReg, fifo | 2u);
        waitFor("dp FIFO in reset", fifoReg, 1u << 20, 1u << 20, 20);
        W(fifoReg, fifo & ~1u);
        waitFor("dp FIFO out of reset", fifoReg, 1u << 20, 0, 20);
        W(fifoReg, fifo | 1u);
    };
    if (dsc) { dpStep("dp stream: DSC parameters"); dscStream(*dsc); }
    dpStep("dp stream: FIFO");
    resetFifo();
    W(vidReg, 0x00100200u);
    W(steerReg, 0x3f000001u);
    W(steerReg, 0x3f000000u);
    resetFifo();
    if (!dsc) dscSinkOff();                                 // had the monitor not answered before the training
    dpStep("dp stream: enable");
    if (dsc) {
        // enc32_stream_encoder_dp_unblank: both FIFOs are emptied right before the video starts, with everything else in place. With the encoder switched
        // to DSC after that, the video did not start in two of four tries on an RX 7700 XT (DP_VID_STREAM_STATUS stayed 0).
        unsigned starts = 0;
        bool up = false;
        while (!up && starts < 5) {
            starts++;
            W(vidReg, 0x00100200u);
            waitFor("dsc video off", vidReg, 1u << 16, 0, 100);
            W(steerReg, 0x3f000001u);
            IODelay(10);
            W(steerReg, 0x3f000000u);
            resetFifo();
            IODelay(100);
            W(vidReg, 0x00100201u);
            up = waitFor("dsc video on", vidReg, 1u << 16, 1u << 16, 200);
        }
        setProperty("dsc-starts", static_cast<uint64_t>(up ? starts : 100 + starts), 32);    // 1: at once, over 100: never
    } else {
        W(vidReg, 0x00100201u);
    }
    IOSleep(20);
    dpStep("dp stream: unblank");
    W(0x05f3, hubp | (1u << 31));
    IOSleep(50);
    const uint32_t first = R(0x1b4c);
    IOSleep(50);
    const bool moving = R(0x1b4c) != first;
    dpActive = true;
    liveSwitch = false;
    const char *const n[] = {"otg_on", "frames_moving", "vid_stream", "fifo", "optc", "hubp", "saved"};
    const uint32_t v[] = {otgOn, moving, R(vidReg), R(fifoReg), R(0x1aca), R(0x05f3), dpSavedCount};
    rnPublish(this, "dp-stream", n, v, 7);
    // What the sink says and what the registers of the live blocks hold, up to 1.5 s into the stream: "dp-live" is DPCD
    // 200..207 (205 bit 0: a valid stream is received), "dp-regs" is base:offset=value.
    dpStep("dp stream: sink status and registers");
    uint8_t sink[8] = {};
    bool read = false;
    for (int i = 0; i < 15 && !(read && (sink[5] & 1u)); i++) { IOSleep(100); read = dpcdRead(dpNow().aux, 0x200, sink, 8); }
    static char text[64];
    snprintf(text, sizeof(text), "%u: %02x %02x %02x %02x %02x %02x %02x %02x", read, sink[0], sink[1], sink[2], sink[3], sink[4], sink[5], sink[6], sink[7]);
    setProperty("dp-live", text);
    dpSinkSync = read && (sink[5] & 1u);
    dpPublishRegs("dp-regs");
    if (dsc) dscPublish();                                  // nothing of the engine is touched in a mode without it
    if (audioWant) { dpStep("dp stream: sound"); audioPipe(true); }
    dpStep("dp stream: done");
    if (cursor[0].have) cursorProgram(0, true);
    return relinked && otgOn && moving && (R(vidReg) & (1u << 16));
}

// The monitor left the DisplayPort connector: the stream and the transmitter are stopped (the DP registers only while the
// transmitter still runs) and the registers HDMI had are put back. The pipe stays off until the HDMI mode set that
// follows when a monitor is on an HDMI connector. modeLock held. Seen on hardware: both HDMI connectors came back.
void RedNaviProbe::dpLeave() {
    uint32_t b2 = 0;
    if (!dpActive || !ipBase(kRNHwIdDmu, &b2, 2)) return;
    const auto R = [&](uint32_t d) { return rd((b2 + d) * 4); };
    const auto W = [&](uint32_t d, uint32_t v) { wr((b2 + d) * 4, v); };
    const uint8_t dig = dpNow().dig;
    const uint32_t fifoReg = rn_dig_off(0x2491, dig), vidReg = rn_dig_off(0x250c, dig), beReg = rn_dig_off(0x24b1, dig);
    liveSwitch = true;
    audioPipe(false);                                       // audioWant stays: the sound comes back with the next DisplayPort mode
    dpStep("dp leave: stream off");
    W(vidReg, R(vidReg) & ~1u);
    settle("dp leave: video off", (b2 + vidReg) * 4, 1u << 16, 0, 200);
    dpStep("dp leave: blank and timing generator off");
    W(0x05f3, (R(0x05f3) & 0x0b00f7f1u & ~(1u << 12)) | 1u);
    IOSleep(20);
    W(0x1b41, (R(0x1b41) & 0x00007300u) | (3u << 8));
    W(0x052e, R(0x052e) & ~rn_hdmi::kVtgEnable);
    settle("dp leave: OTG_BUSY", (b2 + 0x1b85) * 4, 1u << 16, 0, 400);
    dscStop();
    dscSink = fecSink = dpTry.dsc = false;                                  // that monitor is gone
    dpStep("dp leave: encoder off");
    W(fifoReg, R(fifoReg) & ~1u);
    W(beReg, R(beReg) & ~(0x7fu << 8));
    dpStep("dp leave: transmitter off");
    if (!dpTx(0, 0, dpNow().lanes, 0)) missed("dp leave: transmitter off, no answer from the DMCUB", dmubTimeouts);
    dpStep("dp leave: registers back");
    for (unsigned i = 0; i < dpSavedCount; i++) wr(dpSaved[i].reg, dpSaved[i].value);
    dpActive = false;
    dpStep("dp leave: done");
}

// From the HPD poll (every 500 ms). A monitor that comes back, or is switched on again, finds a link nothing has set up
// for it, so the current mode is programmed again once its pin has been up for two polls. A monitor that shows up on the
// other HDMI connector of the RX 7800 XT gets the link moved there (rednavi_hdmi_switch=0 turns that off). DisplayPort is
// not switched to.
void RedNaviProbe::hdmiHotplug(uint32_t levels) {
    // The second head goes when its monitor is gone for two polls. Until then its connector is hidden from the primary.
    // A claim after this block is caught below: whatever reprograms the primary calls dualStop() first.
    if (modeLock) {
        IOLockLock(modeLock);
        const uint32_t all = levels;
        levels = rn_dual::primary_levels(dual, levels);
        if (head2 != rn_dual::head2_off) {
            const bool pair = head2Pair();
            if (all & (1u << head2Pin())) {
                // The iiyama PL2470H lets its HDMI pin go once, 1.9 s after its link comes up, for 0.6 s; Linux builds the link again (2026-12-28). In a pair the desktop stays meanwhile.
                if (pair && head2Gone && stage.heads[1].on && !headStarting) headAgain = true;
                else if (head2Gone && stage.heads[1].on && !headStarting && headAuto.want && (all & (1u << hdmiLink.hpd))) dualStop();       // gone for one poll: the link may be lost, and the desktop comes back by itself, beside HDMI
                head2Gone = 0;
            } else if (++head2Gone >= (pair ? rn_dual::pair_away : 2u)) dualStop();
        }
        dualChoose(all);
        IOLockUnlock(modeLock);
    }
    const bool here = levels & (1u << hdmiLink.hpd);
    rn_hdmi::Link other {};
    bool move = false;
    int sw = 1;
    bootArg("rednavi_hdmi_switch", &sw, sizeof(sw));
    if (sw && !here && board && pci->configRead16(kIOPCIConfigDeviceID) == 0x747e) {
        bool known = false;
        for (const auto &c : board->hdmi) known |= c.phy == hdmiLink.phy && c.fe == hdmiLink.fe && c.hpd == hdmiLink.hpd;
        for (const auto &c : board->hdmi)
            if (known && c.phy != hdmiLink.phy && (levels & (1u << c.hpd))) { other = {c.phy, c.fe, c.hpd}; move = true; }
    }
    int dpSwitch = 0;
    bootArg("rednavi_dp_switch", &dpSwitch, sizeof(dpSwitch));
    if (dpActive) {                           // DisplayPort is the output until its monitor goes
        if (levels & (1u << (dpNow().hpd_sel - 1))) {
            dpGone = 0;
            if (dpFirstAsk && !dpFirst && modeLock) { IOLockLock(modeLock); dpFirstAdopt(); IOLockUnlock(modeLock); }      // not yet: its monitor data did not come, or something was starting
            return;
        }
        if (++dpGone < 3 || !modeLock) return;
        dpGone = 0;
        IOLockLock(modeLock);
        mark(dpSay("DP-1 is gone", "DP-2 is gone"));
        stepsRetried = false;
        if (head2Tmds) dualStop();
        dpLeave();
        hdmiRates[0].count = 0;                                                 // whichever HDMI monitor comes: its list is read then
        if (dpFirst) {
            applyMode(rn_dual::mode_60);
            if (const int i = dpModeIndex(60); i >= 0) selIndex = i;
            dpFirstPublish();
        }
        IOLockUnlock(modeLock);
        hdmiLost = true;
        dpPresent = 0;
        dpProbed = false;
    }
    if (!here) hdmiLost = true;
    const struct rn_dp_path *seen = nullptr;                  // the first DisplayPort connector with a monitor
    if (board && pci->configRead16(kIOPCIConfigDeviceID) == 0x747e) {
        const struct rn_dp_path *const paths[] = {&board->dp, &board->dp_other};
        for (const struct rn_dp_path *p : paths)
            if (!seen && p->lanes && (levels & (1u << (p->hpd_sel - 1)))) seen = p;
    }
    const bool onDp = dpSwitch >= 1 && dpSwitch <= 3 && !here && !move && seen;
    // A cable moved from one DisplayPort connector to the other between two polls arrives anew too.
    if (!seen || seen != &head2Dp()) dpFirstGaveUp = false;
    const bool back = dpFirst && !dpFirstGaveUp && dpSwitch >= 1 && dpSwitch <= 3 && !dpActive && here && (!hdmiLost || hdmiFailRounds) && seen && seen == &head2Dp();
    const struct rn_dp_path *const waiting = onDp || back ? seen : nullptr;
    if (waiting != dpWaiting) { dpWaiting = waiting; dpPresent = 0; dpProbed = false; }
    // With a second desktop to come back on DP-1, HDMI gets ten seconds to return: both monitors may have lost power, and from DisplayPort the desktop goes back only when DP-1 is unplugged.
    const uint32_t patience = back ? 4 : headCall && headAuto.want && board && waiting == &head2Dp() ? 20 : 2;
    if (waiting && !dpProbed && ++dpPresent >= patience && modeLock) {   // once each time the cable arrives
        dpProbed = true;
        IOLockLock(modeLock);
        if (back) dpFirstRestore(seen);
        else {
            dualStop();                                            // the primary moves: the second head goes first
            dpPath = seen;
            setProperty("dp-phy", static_cast<uint64_t>(seen->phy_id), 32);
            dpProbe();
            if (dpActive && !dpSinkSync) dpProgram(selMode);
            dpAdoptTries = 0;
            if (dpFirst && dpActive && seen == &head2Dp()) dpFirstArrived();
            else if (dpFirstAsk && dpActive) dpFirstAdopt();
        }
        IOLockUnlock(modeLock);
        if (back) return;
    }
    if (!here) hdmiFailRounds = 0;                                     // a monitor that went away starts a new round
    if (!hdmiLost || (!here && !move)) { hdmiPresent = 0; return; }
    if (++hdmiPresent < (move && dualHdmi ? rn_dual::pair_away : 2u) || !modeLock) return;        // with two HDMI monitors a short drop is no reason to move
    hdmiPresent = 0;
    hdmiLost = false;
    IOLockLock(modeLock);
    mark("HDMI programmed");
    rn_mode m = modeForLink();
    const rn_hdmi::Link same = hdmiLink;
    const bool relink = hdmiRelink;                                    // after DisplayPort the link is built as for a move
    static uint8_t edid[512];                                               // too large for the stack
    static rn_edid_info info;
    uint32_t len = 0;
    bool known = false;
    if (hdmiFast && rateList) {                                           // the monitor first: it need not have the rate of the last one
        for (int i = 0; i < 3 && !known; i++) { if (i) IOSleep(50); known = readEdidI2c(move ? other.hpd : hdmiLink.hpd, edid, sizeof(edid), &len) && !rn_edid_parse(edid, len, &info); }
        static rn_dual::HdmiRates rates;
        rn_dual::hdmi_rates(info, known, rates);
        const rn_mode *const has = known ? rates.find(m.refresh_hz) : nullptr;
        if (!has || !rn_dual::same_timing(*has, m)) m = rn_dual::mode_60;
    }
    // The iiyama PL2470H lets its pin go for a moment after its link has come up. The desktop on the other HDMI monitor stays meanwhile, as in dualAgain().
    const bool keep = hdmiFast && !move && !relink && stage.heads[1].on && head2 == rn_dual::head2_plane && head2Pair() && !head2Gone && !headStarting;
    if (keep) { headStarting = true; dualStop(true); hdmiKeep = true; }
    hdmiCaller = "hpd";
    bool ok = hdmiProgram(m, move ? &other : relink ? &same : nullptr);
    // A moved link needs the mode programmed once more, as a replug does.
    if (move || relink) ok = hdmiProgram(m);
    // The stream FIFO can still report an error after that (seen after a boot on DisplayPort: signal, black picture), and
    // one more mode set clears it. A plain replug gets that second try too, as a live mode change does: hdmiLost is cleared
    // above, so a replug that fails once is never tried again.
    if (!ok) ok = hdmiProgram(m);
    hdmiKeep = false;
    if (ok) hdmiRelink = false;
    if (ok && known) hdmiFirstMonitor(edid, len, info);
    else if (ok && relink && dpFirst) {
        if (readEdidI2c(hdmiLink.hpd, edid, sizeof(edid), &len))
            if (OSData *e = OSData::withBytes(edid, len)) { setProperty("edid", e); e->release(); }
    }
    if (ok && cursor[0].have) cursorProgram(0, true);
    // hdmiLost was cleared above so that a round is not started twice; when every attempt failed (a DMCUB or FIFO failure that may pass) it is set
    // again and the next polls retry, at most kHdmiFailRoundsMax rounds in a row, so a link that cannot come up does not reprogram the pipe for ever.
    if (ok) hdmiFailRounds = 0;
    else if (++hdmiFailRounds < kHdmiFailRoundsMax) hdmiLost = true;
    setProperty("hdmi-fail-rounds", static_cast<uint64_t>(hdmiFailRounds), 32);
    mark(ok ? "HDMI ready" : "HDMI failed");
    IOLockUnlock(modeLock);
    if (keep) headRelight();
    setProperty("hdmi-replugs", static_cast<uint64_t>(++hdmiReplugs), 32);
    setProperty("hdmi-hpd", static_cast<uint64_t>(hdmiLink.hpd), 32);
}

// From the HPD poll, after hdmiHotplug(): starts the second desktop when its monitor has come back, and after HDMI was programmed. Only beside an HDMI that runs, and never while something
// is there that a start would refuse, so that a try is not spent on it.
void RedNaviProbe::dualAuto(uint32_t levels) {
    if (!headCall || !modeLock) return;
    IOLockLock(modeLock);
    const bool other = dpFirst && dpActive;                                  // DP-1 is the first screen, HDMI the second
    const uint32_t firstPin = 1u << (other ? dpNow().hpd_sel - 1u : hdmiLink.hpd);
    bool hdmiThere = false;
    if (other) for (const auto &c : board->hdmi) hdmiThere |= (levels & (1u << c.hpd)) != 0;
    const bool pair = head2Pair() || dualPair(levels);
    const bool primary = hdmiPipe && hdmiModeset && (other || ((!dpFirst || dpFirstGaveUp || pair) && !dpActive && !hdmiLost && !hdmiRelink && !hdmiFailRounds)) && (levels & firstPin);
    const bool clear = primary && !liveSwitch && !headStarting && head2 == rn_dual::head2_off && dmubUp && !dmubTimeouts && !getProperty("dp-tx-fail") && !smuSilent && uclkLocked &&
                       firstOk() && scanoutPool() >= rn_stage::surface_max && !stagedQuarantine && gpuDirect && rn_stage::high_dark(stage, scannedSurface());
    const bool go = rn_dual::auto_step(headAuto, other ? hdmiThere : pair && !head2Pair() ? true : (levels & (1u << head2Pin())) != 0, stage.heads[1].on, clear);
    bool tell = false;
    if (headEarly == 1) {
        if (!stage.heads[1].on) headEarly = 0;
        else if (gpuDirect) { headEarly = 2; tell = true; }
        else if (!headStarting && ++headEarlyPolls >= rn_dual::early_wait) { headEarly = 0; dualStop(); }      // no plug-in: a black screen macOS may have put its login window on
    }
    if (go || tell) headGo = true;
    if (head2 == rn_dual::head2_off) headAgain = false;
    // A rate that was held back and is still wanted, once nothing is in its way.
    const bool rate = !headStarting && (((other || (stage.heads[1].on && head2 == rn_dual::head2_plane)) && rn_dual::hold_over(rateHold, rnUptimeMs())) ||
                                        ((other ? hdmiFast && head2Tmds && stage.heads[1].on && head2 == rn_dual::head2_plane : hdmiFirst()) && rn_dual::hold_over(otherHold, rnUptimeMs())));
    const bool work = go || tell || rate || (headAgain && !headStarting);
    // HDMI's monitor gone for two seconds and a desktop on DP-1: macOS moves the windows there. Alone, HDMI's screen stays, as without a second head.
    if (levels & firstPin) primaryGone = 0;
    else if (primaryGone < rn_dual::primary_away) primaryGone++;
    primaryConnected(!stage.heads[1].on || primaryGone < rn_dual::primary_away);
    // Every other second: the underflow flags of the second pipe (OPTC1 bit 10, HUBP1 bits 28 to 30) and whether its monitor still holds the link (DPCD 202h to 205h).
    static uint32_t beat, optcSeen, hubpSeen, underflowMs, underflows, underflowLastMs;
    uint32_t b2 = 0, optc = 0, hubp = 0;
    uint8_t link[4] = {};
    const bool look = head2 == rn_dual::head2_plane && !headStarting && !(++beat & 3u) && ipBase(kRNHwIdDmu, &b2, 2);
    const bool answered = look && !head2Tmds && dpcdRead(head2Dp().aux, 0x202, link, 4);
    if (look) {
        optcSeen |= optc = rd((b2 + 0x1ada) * 4);
        if (optc & (1u << 10)) {                                            // the flag stays set until it is cleared, as at the start of the plane: so each one counts (once in two seconds)
            underflowLastMs = rnUptimeMs();
            if (!underflows++) underflowMs = underflowLastMs;
            wr((b2 + 0x1ada) * 4, (optc & 0x300u) | (1u << 12));
        }
        hubpSeen |= hubp = rd((b2 + 0x6cf) * 4);
    }
    const uint32_t flips[] = {stage.heads[0].flips, stage.heads[1].flips};
    IOLockUnlock(modeLock);
    if (look) {
        const char *const n[] = {"optc1", "optc1_seen", "hubp1", "hubp1_seen", "aux", "lanes01", "lanes23", "align", "sink", "at_ms", "flips0", "flips1", "underflow_ms", "underflows", "underflow_last_ms"};
        const uint32_t v[] = {optc, optcSeen, hubp, hubpSeen, answered, link[0], link[1], link[2], link[3], rnUptimeMs(), flips[0], flips[1], underflowMs, underflows, underflowLastMs};
        rnPublish(this, "dual-watch", n, v, sizeof(v) / sizeof(v[0]));
    }
    if (work) thread_call_enter(headCall);
}

bool RedNaviProbe::hdmiInherit(bool look) {
    uint32_t b1 = 0, b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2)) return false;
    const auto R = [&](uint32_t d) { return rd((b2 + d) * 4); };
    uint32_t step = 0, line = 0xff, edidLen = 0, frames = 0;
    const auto finish = [&](bool ok) {
        const char *const n[] = {"ok", "step", "ddc_line", "edid_bytes", "millihertz", "width", "height", "refresh", "pitch_pixels"};
        const uint32_t v[] = {ok, step, line, edidLen, frames, selMode.hactive, selMode.vactive, selMode.refresh_hz, selPitch};
        rnPublish(this, "hdmi-inherit", n, v, 9);
        IOLog("RedNavi: HDMI: %s at step %u\n", ok ? "the firmware's pipe taken over" : "not taken over", step);
        return ok;
    };
    // 1. A back end with its symbol clock on, in HDMI mode (DIG_BE_CNTL bits 16:18 = 3). On the RX 7800 XT also the back
    // end of a DisplayPort connector (mode 0) with a stream encoder and its video stream on (VID_STREAM_CNTL bit 0).
    step = 1;
    bool tmds = false;
    uint32_t tmdsBe = 0;
    const struct rn_dp_path *dp = nullptr;
    // Whether the first timing generator feeds this lit back end. Only a stream encoder paired with one is read.
    const auto onFirstPipe = [&](uint32_t be) {
        const uint32_t mask = (R(0x20b1 + be * 0x100) >> 8) & 0x7fu;
        return mask && !(mask & (mask - 1)) && mask <= 0x10 && !(R(0x208b + static_cast<uint32_t>(__builtin_ctz(mask)) * 0x100) & 7u);
    };
    for (uint32_t be = 0; be < 5; be++) {
        const uint32_t sym = rd((b1 + 0xa0 + be) * 4);
        if (sym == 0xffffffffu || !(sym & 1u)) continue;
        const uint32_t beCntl = R(0x20b1 + be * 0x100), mode = (beCntl >> 16) & 7u;
        if (mode == 3u) {
            if (tmds && dualHdmi && !look) { dualHdmi = false; setProperty("dual-hdmi", "off: the firmware lit both HDMI connectors"); }
            if (!tmds || !onFirstPipe(tmdsBe)) tmdsBe = be;                 // both lit: the one whose picture is taken over
            tmds = true;
        }
        if (mode || !(beCntl & (0x7fu << 8)) || !board || pci->configRead16(kIOPCIConfigDeviceID) != 0x747e) continue;
        const struct rn_dp_path *const paths[] = {&board->dp, &board->dp_other};
        for (const struct rn_dp_path *p : paths)
            if (p->lanes && p->dig == be && (R(rn_dig_off(0x250c, p->dig)) & 1u)) dp = p;
    }
    if (tmds) dp = nullptr;
    int dpSwitch = 0;
    bootArg("rednavi_dp_switch", &dpSwitch, sizeof(dpSwitch));
    if (dp && dpSwitch != 3) dp = nullptr;
    if (!tmds && !dp) return finish(false);
    // 2. OTG0 running, HUBP0 scanning a linear 32-bit surface in VRAM.
    step = 2;
    const uint32_t otgClk = R(0x1b85);
    if (otgClk == 0xffffffffu || !(otgClk & 0x100u) || !(R(0x1b41) & 1u)) return finish(false);
    const uint32_t hTotal = (R(0x1b2a) & 0x7fffu) + 1, vTotal = (R(0x1b2f) & 0x7fffu) + 1, hBlank = R(0x1b2b), vBlank = R(0x1b36);
    const uint32_t width = (hBlank & 0x7fffu) - ((hBlank >> 16) & 0x7fffu), height = (vBlank & 0x7fffu) - ((vBlank >> 16) & 0x7fffu);
    const uint32_t viewport = R(0x05ea), pitch = (R(0x0607) & 0x3fffu) + 1;
    if ((R(0x05e5) & 0x7fu) != 8u || (R(0x05e7) & 0x1fu) != 0u || (viewport & 0xffffu) != width || (viewport >> 16) != height || pitch != rn_pitch_pixels(width)) return finish(false);
    // 3. The EDID: over AUX on DisplayPort, else on the DDC line of the lit connector (the number of its hot plug pin). With a monitor on each HDMI connector the line the firmware used last
    // may be the other one's. Without an answer there, or on a board without the connector in its row, the line the firmware set a clock prescale on.
    step = 3;
    static uint8_t edid[512];
    if (dp) {
        uint32_t pads[3] = {};
        dpAuxPads(*dp, pads);
        bool got = false;
        for (int i = 0; i < 5 && !got; i++) {
            if (i) IOSleep(2);
            got = readEdidAux(dp->aux, edid, sizeof(edid), &edidLen);
        }
        if (!got) return finish(false);
    } else {
        uint32_t lines[2] = {0xff, 0xff};
        if (board) for (const auto &c : board->hdmi) if (c.phy == tmdsBe && (c.phy | c.fe | c.hpd)) lines[0] = c.hpd;
        const uint32_t sel = (R(0x1e98) >> 8) & 7u;
        if (sel < 5 && (R(0x1ea2 + sel * 2) >> 16)) lines[1] = sel;
        else for (uint32_t i = 0; i < 5; i++) if (R(0x1ea2 + i * 2) >> 16) { if (lines[1] != 0xff) { lines[1] = 0xff; break; } lines[1] = i; }
        if (lines[1] == lines[0]) lines[1] = 0xff;
        // Up to three reads, as the DisplayPort side tries five: one failed read at boot would lose the whole pipe.
        bool got = false;
        for (const uint32_t l : lines) for (int i = 0; l != 0xff && i < 3 && !got; i++) {
            if (i) IOSleep(50);
            line = l;
            got = readEdidI2c(line, edid, sizeof(edid), &edidLen);
        }
        if (!got) return finish(false);
    }
    if (OSData *e = OSData::withBytes(edid, edidLen)) { setProperty("edid", e); e->release(); }
    publishModes(edid, edidLen);
    if (dp) dpCaps(dp->aux);
    // 4. The frame rate over half a second, and the EDID mode with these sizes and totals that is closest to it.
    step = 4;
    uint64_t t0, t1, ns = 0;
    const uint32_t first = R(0x1b4c);
    clock_get_uptime(&t0);
    IOSleep(500);
    const uint32_t count = (R(0x1b4c) - first) & 0xffffffu;
    clock_get_uptime(&t1);
    absolutetime_to_nanoseconds(t1 - t0, &ns);
    if (!ns || !count) return finish(false);
    frames = static_cast<uint32_t>(static_cast<uint64_t>(count) * 1000000000000ull / ns);
    const rn_mode *pick = nullptr;
    uint32_t best = 3000;                                           // within 3 Hz: half a second counts to 2 Hz
    for (unsigned i = 0; i < edidInfo.mode_count; i++) {
        const rn_mode &m = edidInfo.modes[i];
        if (m.hactive != width || m.vactive != height || m.htotal != hTotal || m.vtotal != vTotal) continue;
        const uint32_t mhz = static_cast<uint32_t>(static_cast<uint64_t>(m.pclk_khz) * 1000000ull / (static_cast<uint64_t>(m.htotal) * m.vtotal));
        const uint32_t off = mhz > frames ? mhz - frames : frames - mhz;
        if (off < best) { best = off; pick = &m; }
    }
    if (!pick) return finish(false);
    selIndex = static_cast<int>(pick - edidInfo.modes);
    selMode = *pick;
    selPitch = pitch;
    stage.heads[0].front = 0;
    if (look) return finish(true);
    // 5. The splash into surface 0, then the plane's address (the low half latches the pair at the next vertical update).
    step = 5;
    fillScanout();
    if (!keepConsole) {
        const uint64_t mc = kRNVramMcBase + kRNScanoutVramOff;
        wr((b2 + 0x061b) * 4, R(0x061b) & ~(1u << 1));
        wr((b2 + 0x060b) * 4, static_cast<uint32_t>(mc >> 32));
        wr((b2 + 0x060a) * 4, static_cast<uint32_t>(mc));
    }
    hdmiPipe = true;
    pipeReady = true;
    if (!dp) {
        const uint32_t beCntl = R(0x20b1 + tmdsBe * 0x100), feMask = (beCntl >> 8) & 0x7f;
        if (feMask && !(feMask & (feMask - 1)) && feMask <= 0x10 && ((beCntl >> 28) & 7) <= 4)
            hdmiModeset = hdmiPrepare({static_cast<uint8_t>(tmdsBe), static_cast<uint8_t>(__builtin_ctz(feMask)), static_cast<uint8_t>((beCntl >> 28) & 7)});
        return finish(true);
    }
    // The state a switch from HDMI to this connector leaves, so that the hot plug poll can leave it the same way: every
    // clock, timing generator and formatter register a DisplayPort mode set writes, as the firmware has it now (HDMI mode
    // sets do not write most of them), but with the values HDMI has where the two boots of the firmware differ, and an HDMI
    // link that has still to be built (the second connector's; a monitor on the first moves it there).
    uint32_t base[4] = {};
    for (uint32_t i = 0; i < 4; i++) if (!ipBase(kRNHwIdDmu, &base[i], i)) return finish(false);
    dpSavedCount = 0;
    const size_t room = sizeof(dpSaved) / sizeof(dpSaved[0]);
    for (uint32_t i = 0; board->replay && i < board->replay_count; i++) {
        const RNReplayReg &e = board->replay[i];
        if (e.group < 1 || e.group > 4 || (e.baseIdx == 1 && e.dword >= 0xa0 && e.dword <= 0xa4) || dpSavedCount + 1 >= room) continue;
        const uint32_t off = (base[e.baseIdx] + e.dword) * 4;
        uint32_t v = rd(off);
        if (e.baseIdx == 1 && e.dword >= 0x80 && e.dword <= 0x82) v = 0;   // OTG0 pixel rate and DP DTO
        if (e.baseIdx == 1 && e.dword == 0x83) v = 3;                      // OTG0 PHY PLL source: the PHY of the HDMI link
        dpSaved[dpSavedCount++] = {off, v};
    }
    dpSaved[dpSavedCount++] = {(b2 + 0x1b41) * 4, (R(0x1b41) & 0x00006300u) | (3u << 8)};
    dpPath = dp;
    dpPublishRegs("dp-fw-regs");                                    // with the firmware's picture on
    dpPrefetchBase = R(0x0647);
    dpActive = true;
    dpProbed = true;
    dpWaiting = dp;
    // The link the firmware trained, as it told the monitor (LINK_BW_SET, LANE_COUNT_SET). HBR2 on four lanes, seen on the RX 7800 XT,
    // when the monitor does not say.
    selRate = 0x14;
    dpLanes = dp->lanes;
    uint8_t bw[2] = {};
    const bool told = dpcdRead(dp->aux, 0x100, bw, 2);
    if (told && (bw[0] == 0x06 || bw[0] == 0x0a || bw[0] == 0x14 || bw[0] == 0x1e)) selRate = bw[0];
    if (told && ((bw[1] & 0x1f) == 1 || (bw[1] & 0x1f) == 2 || (bw[1] & 0x1f) == 4)) dpLanes = bw[1] & 0x1f;
    {
        const char *const n[] = {"read", "link_bw_set", "lane_count_set", "rate", "lanes"};
        const uint32_t v[] = {told, bw[0], bw[1], selRate, dpLanes};
        rnPublish(this, "dp-link", n, v, 5);
    }
    hdmiRelink = true;
    hdmiFresh = true;
    setProperty("dp-phy", static_cast<uint64_t>(dp->phy_id), 32);
    hdmiModeset = hdmiPrepare({board->hdmi[1].phy, board->hdmi[1].fe, board->hdmi[1].hpd});
    return finish(true);
}

// With both cables in, the firmware lights DP-1 and leaves HDMI dark (seen on 2026-12-26). rednavi_dual_boot=1, beside rednavi_dual_fb=1: before macOS sees a display the first pipe goes to
// HDMI, with the steps of the hot plug poll when DP-1 is unplugged, and the poll then starts DP-1 as the second desktop without its cable being touched. Everything is checked before the
// first write: refused, the start goes on with DP-1 as the only screen, as without the boot-arg.
void RedNaviProbe::dualBoot() {
    uint32_t want = 0, second = 0, b2 = 0;
    if (!bootArg("rednavi_dual_boot", &want, sizeof(want)) || (want != 1 && want != 2) || !bootArg("rednavi_dual_fb", &second, sizeof(second)) || second != 1 || !dualBoard(&b2)) return;
    enum : uint32_t { boot_ok, boot_no_hdmi, boot_not_ready, boot_no_edid, boot_no_mode, boot_failed };
    {
        uint32_t levels = 0;
        IOLockLock(modeLock);
        for (uint32_t i = 0; i < 5; i++) if ((rd((b2 + 0x1f14 + i * 8) * 4) & 0x12) == 0x12) levels |= 1u << i;
        dualChoose(levels);
        IOLockUnlock(modeLock);
    }
    // rednavi_dp_first=1: DP-1, lit by the firmware at a rate seen beside HDMI, is left where it is and HDMI becomes the second desktop. Anything else: as without it.
    uint32_t first = 0;
    if (bootArg("rednavi_dp_first", &first, sizeof(first)) && first == 1 && dpActive && &dpNow() == &head2Dp() && hdmiModeset &&
        rn_dual::first_rate(selMode)) {
        IOLockLock(modeLock);
        dpFirst = true;
        headAuto.arrived = true;
        rn_dual::hold_boot(rateHold);
        headMenu = false;                                                    // the second screen is HDMI, which has rates of its own (hdmiFast)
        // The firmware lights DP-1 at 60 Hz. With rednavi_dual_hz=144 or 165 it goes there now, before macOS reads the mode. 165 Hz needs a faster display clock: without it, 144.
        const uint32_t start = head2Mode.refresh_hz;
        if (start > selMode.refresh_hz && !dpFirstSetRate(start) && start > 144 && selMode.refresh_hz < 144) dpFirstSetRate(144);
        dpFirstHz = selMode.refresh_hz;
        head2Mode = rn_dual::mode_60;
        head2Capture = nullptr;
        IOLockUnlock(modeLock);
        const char *const n[] = {"result", "moved", "dp_first", "hz"};
        const uint32_t v[] = {boot_ok, 0, 1, selMode.refresh_hz};
        rnPublish(this, "dual-boot", n, v, 4);
        IOLog("RedNavi: %s stays the first screen\n", dpSay("DP-1", "DP-2"));
        return;
    }
    static uint8_t edid[512];                                               // too large for the stack
    static rn_edid_info info;
    uint32_t result = boot_ok, len = 0, tries = 0;
    const uint32_t pitch = selPitch;
    int pick = -1;
    const struct rn_hdmi_path *to = nullptr;
    const bool moving = dpActive;
    IOLockLock(modeLock);
    headAuto.arrived = true;
    if (moving) {
        for (const auto &c : board->hdmi) if ((rd((b2 + 0x1f14 + c.hpd * 8) * 4) & 0x12) == 0x12) to = &c;
        bool got = false;
        for (int i = 0; to && i < 3 && !got; i++) {
            if (i) IOSleep(50);
            got = readEdidI2c(to->hpd, edid, sizeof(edid), &len);           // on both HDMI connectors the DDC line has the number of the hot plug pin
        }
        if (got && !rn_edid_parse(edid, len, &info)) for (unsigned i = 0; i < info.mode_count && pick < 0; i++) if (rn_dual::mode_ok(info.modes[i])) pick = static_cast<int>(i);
        if (!to) result = boot_no_hdmi;
        else if (!hdmiModeset || !dmubUp || dmubTimeouts || getProperty("dp-tx-fail") || &dpNow() != &head2Dp()) result = boot_not_ready;
        else if (!got) result = boot_no_edid;
        else if (pick < 0) result = boot_no_mode;
        else {
            if (OSData *e = OSData::withBytes(edid, len)) { setProperty("edid", e); e->release(); }
            publishModes(edid, len);
            selIndex = pick;
            const rn_mode m = info.modes[pick];
            const rn_hdmi::Link link = {to->phy, to->fe, to->hpd};
            dpLeave();
            hdmiCaller = "boot";
            bool ok = hdmiProgram(m, &link);
            for (tries = 1; tries < 3 && (tries < 2 || !ok); tries++) ok = hdmiProgram(m);      // a link that was just built needs the mode a second time, see hdmiHotplug()
            hdmiRelink = !ok;
            hdmiLost = !ok;                                                 // the poll tries again
            if (selPitch != pitch) fillScanout();                           // the splash again, for the rows of this mode
            if (!ok) result = boot_failed;
        }
    }
    IOLockUnlock(modeLock);
    const char *const n[] = {"result", "moved", "phy", "mode_sets"};
    const uint32_t v[] = {result, moving && (result == boot_ok || result == boot_failed), to ? to->phy : 0u, tries};
    rnPublish(this, "dual-boot", n, v, sizeof(v) / sizeof(v[0]));
    IOLog("RedNavi: both cables: result %u, moved %u\n", result, v[1]);
}

// rednavi_dual_boot=2: DP-1 comes on as the second desktop here, before RedNaviFB is there, so that macOS finds both screens at its start. With 1 it comes seconds after macOS has set up HDMI's
// screen alone, and macOS did not go back to the saved arrangement. When it fails, dualAuto() starts it later, as with 1.
void RedNaviProbe::dualEarly() {
    uint32_t want = 0;
    if (!bootArg("rednavi_dual_boot", &want, sizeof(want)) || want != 2 || (dpActive && !dpFirst) || !hdmiPipe) return;
    headMake();
    if (!headObj) return;
    for (int i = 0; i < 2 && dualDesktopStart(true) != kIOReturnSuccess; i++) IOSleep(300);
}

// Opt-in (rednavi_fb=1): tell the RedNaviFB kext (a separate bundle, see RedNaviFB/kern_fb.cpp) where the lit
// scanout surface is. It matches on rednavi-fb-ready, so that property has to be set last.
// One entry of the "fb-modes" property, the layout RedNaviFB reads (ModeEntry there): probeIndex is what the platform function rednavi-set-mode takes.
struct RNFbMode { uint32_t w, h, refresh, probeIndex; };

// The first screen's list beside another screen: the rate that runs and, on DisplayPort, the other rates seen beside HDMI.
unsigned RedNaviProbe::firstModes(rn_dual::ListMode *list) const {
    struct { uint32_t hz, index; } rates[2] = {{selMode.refresh_hz, static_cast<uint32_t>(selIndex)}, {}};
    unsigned n = 1;
    rn_dp::Try ways[3];
    const int fast = dpFirst ? dpModeIndex(165) : -1;
    if (dpFirst) {                                                      // the other rate seen beside HDMI, for the menu
        if (selMode.refresh_hz == 165) { const int m = dpModeIndex(144) >= 0 ? 144 : 60; rates[0] = {static_cast<uint32_t>(m), static_cast<uint32_t>(dpModeIndex(static_cast<uint32_t>(m)))}; }
        const uint32_t hz = rates[0].hz == 144 ? 60 : 144;
        const int i = dpModeIndex(hz);
        if (i >= 0 && dpTries(edidInfo.modes[i], ways)) rates[n++] = {hz, static_cast<uint32_t>(i)};
    }
    unsigned nModes = 0;
    for (unsigned r = 0; r < n; r++) list[nModes++] = {selMode.hactive, selMode.vactive, rates[r].hz, rates[r].index};
    if (fast >= 0 && (fast == selIndex || dpTries(edidInfo.modes[fast], ways))) list[nModes++] = {selMode.hactive, selMode.vactive, 165, static_cast<uint32_t>(fast)};
    return nModes;
}

void RedNaviProbe::publishFramebuffer() {
    uint32_t arg = 0, replay = 0;
    if (!bootArg("rednavi_fb", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: framebuffer not requested (boot-arg rednavi_fb=1)\n");
        return;
    }
    if (!hdmiPipe && (!bootArg("rednavi_dcn_replay", &replay, sizeof(replay)) || replay < 14)) {
        IOLog("RedNavi: framebuffer needs rednavi_dcn_replay=14, skipping\n");
        return;
    }
    IODeviceMemory *bar0 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
    if (!bar0) { IOLog("RedNavi: framebuffer: no BAR0\n"); return; }
    uint64_t phys = static_cast<uint64_t>(bar0->getPhysicalAddress());
    uint64_t len = static_cast<uint64_t>(bar0->getLength());
    IOLog("RedNavi: framebuffer: BAR0 phys 0x%llx, %llu MB\n", phys, len >> 20);
    uint64_t need = static_cast<uint64_t>(selPitch) * 4 * selMode.vactive;
    if (kRNScanoutVramOff + need > len) { IOLog("RedNavi: framebuffer: mode does not fit in BAR0\n"); return; }
    rn_dual::ListMode list[RN_EDID_MAX_MODES + 1];
    unsigned nModes = 0;
    for (unsigned i = 0; i < edidInfo.mode_count; i++) {                        // modes the link can carry and that fit the scanout area
        const rn_mode &m = edidInfo.modes[i];
        int rate = rn_min_dp_link_rate(&m, 4);
        rn_dp::Try ways[3];
        const bool carried = dpActive ? static_cast<int>(i) == selIndex || (hdmiModeset && dpTries(m, ways)) : hdmiPipe ? static_cast<int>(i) == selIndex || (hdmiModeset && linkCarries(m)) : rate >= 0 && rate <= 0x14;
        if (!carried) continue;
        if (kRNScanoutVramOff + static_cast<uint64_t>(rn_pitch_pixels(m.hactive)) * 4 * m.vactive > len) continue;
        list[nModes++] = {m.hactive, m.vactive, m.refresh_hz, i};
    }
    // Beside a second desktop only the rates seen there: another signal would be refused, and macOS would move its windows all the same.
    uint32_t dual = 0;
    rateList = hdmiPipe && (!dpActive || dpFirst) && selIndex >= 0 && (dpFirst ? rn_dual::first_rate(selMode) : rn_dual::mode_ok(selMode)) && bootArg("rednavi_dual_fb", &dual, sizeof(dual)) && dual == 1;
    if (rateList) nModes = firstModes(list);
    if (nModes) {
        OSData *d = OSData::withBytes(list, nModes * sizeof(list[0]));
        if (d) {
            setProperty("fb-modes", d);
            if (rateList && dpActive && !dpList) { dpList = d; dpList->retain(); }       // for when DisplayPort takes the pipe
            d->release();
        }
    }
    setProperty("fb-current-mode", static_cast<uint64_t>(selIndex < 0 ? 0 : selIndex), 32);
    if (!dpActive) hdmiFirstMonitor(nullptr, 0, edidInfo);                      // its data is out already
    setProperty("fb-width", selMode.hactive, 32);
    setProperty("fb-height", selMode.vactive, 32);
    setProperty("fb-pitch", selPitch * 4, 32);
    setProperty("fb-refresh", selMode.refresh_hz, 32);
    { OSData *t = OSData::withBytes(&selMode, sizeof(selMode)); if (t) { setProperty("fb-timing", t); t->release(); } }   // struct rn_mode of the mode in use: the graphics control answers (command 0x921) read it
    setProperty("fb-scanout-phys", phys + kRNScanoutVramOff, 64);
    if (kRNCursorVramOff + kRNCursorVramSize <= len) {                          // the hardware cursor image, mapped write-combined
        cursor[0].md = IODeviceMemory::withSubRange(bar0, kRNCursorVramOff, kRNCursorVramSize);
        cursor[0].map = cursor[0].md ? cursor[0].md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        cursor[1].md = IODeviceMemory::withSubRange(bar0, cursorOff(1), kRNCursorBytes);
        cursor[1].map = cursor[1].md ? cursor[1].md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        if (cursor[0].map) setProperty("cursor-hw", kOSBooleanTrue);
        else IOLog("RedNavi: framebuffer: no mapping for the cursor image, the software cursor stays\n");
    }
    {   // where the surfaces of this mode ended up
        static const char *const names[] = {"surfaces", "off0", "off1", "off2", "stride"};
        const uint32_t n = scanoutSurfaces();
        const uint32_t v[] = {n, static_cast<uint32_t>(scanoutOff(0)), n > 1 ? static_cast<uint32_t>(scanoutOff(1)) : 0, n > 2 ? static_cast<uint32_t>(scanoutOff(2)) : 0, static_cast<uint32_t>(scanoutStride())};
        rnPublish(this, "scanout-layout", names, v, 5);
    }
    fbReady = true;
    setProperty("display-mode", rn_display_mode_name(RN_DISPLAY_OWN));
    setProperty("display-fixed-mode", kOSBooleanFalse);
    setProperty("rednavi-fb-ready", kOSBooleanTrue);
}

// The display of a board with no display path of its own (inherit_gop in its ASIC row, the RX 7600 so far): the pipe the GOP lit at boot keeps running untouched, and the
// surface it scans out becomes the framebuffer RedNaviFB hands to WindowServer. Nothing is programmed. The timing and the surface are read from the live pipe with the
// DCN 3.2.1 snapshot (navi33_dcn321.h, after darrenintr's fork), and only once the timing generator of pipe 0 reads as clocked and enabled: a read of a power-gated DCN
// register can hang the machine. The pixel clock is not readable (DENTIST holds a divider of a clock the display engine does not report), so it is worked out from the
// frame period measured on the frame counter. False when any check fails: start() then gives the IOFramebuffer slot back and the boot framebuffer stays.
// Unverified on hardware in this form; darrenintr's fork publishes the same properties on an RX 7600 the same way.
bool RedNaviProbe::inheritGopPipe() {
    namespace dcn = rn_navi33::dcn321;
    removeProperty("display-fixed-mode");
    const auto fail = [this](const char *why) { IOLog("RedNavi: GOP pipe: %s, the boot framebuffer stays\n", why); setProperty("fb-inherit", why); return false; };
    uint32_t b2 = 0, arg = 1;
    if (bootArg("rednavi_fb", &arg, sizeof(arg)) && arg == 0) return fail("turned off with rednavi_fb=0");
    if (!asic || !regs || !ipBase(kRNHwIdDmu, &b2, 2)) return fail("no DMU base 2 in the discovery table");
    dcn::Device dev;
    dev.dcnVersion = (static_cast<uint32_t>(asic->dcn.major) << 16) | (static_cast<uint32_t>(asic->dcn.minor) << 8) | asic->dcn.rev;
    dev.segment2Dwords = b2;
    dev.barDwords = regs->getLength() / 4;
    dcn::Reader reader;
    reader.context = this;
    reader.read32 = [](void *ctx, uint64_t off, uint32_t *v) -> bool {
        RedNaviProbe *self = static_cast<RedNaviProbe *>(ctx);
        if (off + 4 > self->regs->getLength()) return false;
        *v = self->rd(static_cast<uint32_t>(off));
        return true;
    };
    // The liveness gate, two registers that are safe to read while the DCN is up: OTG_CLOCK_CONTROL (OTG_CLOCK_ON, bit 8) first, then OTG_CONTROL (OTG_MASTER_EN, bit 0).
    uint64_t clkAt = 0, ctlAt = 0;
    if (dcn::offset(dev, 0, dcn::kOtgClock, clkAt) != dcn::Error::Ok || dcn::offset(dev, 0, dcn::kOtgControl, ctlAt) != dcn::Error::Ok)
        return fail("display engine is not DCN 3.2.1");
    const uint32_t clk = rd(static_cast<uint32_t>(clkAt));
    if (clk == 0xFFFFFFFFu || !(clk & 0x100u)) return fail("timing generator 0 is not clocked");
    const uint32_t ctl = rd(static_cast<uint32_t>(ctlAt));
    if (ctl == 0xFFFFFFFFu || !(ctl & 1u)) return fail("timing generator 0 is not enabled");
    dev.livePipeKnown = dev.safeReadConfirmed = true;
    dcn::Snapshot s;
    if (dcn::snapshot(dev, reader, 0, s) != dcn::Error::Ok) return fail("snapshot of pipe 0 failed");
    {
        const char *const n[] = {"h_total", "v_total", "h_active", "v_active", "viewport_w", "viewport_h", "pitch_px", "format", "swizzle", "dcc", "surface_lo", "surface_hi", "timing_agrees"};
        const uint32_t v[] = {s.hTotal, s.vTotal, s.hActive, s.vActive, s.viewportWidth, s.viewportHeight, s.pitchPixels, s.pixelFormat, s.swizzle, s.dccEnabled,
                              static_cast<uint32_t>(s.surfaceMcAddress), static_cast<uint32_t>(s.surfaceMcAddress >> 32), s.timingAgrees};
        rnPublish(this, "gop-pipe", n, v, sizeof(v) / sizeof(v[0]));
    }
    // A surface WindowServer can draw into as it reads it back: ARGB8888 (format 8), linear, no DCC, no TMZ, no rotation.
    // Tolerate UEFI GOP letterboxing/scaling (e.g. 1920x1080 viewport inside 2560x1080 HDMI) by exposing the HUBP viewport size.
    if (!s.timingAgrees) return fail("timing of pipe 0 does not decode");
    bool scaled = (s.hActive != s.viewportWidth || s.vActive != s.viewportHeight);
    if (s.updateLocked) return fail("pipe 0 update is locked");
    if (s.pixelFormat != 8u || s.swizzle || s.rotated || s.dccEnabled || s.tmzEnabled) return fail("surface of pipe 0 is not linear ARGB8888");
    if (!s.viewportWidth || !s.viewportHeight || s.pitchPixels < s.viewportWidth) return fail("viewport of pipe 0 is empty");
    constexpr uint64_t kSurfaceAddressMask = 0x0000ffffffffffffull;
    const uint64_t surfMc = s.surfaceMcAddress & kSurfaceAddressMask;
    const uint64_t earliestMc = s.earliestMcAddress & kSurfaceAddressMask;
    if (surfMc < kRNVramMcBase) return fail("surface of pipe 0 is not in VRAM");
    const uint64_t off = surfMc - kRNVramMcBase;
    uint64_t bytes = (static_cast<uint64_t>(s.pitchPixels) * 4 * s.viewportHeight + 4095) & ~4095ull;
    // On Navi 33 (PSP TMR at 8128 MB) the kext's own fixed VRAM regions start at kRNScanoutVramOff (128 MB), allowing 4K/padded GOP surfaces;
    // keep the 32 MB limit (kRNPspTmrVramOffset) when TMR sits low.
    const uint64_t gopCeiling = (board && board->psp_tmr_mb >= 256) ? kRNScanoutVramOff : kRNPspTmrVramOffset;
    if (off > gopCeiling || bytes > gopCeiling - off) return fail("surface of pipe 0 overlaps the kext's VRAM");
    IODeviceMemory *bar0 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
    if (!bar0 || off > bar0->getLength() || bytes > bar0->getLength() - off) return fail("surface of pipe 0 is outside BAR0");
    // The surface pipe 0 scans out must be the one macOS was handed as the boot console, and the pipe must be scanning it out now (no flip pending, the earliest address
    // in use is the programmed one): otherwise WindowServer would draw into memory the display does not show.
    {
        PE_Video v {};
        IOPlatformExpert *pe = getPlatform();
        if (!pe || pe->getConsoleInfo(&v) != kIOReturnSuccess) return fail("no boot console information");
        setProperty("boot-console-phys", static_cast<uint64_t>(v.v_baseAddr), 64);
        if (v.v_depth && v.v_depth != 32) return fail("boot console is not 32-bit");
        if (v.v_rotate) return fail("boot console is rotated");
        if (v.v_rowBytes && v.v_rowBytes != static_cast<unsigned long>(s.pitchPixels) * 4) return fail("boot console stride disagrees with pipe 0");
        const uint64_t consolePhys = (static_cast<uint64_t>(v.v_baseAddr) & ~1ull) + static_cast<uint64_t>(v.v_offset);
        if (consolePhys != static_cast<uint64_t>(bar0->getPhysicalAddress()) + off) return fail("surface of pipe 0 is not the boot console");
    }
    if (s.flipPending || earliestMc != surfMc) return fail("pipe 0 is not scanning out its programmed surface");
    // The frame period, timed over four frames from an edge of the frame counter; at most about 0.3 s at 24 Hz.
    uint64_t periodNs = 0;
    {
        uint32_t f0 = 0, f = 0;
        if (dcn::readFrameCounter(dev, reader, 0, &f0) != dcn::Error::Ok) return fail("frame counter unreadable");
        uint64_t t0 = 0, limit = rn_now_ns() + 100000000ull;
        do { IODelay(20); if (dcn::readFrameCounter(dev, reader, 0, &f) != dcn::Error::Ok) return fail("frame counter read failed"); } while (f == f0 && rn_now_ns() < limit);
        if (f == f0) return fail("frame counter does not advance");
        t0 = rn_now_ns(); f0 = f;
        limit = t0 + 250000000ull;
        do { IODelay(20); if (dcn::readFrameCounter(dev, reader, 0, &f) != dcn::Error::Ok) return fail("frame counter read failed"); } while (((f - f0) & dcn::kFrameMask) < 4 && rn_now_ns() < limit);
        const uint32_t frames = (f - f0) & dcn::kFrameMask;
        if (frames < 4u) return fail("frame counter did not reach 4 frames");
        periodNs = (rn_now_ns() - t0) / frames;
    }
    if (periodNs < 2000000ull || periodNs > 50000000ull) return fail("frame period out of range (20 to 500 Hz)");
    {   // Re-sample pipe 0 after timing measurement to confirm scanout address and timing stayed stable.
        dcn::Snapshot s2;
        if (dcn::snapshot(dev, reader, 0, s2) != dcn::Error::Ok) return fail("post-timing snapshot of pipe 0 failed");
        if (s2.updateLocked || s2.flipPending || (s2.surfaceMcAddress & kSurfaceAddressMask) != surfMc ||
            (s2.earliestMcAddress & kSurfaceAddressMask) != surfMc || s2.pitchPixels != s.pitchPixels ||
            s2.hTotal != s.hTotal || s2.vTotal != s.vTotal)
            return fail("pipe 0 scanout changed during bring-up");
    }
    // DCN 3.2.1 native GOP unscale: when UEFI GOP lights an ultrawide/native monitor (e.g. 2560x1080 HDMI)
    // with a scaled 1920x1080 HUBP0 viewport, bypass DSCL0 and widen HUBP0/HUBPREQ0 in-place to 1:1 native
    // without touching OTG0, PHY, or the HDMI link. Opt-out: rednavi_unscale_gop=0.
    if (scaled && rn_dcn_is_321(asic) &&
        s.hActive >= s.viewportWidth && s.vActive >= s.viewportHeight &&
        s.hActive <= rn_navi33::modeset::kMaxModeWidth && s.vActive <= rn_navi33::modeset::kMaxModeHeight) {
        uint32_t unscaleArg = 1u;
        bootArg("rednavi_unscale_gop", &unscaleArg, sizeof(unscaleArg));
        const uint32_t nativePitch = rn_navi33::modeset::pitchPixels(s.hActive);
        const uint64_t nativeBytes = (static_cast<uint64_t>(nativePitch) * 4ull * s.vActive + 4095ull) & ~4095ull;
        if (unscaleArg != 0u && nativePitch >= s.hActive &&
            off <= gopCeiling && nativeBytes <= gopCeiling - off &&
            off <= static_cast<uint64_t>(bar0->getLength()) && nativeBytes <= static_cast<uint64_t>(bar0->getLength()) - off) {
            using namespace rn_navi33::modeset;
            auto R2 = [&](uint32_t r) { return rd((b2 + r) * 4u); };
            auto W2 = [&](uint32_t r, uint32_t v) { wr((b2 + r) * 4u, v); };
            constexpr uint32_t kOtg0Lock = 0x1b8au;
            constexpr uint32_t kDsclSclMode = 0x0cfbu;
            constexpr uint32_t kDsclTapCtrl = 0x0cfcu;
            constexpr uint32_t kDsclCtrl = 0x0cfdu;
            constexpr uint32_t kDsclHRatio = 0x0d00u;
            constexpr uint32_t kDsclHInit = 0x0d01u;
            constexpr uint32_t kDsclVRatio = 0x0d04u;
            constexpr uint32_t kDsclVInit = 0x0d05u;
            constexpr uint32_t kDsclVInitBot = 0x0d06u;
            constexpr uint32_t kDsclRecoutStart = 0x0d11u;

            // Save every register we touch so we can roll back cleanly if verification fails.
            const uint32_t svHubpCntl = R2(reg::kHubp0Cntl);
            const uint32_t svPriStart = R2(0x05e9u), svPriDim = R2(0x05eau);
            const uint32_t svPriStartC = R2(0x05ebu), svPriDimC = R2(0x05ecu);
            const uint32_t svSecStart = R2(0x05edu), svSecDim = R2(0x05eeu);
            const uint32_t svSecStartC = R2(0x05efu), svSecDimC = R2(0x05f0u);
            const uint32_t svPitch = R2(reg::kHubpreqPitch);
            const uint32_t svSclMode = R2(kDsclSclMode), svTapCtrl = R2(kDsclTapCtrl), svDsclCtrl = R2(kDsclCtrl);
            const uint32_t svHRatio = R2(kDsclHRatio), svHInit = R2(kDsclHInit);
            const uint32_t svVRatio = R2(kDsclVRatio), svVInit = R2(kDsclVInit), svVInitBot = R2(kDsclVInitBot);
            const uint32_t svRecoutStart = R2(kDsclRecoutStart), svRecoutSize = R2(reg::kDsclRecoutSize);
            const uint32_t svMpcSize = R2(reg::kDsclMpcSize), svLbCtrl = R2(reg::kDsclLbMemoryCtrl);
            const uint32_t svPerLinePre = R2(reg::kHubpreqPerLineDelPre), svPerLine = R2(reg::kHubpreqPerLineDel);
            const uint32_t svTtu0 = R2(reg::kHubpreqTtuCntl0), svTtu1 = R2(reg::kHubpreqTtuCntl1);

            const uint32_t hubpClean = (svHubpCntl & bit::kHubpConfigMask) & ~(bit::kHubpBlankEn | bit::kHubpTtuDisable);
            const uint32_t dim = static_cast<uint32_t>(s.hActive) | (static_cast<uint32_t>(s.vActive) << 16);
            const uint32_t parts = lbPartitions(s.hActive);
            const uint32_t newLb = (svLbCtrl & 0x0000ffffu) | (parts << 24) | (parts << 16);
            const uint32_t newPitchReg = (svPitch & 0xffff0000u) | (nativePitch - 1u);
            const uint32_t newPerLinePre = scaleU32(svPerLinePre, s.hActive, s.viewportWidth);
            const uint32_t newPerLine = scaleU32(svPerLine, s.hActive, s.viewportWidth);
            const uint32_t newTtu0 = (svTtu0 & 0xff800000u) | (scaleU32(svTtu0 & 0x007fffffu, s.viewportWidth, s.hActive) & 0x007fffffu);
            const uint32_t newTtu1 = scaleU32(svTtu1, s.viewportWidth, s.hActive);

            // Blank HUBP0, lock OTG0 master update, reprogram HUBP0 + DSCL0 + HUBPREQ0 to 1:1 native.
            W2(reg::kHubp0Cntl, hubpClean | bit::kHubpBlankEn);
            for (int i = 0; i < 50; i++) {
                const uint32_t hc = R2(reg::kHubp0Cntl);
                if ((hc & bit::kHubpNoOutstandingReq) && (hc & bit::kHubpInBlank)) break;
                IOSleep(1);
            }
            W2(kOtg0Lock, 1u);
            W2(0x05e9u, 0u); W2(0x05ebu, 0u); W2(0x05edu, 0u); W2(0x05efu, 0u);
            W2(0x05eau, dim); W2(0x05ecu, dim); W2(0x05eeu, dim); W2(0x05f0u, dim);
            W2(reg::kHubpreqPitch, newPitchReg);
            W2(kDsclSclMode, 0u);
            W2(kDsclTapCtrl, 0u);
            W2(kDsclCtrl, 0u);
            W2(kDsclHRatio, 0u); W2(kDsclHInit, 0x01000000u);
            W2(kDsclVRatio, 0u); W2(kDsclVInit, 0x01000000u); W2(kDsclVInitBot, 0x01000000u);
            W2(kDsclRecoutStart, 0u);
            W2(reg::kDsclRecoutSize, dim);
            W2(reg::kDsclMpcSize, dim);
            W2(reg::kDsclLbMemoryCtrl, newLb);
            W2(reg::kDsclLbMemoryCtrl, newLb);
            W2(reg::kHubpreqPerLineDelPre, newPerLinePre);
            W2(reg::kHubpreqPerLineDel, newPerLine);
            W2(reg::kHubpreqTtuCntl0, newTtu0);
            W2(reg::kHubpreqTtuCntl1, newTtu1);
            W2(reg::kOptcInputGlobalControl, (R2(reg::kOptcInputGlobalControl) & bit::kOptcConfigMask) | bit::kOptcUnderflowClear);
            W2(kOtg0Lock, 0u);
            W2(reg::kHubp0Cntl, hubpClean | bit::kHubpUnderflowClear);
            W2(reg::kHubp0Cntl, hubpClean);

            // Wait two frames and verify native viewport + zero HUBP0 underflow.
            uint32_t uf0 = 0, uf = 0;
            bool framesAdvanced = (dcn::readFrameCounter(dev, reader, 0, &uf0) == dcn::Error::Ok);
            if (framesAdvanced) {
                const uint64_t lim = rn_now_ns() + 120000000ull;
                do { IODelay(200); if (dcn::readFrameCounter(dev, reader, 0, &uf) != dcn::Error::Ok) { framesAdvanced = false; break; } }
                while (((uf - uf0) & dcn::kFrameMask) < 2u && rn_now_ns() < lim);
                if (((uf - uf0) & dcn::kFrameMask) < 2u) framesAdvanced = false;
            }
            dcn::Snapshot sCheck {};
            const uint32_t hubpAfter = R2(reg::kHubp0Cntl);
            const bool underflow = (hubpAfter & bit::kHubpUnderflowStatus) != 0u;
            const bool snapOk = framesAdvanced && !underflow &&
                                dcn::snapshot(dev, reader, 0, sCheck) == dcn::Error::Ok &&
                                !sCheck.updateLocked &&
                                sCheck.viewportWidth == s.hActive && sCheck.viewportHeight == s.vActive &&
                                sCheck.pitchPixels == nativePitch;
            if (snapOk) {
                const uint32_t oldW = s.viewportWidth, oldH = s.viewportHeight;
                s = sCheck;
                scaled = false;
                bytes = nativeBytes;
                setProperty("gop-unscaled", 1ull, 32);
                const char *const gn[] = {"h_total", "v_total", "h_active", "v_active", "viewport_w", "viewport_h", "pitch_px", "format", "swizzle", "dcc", "surface_lo", "surface_hi", "timing_agrees"};
                const uint32_t gv[] = {s.hTotal, s.vTotal, s.hActive, s.vActive, s.viewportWidth, s.viewportHeight, s.pitchPixels, s.pixelFormat, s.swizzle, s.dccEnabled,
                                       static_cast<uint32_t>(s.surfaceMcAddress), static_cast<uint32_t>(s.surfaceMcAddress >> 32), s.timingAgrees};
                rnPublish(this, "gop-pipe", gn, gv, sizeof(gn) / sizeof(gn[0]));
                IOLog("RedNavi: GOP pipe 0 unscaled %ux%u -> %ux%u (pitch %u, %llu bytes)\n", oldW, oldH, s.viewportWidth, s.viewportHeight, s.pitchPixels * 4, bytes);
            } else {
                // Roll back cleanly to UEFI GOP scaled state.
                W2(reg::kHubp0Cntl, hubpClean | bit::kHubpBlankEn);
                for (int i = 0; i < 50; i++) {
                    const uint32_t hc = R2(reg::kHubp0Cntl);
                    if ((hc & bit::kHubpNoOutstandingReq) && (hc & bit::kHubpInBlank)) break;
                    IOSleep(1);
                }
                W2(kOtg0Lock, 1u);
                W2(0x05e9u, svPriStart); W2(0x05eau, svPriDim);
                W2(0x05ebu, svPriStartC); W2(0x05ecu, svPriDimC);
                W2(0x05edu, svSecStart); W2(0x05eeu, svSecDim);
                W2(0x05efu, svSecStartC); W2(0x05f0u, svSecDimC);
                W2(reg::kHubpreqPitch, svPitch);
                W2(kDsclSclMode, svSclMode); W2(kDsclTapCtrl, svTapCtrl); W2(kDsclCtrl, svDsclCtrl);
                W2(kDsclHRatio, svHRatio); W2(kDsclHInit, svHInit);
                W2(kDsclVRatio, svVRatio); W2(kDsclVInit, svVInit); W2(kDsclVInitBot, svVInitBot);
                W2(kDsclRecoutStart, svRecoutStart); W2(reg::kDsclRecoutSize, svRecoutSize);
                W2(reg::kDsclMpcSize, svMpcSize);
                W2(reg::kDsclLbMemoryCtrl, svLbCtrl); W2(reg::kDsclLbMemoryCtrl, svLbCtrl);
                W2(reg::kHubpreqPerLineDelPre, svPerLinePre); W2(reg::kHubpreqPerLineDel, svPerLine);
                W2(reg::kHubpreqTtuCntl0, svTtu0); W2(reg::kHubpreqTtuCntl1, svTtu1);
                W2(kOtg0Lock, 0u);
                W2(reg::kHubp0Cntl, hubpClean | bit::kHubpUnderflowClear);
                W2(reg::kHubp0Cntl, hubpClean);
                setProperty("gop-unscaled", 0ull, 32);
                IOLog("RedNavi: GOP pipe 0 unscale rollback (frames=%d underflow=%d hubp=0x%08x)\n", framesAdvanced ? 1 : 0, underflow ? 1 : 0, hubpAfter);
            }
        }
    }
    rn_mode m {};
    m.pclk_khz = static_cast<uint32_t>((static_cast<uint64_t>(s.hTotal) * s.vTotal * 1000000ull + periodNs / 2) / periodNs);
    m.hactive = static_cast<uint16_t>(s.hActive); m.hfp = static_cast<uint16_t>(s.hFrontPorch); m.hsync = static_cast<uint16_t>(s.hSyncWidth);
    m.hbp = static_cast<uint16_t>(s.hBackPorch); m.htotal = static_cast<uint16_t>(s.hTotal);
    m.vactive = static_cast<uint16_t>(s.vActive); m.vfp = static_cast<uint16_t>(s.vFrontPorch); m.vsync = static_cast<uint16_t>(s.vSyncWidth);
    m.vbp = static_cast<uint16_t>(s.vBackPorch); m.vtotal = static_cast<uint16_t>(s.vTotal);
    m.hsync_pos = s.hSyncPositive; m.vsync_pos = s.vSyncPositive; m.preferred = 1;
    m.refresh_hz = static_cast<uint16_t>((1000000000ull + periodNs / 2) / periodNs);
    selMode = m;
    selPitch = s.pitchPixels;
    selIndex = -1;
    scanoutBase = off;
    inheritPipe = true;
    gopScaled = scaled;
    gopFbWidth = s.viewportWidth;
    gopFbHeight = s.viewportHeight;
    {
        uint32_t flipArg = 1u;
        bootArg("rednavi_inherit_flip", &flipArg, sizeof(flipArg));
        const uint64_t flipStride = (bytes + 0xFFFFFull) & ~0xFFFFFull;
        dcn321FlipEnabled = (flipArg != 0u && rn_dcn_is_321(asic) && !scaled && s.pitchPixels == s.hActive &&
                             bar0 && kRNScanoutVramOff + 2ull * flipStride <= kRNCursorVramOff &&
                             kRNScanoutVramOff + 2ull * flipStride <= static_cast<uint64_t>(bar0->getLength()));
        setProperty("inherit-flip", dcn321FlipEnabled ? kOSBooleanTrue : kOSBooleanFalse);
    }
    const RNFbMode one = {gopFbWidth, gopFbHeight, m.refresh_hz, 0};
    if (OSData *d = OSData::withBytes(&one, sizeof(one))) { setProperty("fb-modes", d); d->release(); }
    setProperty("fb-current-mode", 0ull, 32);
    setProperty("fb-width", gopFbWidth, 32);
    setProperty("fb-height", gopFbHeight, 32);
    setProperty("fb-pitch", selPitch * 4, 32);
    setProperty("fb-refresh", m.refresh_hz, 32);
    rn_mode fbTiming = selMode;
    if (gopScaled) { fbTiming.hactive = static_cast<uint16_t>(gopFbWidth); fbTiming.vactive = static_cast<uint16_t>(gopFbHeight); }
    if (OSData *t = OSData::withBytes(&fbTiming, sizeof(fbTiming))) { setProperty("fb-timing", t); t->release(); }
    setProperty("fb-scanout-phys", static_cast<uint64_t>(bar0->getPhysicalAddress()) + off, 64);
    if (!gopScaled && kRNCursorVramOff + kRNCursorVramSize <= static_cast<uint64_t>(bar0->getLength())) {
        if (!cursor[0].map) {
            cursor[0].md = IODeviceMemory::withSubRange(bar0, kRNCursorVramOff, kRNCursorVramSize);
            cursor[0].map = cursor[0].md ? cursor[0].md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        }
        if (cursor[0].map) setProperty("cursor-hw", kOSBooleanTrue);
    }
    if (rn_dcn_is_321(asic)) {
        uint32_t b1 = 0;
        if (ipBase(kRNHwIdDmu, &b1, 1)) dcn321DetectAndReadEdid(b1, b2);
    }
    setProperty("fb-inherit", "GOP pipe 0");
    IOLog("RedNavi: GOP pipe: %ux%u@%u, pitch %u, VRAM 0x%llx (%llu bytes), pixel clock %u kHz\n", m.hactive, m.vactive, m.refresh_hz, selPitch * 4, off, bytes, m.pclk_khz);
    fbReady = true;
    setProperty("display-mode", rn_display_mode_name(RN_DISPLAY_INHERIT));
    // Keep display-fixed-mode=true on an inherited GOP pipe: surface resolution and stride stay fixed,
    // and rn_display::orderedInheritStart() requires it so RedNaviAccel2 and RedNaviFB stay in
    // OrderedInherit mode. RedNaviFB's fixedModeQueryAlias still checks modeCount == 1, so multi-mode
    // same-resolution refresh-rate lists are queried individually rather than aliased to mode 1.
    setProperty("display-fixed-mode", kOSBooleanTrue);
    // Defer publishing rednavi-fb-ready until GPU queues are ready (or rednavi_gop_noaccel=1),
    // so AMDRedNaviFB never kills IONDRVFramebuffer when acceleration failed or did not run.
    inheritFbPending = true;
    return true;
}

bool RedNaviProbe::dcn321I2cTransfer(uint32_t b2, uint32_t line, uint8_t addr7, const uint8_t *wrBuf, uint32_t wrLen,
                                     uint8_t *rdBuf, uint32_t rdLen) {
    using namespace rn_navi33::modeset;
    if (line >= 5 || (wrLen == 0 && rdLen == 0) || wrLen > 64 || rdLen > 64) return false;
    if ((wrLen && !wrBuf) || (rdLen && !rdBuf) || !regs) return false;
    bool dead = false;
    auto R = [&](uint32_t d) -> uint32_t {
        const uint64_t off = (static_cast<uint64_t>(b2) + d) * 4;
        if (off + 4 > regs->getLength()) { dead = true; return 0xffffffffu; }
        const uint32_t v = rd(static_cast<uint32_t>(off));
        if (v == 0xffffffffu) dead = true;
        return v;
    };
    auto W = [&](uint32_t d, uint32_t v) {
        const uint64_t off = (static_cast<uint64_t>(b2) + d) * 4;
        if (!dead && off + 4 <= regs->getLength()) wr(static_cast<uint32_t>(off), v);
    };
    const uint32_t arb = R(reg::kDcI2cArbitration);
    const uint32_t st = R(reg::kDcI2cSwStatus);
    if (dead) return false;
    if ((st & bit::kI2cSwStatusMask) != 0 || (arb & bit::kI2cDmcuUseReq) ||
        (arb & bit::kI2cRegRwCntlStatusMask) == bit::kI2cRegRwDmcuOnly) return false;
    const uint32_t speed0 = R(reg::kDcI2cDdcSpeedBase + line * 2);
    const uint32_t setup0 = R(reg::kDcI2cDdcSetupBase + line * 2);
    const uint32_t ctl0 = R(reg::kDcI2cControl);
    const uint32_t pwr0 = R(reg::kDioMemPwrCtrl);
    const uint32_t pwrSt0 = R(reg::kDioMemPwrStatus);
    if (dead) return false;
    const bool speedChanged = (speed0 >> 16) == 0u;
    bool pwrChanged = false;
    if ((pwr0 & bit::kDioI2cLightSleepForce) || (pwrSt0 & bit::kDioI2cMemPwrState)) {
        W(reg::kDioMemPwrCtrl, (pwr0 & ~bit::kDioI2cLightSleepForce) | bit::kDioI2cLightSleepDis);
        pwrChanged = true;
        bool powered = false;
        for (int i = 0; i < 5; i++) {
            if (!(R(reg::kDioMemPwrStatus) & bit::kDioI2cMemPwrState)) { powered = true; break; }
            IOSleep(1);
        }
        if (dead) return false;
        if (!powered) { W(reg::kDioMemPwrCtrl, pwr0); return false; }
    }
    const uint32_t arbAcquire = (arb & ~(bit::kI2cSwDoneUsing | bit::kI2cAbortBits)) | bit::kI2cSwUseReq;
    W(reg::kDcI2cArbitration, arbAcquire);
    W(reg::kDcI2cArbitration, arbAcquire);
    const uint32_t arbCheck = R(reg::kDcI2cArbitration);
    if (dead || (arbCheck & bit::kI2cRegRwCntlStatusMask) == bit::kI2cRegRwDmcuOnly) {
        if (pwrChanged) W(reg::kDioMemPwrCtrl, pwr0);
        return false;
    }
    W(reg::kDcI2cControl, (ctl0 & ~(bit::kI2cGo | bit::kI2cSoftReset | bit::kI2cSendReset |
                                    bit::kI2cTransactionCountMask | bit::kI2cDdcSelectMask)) |
                          bit::kI2cSwStatusReset | (line << 8));
    if (speedChanged) W(reg::kDcI2cDdcSpeedBase + line * 2, 0x03e80002u);
    W(reg::kDcI2cDdcSetupBase + line * 2,
      (setup0 & ~bit::kI2cSetupDriveAndDelayMask) | bit::kI2cSetupEnable |
      ((setup0 & bit::kI2cSetupTimeLimitMask) ? 0u : (0x30u << 24)));
    W(reg::kDcI2cArbitration, R(reg::kDcI2cArbitration) & ~(bit::kI2cNoQueuedSwGo | bit::kI2cSwPriorityMask |
                                                            bit::kI2cSwDoneUsing | bit::kI2cAbortBits));
    if (dead) return false;
    uint32_t n = 0, written = 0;
    auto data = [&](uint8_t byte) {
        W(reg::kDcI2cData, (written == 0 ? bit::kI2cIndexWrite : 0u) | (static_cast<uint32_t>(byte) << 8));
        written++;
    };
    if (wrLen > 0) {
        W(reg::kDcI2cTransactionBase + n, i2cTransaction(false, rdLen == 0, wrLen));
        data(static_cast<uint8_t>(static_cast<uint32_t>(addr7) << 1));
        for (uint32_t i = 0; i < wrLen; i++) data(wrBuf[i]);
        n++;
    }
    if (rdLen > 0) {
        W(reg::kDcI2cTransactionBase + n, i2cTransaction(true, true, rdLen));
        data(static_cast<uint8_t>((static_cast<uint32_t>(addr7) << 1) | 1u));
        n++;
    }
    W(reg::kDcI2cControl, (R(reg::kDcI2cControl) & ~(bit::kI2cGo | bit::kI2cSoftReset | bit::kI2cSendReset |
                                                     bit::kI2cSwStatusReset | bit::kI2cTransactionCountMask)) |
                          ((n - 1) << 20));
    W(reg::kDcI2cControl, R(reg::kDcI2cControl) | bit::kI2cGo);
    uint32_t st2 = 0;
    for (int i = 0; i < 100 && !dead; i++) {
        IOSleep(1);
        st2 = R(reg::kDcI2cSwStatus);
        if ((st2 & bit::kI2cSwStatusMask) != bit::kI2cSwStatusUsedBySw &&
            (st2 & (bit::kI2cSwDone | bit::kI2cSwFailMask))) break;
    }
    const bool ok = !dead && (st2 & bit::kI2cSwDone) && !(st2 & bit::kI2cSwFailMask);
    if (ok && rdLen > 0) {
        W(reg::kDcI2cData, bit::kI2cIndexWrite | (written << 16) | bit::kI2cDataRead);
        for (uint32_t i = 0; i < rdLen; i++) {
            const uint32_t v = R(reg::kDcI2cData);
            if (v == 0xffffffffu) { dead = true; break; }
            rdBuf[i] = static_cast<uint8_t>((v >> 8) & 0xffu);
        }
    }
    const uint32_t stEnd = R(reg::kDcI2cSwStatus);
    W(reg::kDcI2cControl, (R(reg::kDcI2cControl) & ~bit::kI2cGo) | bit::kI2cSwStatusReset |
                          (((stEnd & bit::kI2cSwStatusMask) == bit::kI2cSwStatusUsedBySw) ? bit::kI2cSoftReset : 0u));
    W(reg::kDcI2cControl, ctl0 & ~bit::kI2cGo);
    W(reg::kDcI2cDdcSetupBase + line * 2, setup0);
    if (speedChanged) W(reg::kDcI2cDdcSpeedBase + line * 2, speed0);
    W(reg::kDcI2cArbitration, (R(reg::kDcI2cArbitration) & ~(bit::kI2cSwUseReq | bit::kI2cAbortBits)) | bit::kI2cSwDoneUsing);
    if (pwrChanged) W(reg::kDioMemPwrCtrl, pwr0);
    return ok && !dead;
}

bool RedNaviProbe::dcn321I2cReadBlock(uint32_t b2, uint32_t line, uint8_t segment, uint8_t offset, uint8_t *buf, uint32_t len) {
    if (!buf || !len || len > 128) return false;
    for (uint32_t pos = 0; pos < len; pos += 16) {
        const uint32_t chunk = (len - pos) < 16 ? (len - pos) : 16;
        if (segment) {
            uint8_t seg = segment;
            if (!dcn321I2cTransfer(b2, line, 0x30u, &seg, 1, nullptr, 0)) return false;
        }
        const uint8_t off = static_cast<uint8_t>(offset + pos);
        if (!dcn321I2cTransfer(b2, line, 0x50u, &off, 1, buf + pos, chunk)) return false;
    }
    return true;
}

// Capability-gated DCN 3.2.1 active link inventory (always read-only) plus opt-in
// EDID discovery over HDMI DDC (rednavi_dcn321_edid=1). Does not touch DCN 3.2.0.
void RedNaviProbe::dcn321DetectAndReadEdid(uint32_t b1, uint32_t b2) {
    using namespace rn_navi33::modeset;
    const auto read = [&](uint32_t base, uint32_t regOff) -> uint32_t {
        const uint64_t off = (static_cast<uint64_t>(base) + regOff) * 4;
        return off + 4 <= regs->getLength() ? rd(static_cast<uint32_t>(off)) : 0xffffffffu;
    };
    ActiveLink found {};
    uint32_t linkCount = 0, activePipes = 0;
    for (uint32_t be = 0; be < 5; be++) {
        const uint32_t sym = read(b1, reg::kSymClkEnable[be]);
        if (sym == 0xffffffffu || !(sym & 1u)) continue;
        const uint32_t beCntl = read(b2, reg::kDig0BeCntl + be * reg::kDigStride);
        const uint32_t beEn = read(b2, reg::kDig0BeEnCntl + be * reg::kDigStride);
        const int fe = activeStreamEncoder(beCntl, beEn);
        if (fe < 0) continue;
        const uint32_t feCntl = read(b2, reg::kDig0FeCntl + static_cast<uint32_t>(fe) * reg::kDigStride);
        if (rn_navi33::multipipe::otgPipeForFeCntl(feCntl) >= 0) activePipes++;
        ActiveLink link {};
        if (decodeActiveDig(static_cast<uint8_t>(be), feCntl, beCntl, beEn, &link)) {
            ++linkCount;
            found = linkCount == 1 ? link : ActiveLink {};
        }
    }
    const char *const ln[] = {"active_pipes", "links", "link_type", "dig", "hpd", "dig_mode"};
    const uint32_t lv[] = {activePipes, linkCount, static_cast<uint32_t>(found.type), found.dig, found.hpdSel, found.digMode};
    rnPublish(this, "dcn321-link", ln, lv, sizeof(lv) / sizeof(lv[0]));

    if (linkCount == 1 && found.valid) dcn321Link = found;
    uint32_t edidArg = 0;
    if (!bootArg("rednavi_dcn321_edid", &edidArg, sizeof(edidArg)) || edidArg != 1u) return;
    if (linkCount != 1 || !found.valid) return;

    uint8_t ddc = 0xffu;
    uint8_t raw[512] {};
    bool ok = false;
    uint32_t bytes = 0;
    rn_edid_info info {};
    static const uint8_t kHeader[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};

    if (dpSstRoute(found)) {
        uint32_t auxCtls[5] {};
        for (uint32_t i = 0; i < 5u; i++) auxCtls[i] = read(b2, reg::kAux0Control + i * reg::kAuxStride);
        int auxEng = dpAuxEngine(auxCtls, found.hpdSel);
        if (auxEng < 0 || auxEng >= 5) auxEng = found.hpdSel < 5u ? static_cast<int>(found.hpdSel) : -1;
        if (auxEng < 0) return;
        ddc = static_cast<uint8_t>(auxEng);
        found.dp.aux = ddc;

        // Ensure AUX pad is in AUX mode and points to this DP connector's HPD pin.
        const uint32_t maskReg = (b2 + 0x28d0u + ddc * 4u) * 4u;
        const uint32_t ctrlReg = (b2 + 0x291du) * 4u;
        const uint32_t cntlReg = (b2 + reg::kAux0Control + ddc * reg::kAuxStride) * 4u;
        const uint32_t rxReg = cntlReg + 0x0bu * 4u;
        const uint32_t padMask = rd(maskReg), padCtrl = rd(ctrlReg), auxCntl = rd(cntlReg);
        wr(maskReg, (padMask & ~((1u << 0) | (1u << 8))) | (1u << 4) | (1u << 12) | (1u << 16));
        wr(ctrlReg, padCtrl & ~(1u << (12u + ddc)));
        wr(rxReg, rd(rxReg) | (1u << 16));
        const uint32_t cntl = (auxCntl & ~(7u << 20)) | (static_cast<uint32_t>(found.hpdSel) << 20);
        wr(cntlReg, cntl | (1u << 0) | (1u << 4));
        for (int i = 0; i < 100 && !(rd(cntlReg) & (1u << 5)); i++) IODelay(10);
        wr(cntlReg, (rd(cntlReg) | (1u << 0)) & ~(1u << 4));
        for (int i = 0; i < 100 && (rd(cntlReg) & (1u << 5)); i++) IODelay(10);

        // Populate current DP link + DTO calibration for live DP SST modesetting.
        uint8_t dpcd[16] {}, linkCfg[2] {};
        uint32_t st = 0, rep = 0;
        for (int r = 0; r < 5; r++) { if (auxTransfer(ddc, 0x90, 0, dpcd, 16, &st, &rep)) break; IOSleep(2); }
        for (int r = 0; r < 5; r++) { if (auxTransfer(ddc, 0x90, 0x100, linkCfg, 2, &st, &rep)) break; IOSleep(2); }
        found.dp.dtoPhase = read(b1, reg::kDpDto0Phase);
        found.dp.dtoModulo = read(b1, reg::kDpDto0Modulo);
        dcn321DpBootTwoPix = ((read(b1, reg::kOtgPixelRateDiv) & bit::kOtg0DivK2Mask) == bit::kOtg0DivK2By2);
        found.dp.bootPixelClockKhz = selMode.pclk_khz;
        found.dp.bitsPerPixel = 24u;
        found.dp.width = selMode.hactive;
        found.dp.height = selMode.vactive;
        found.dp.maxRate = dpcd[1];
        found.dp.maxLanes = dpcd[2] & 0x1fu;
        found.dp.rate = dp8b10bRate(linkCfg[0]) ? linkCfg[0] : dpcd[1];
        found.dp.lanes = (linkCfg[1] & 0x1fu) ? static_cast<uint8_t>(linkCfg[1] & 0x1fu) : static_cast<uint8_t>(dpcd[2] & 0x1fu);

        auto auxEdidBlock = [&](uint8_t offset, uint8_t *dst, uint32_t len) -> bool {
            uint32_t s = 0, rp = 0;
            uint8_t offByte = offset;
            bool offOk = false;
            for (int t = 0; t < 8 && !offOk; t++) {
                offOk = auxTransfer(ddc, 0x40, 0x50, &offByte, 1, &s, &rp);
                if (!offOk) IOSleep(2);
            }
            if (!offOk) return false;
            for (uint32_t pos = 0; pos < len; pos += 16) {
                const uint32_t chunk = (len - pos) < 16 ? (len - pos) : 16;
                const uint32_t act = (pos + chunk < len) ? 0x50u : 0x10u;
                bool chunkOk = false;
                for (int t = 0; t < 8 && !chunkOk; t++) {
                    chunkOk = auxTransfer(ddc, act, 0x50, dst + pos, chunk, &s, &rp);
                    if (!chunkOk) IODelay(500);
                }
                if (!chunkOk) return false;
            }
            return true;
        };
        bool blk0Ok = false;
        for (int attempt = 0; attempt < 3 && !blk0Ok; attempt++) {
            if (attempt > 0) IOSleep(10);
            if (auxEdidBlock(0, raw, 128) && memcmp(raw, kHeader, sizeof(kHeader)) == 0) blk0Ok = true;
        }
        if (blk0Ok) {
            uint8_t sum = 0;
            for (int i = 0; i < 128; i++) sum = static_cast<uint8_t>(sum + raw[i]);
            if (sum == 0) {
                ok = true;
                bytes = 128;
                if (raw[126] >= 1 && auxEdidBlock(128, raw + 128, 128)) {
                    uint8_t extSum = 0;
                    for (int i = 128; i < 256; i++) extSum = static_cast<uint8_t>(extSum + raw[i]);
                    if (extSum == 0) bytes = 256;
                }
            }
        }
    } else {
        uint32_t speed[5] {};
        for (uint32_t i = 0; i < 5; i++) speed[i] = read(b2, reg::kDcI2cDdcSpeedBase + i * 2);
        ddc = pickDdcLine(read(b2, reg::kDcI2cControl), speed);
        if (ddc >= 5u) return;
        ok = dcn321I2cReadBlock(b2, ddc, 0, 0, raw, 128) || dcn321I2cReadBlock(b2, ddc, 0, 0, raw, 128);
        uint8_t sum = 0;
        if (ok && memcmp(raw, kHeader, sizeof(kHeader)) == 0) {
            for (int i = 0; i < 128; i++) sum = static_cast<uint8_t>(sum + raw[i]);
            ok = (sum == 0);
        } else {
            ok = false;
        }
        if (ok) {
            uint32_t blocks = 1;
            const uint32_t ext = raw[126] > 3 ? 3 : raw[126];
            for (uint32_t b = 1; b <= ext; b++) {
                const uint8_t seg = static_cast<uint8_t>(b / 2), off = static_cast<uint8_t>((b % 2) * 128);
                if (!dcn321I2cReadBlock(b2, ddc, seg, off, raw + b * 128, 128) &&
                    !dcn321I2cReadBlock(b2, ddc, seg, off, raw + b * 128, 128)) break;
                blocks++;
            }
            bytes = 128 * blocks;
        }
    }
    if (ok && bytes >= 128 && rn_edid_parse(raw, bytes, &info) == 0) {
        edidInfo = info;
        if (OSData *ed = OSData::withBytes(raw, bytes)) { setProperty("edid", ed); ed->release(); }
        if (info.mode_count > 0) dcn321PrepareModeset(b1, b2, found, ddc, bytes);
    }
    const char *const en[] = {"ok", "ddc_line", "bytes", "modes", "manufacturer", "product", "max_tmds_mhz", "max_frl_rate"};
    const uint32_t ev[] = {ok ? 1u : 0u, ddc, bytes, info.mode_count, info.manufacturer, info.product, info.max_tmds_mhz, info.max_frl_rate};
    rnPublish(this, "dcn321-edid", en, ev, sizeof(ev) / sizeof(ev[0]));
}

bool RedNaviProbe::dcn321GuardArmed() {
    IORegistryEntry *opt = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opt) return false;
    OSObject *prop = opt->getProperty("rednavi-modeset-guard");
    bool armed = false;
    if (OSString *s = OSDynamicCast(OSString, prop)) {
        const char *c = s->getCStringNoCopy();
        armed = c && strncmp(c, "armed", 5) == 0;
    } else if (OSData *d = OSDynamicCast(OSData, prop)) {
        const uint8_t *b = static_cast<const uint8_t *>(d->getBytesNoCopy());
        armed = d->getLength() >= 5 && memcmp(b, "armed", 5) == 0;
    }
    opt->release();
    return armed;
}

void RedNaviProbe::dcn321GuardSet(const char *state) {
    IORegistryEntry *opt = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opt) return;
    if (OSString *str = OSString::withCString(state)) {
        opt->setProperty("rednavi-modeset-guard", str);
        str->release();
    }
    opt->release();
}

bool RedNaviProbe::dcn321AttachDmub(uint32_t b2) {
    using namespace rn_navi33::modeset;
    auto R = [&](uint32_t d) { return rd((b2 + d) * 4); };
    DmubRegs d {};
    d.cntl = R(reg::kDmubCntl);
    d.scratch0 = R(reg::kDmubScratch0);
    d.inboxBase = R(reg::kDmubInbox1Base);
    d.inboxSize = R(reg::kDmubInbox1Size);
    d.inboxWptr = R(reg::kDmubInbox1Wptr);
    d.inboxRptr = R(reg::kDmubInbox1Rptr);
    d.region4OffLo = R(reg::kDmubRegion4OffLo);
    d.region4OffHi = R(reg::kDmubRegion4OffHi);
    d.region4Top = R(reg::kDmubRegion4Top);
    d.cw4Base = R(reg::kDmubCw4Base);
    d.cw4Top = R(reg::kDmubCw4Top);
    d.cw4OffLo = R(reg::kDmubCw4OffLo);
    d.cw4OffHi = R(reg::kDmubCw4OffHi);
    uint64_t off = 0;
    DmubAttach result = resolveInbox(d, kRNVramMcBase, static_cast<uint64_t>(vramMbytes) << 20, &off);
    if (result == DmubAttach::Ok) {
        const uint32_t last = static_cast<uint32_t>((static_cast<uint64_t>(d.inboxWptr) + d.inboxSize - 64u) % d.inboxSize);
        if ((vramRead(off + last) & 0xffu) != 128u) result = DmubAttach::NoHistory;
    }
    if (result == DmubAttach::Ok) {
        dcn321DmubUp = true;
        dcn321DmubDmu = b2;
        dcn321DmubMailbox = off;
        dcn321DmubRbSize = d.inboxSize;
    }
    const char *const n[] = {"result", "cntl", "scratch0", "inbox_base", "inbox_size", "wptr", "rptr", "mailbox_low", "mailbox_high"};
    const uint32_t v[] = {static_cast<uint32_t>(result), d.cntl, d.scratch0, d.inboxBase, d.inboxSize,
                          d.inboxWptr, d.inboxRptr, static_cast<uint32_t>(off & 0xffffffffu), static_cast<uint32_t>(off >> 32)};
    rnPublish(this, "dcn321-dmub", n, v, sizeof(v) / sizeof(v[0]));
    return dcn321DmubUp;
}

bool RedNaviProbe::dcn321DmubCmd(const uint8_t *cmd) {
    if (!dcn321DmubUp || !cmd || !dcn321DmubRbSize || (dcn321DmubRbSize % 64u) != 0u) return false;
    const uint32_t wpReg = (dcn321DmubDmu + rn_navi33::modeset::reg::kDmubInbox1Wptr) * 4;
    const uint32_t rpReg = (dcn321DmubDmu + rn_navi33::modeset::reg::kDmubInbox1Rptr) * 4;
    for (int i = 0; i < 50; i++) {
        if (rd(wpReg) == rd(rpReg)) break;
        IOSleep(1);
    }
    const uint32_t wp = rd(wpReg);
    if (wp != rd(rpReg)) return false;
    const uint64_t slotAddr = dcn321DmubMailbox + (wp % dcn321DmubRbSize);
    for (uint32_t i = 0; i < 64; i += 4) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < 4; k++) v |= static_cast<uint32_t>(cmd[i + k]) << (8u * k);
        vramWrite(slotAddr + i, v);
    }
    const uint32_t newWp = (wp + 64u) % dcn321DmubRbSize;
    wr(wpReg, newWp);
    for (int i = 0; i < 1000; i++) {
        if (rd(rpReg) == newWp) return true;
        IOSleep(1);
    }
    return false;
}

bool RedNaviProbe::dcn321ScdcWriteTmds(uint32_t b2, uint32_t line, uint8_t config) {
    using namespace rn_navi33::modeset;
    if (line >= 5u || !dcn321Link.hdmiScdcPresent) return false;
    return scdc::configureTmds(
        config, false,
        [&](uint8_t regAddr, uint8_t *value) {
            return dcn321I2cTransfer(b2, line, scdc::kI2cAddr7, &regAddr, 1, value, 1);
        },
        [&](uint8_t regAddr, uint8_t value) {
            const uint8_t pkt[2] = {regAddr, value};
            return dcn321I2cTransfer(b2, line, scdc::kI2cAddr7, pkt, 2, nullptr, 0);
        });
}

bool RedNaviProbe::dcn321MeasureTiming(uint32_t b2, rn_mode &out) {
    namespace dcn = rn_navi33::dcn321;
    out = {};
    if (!asic || !regs) return false;
    dcn::Device dev;
    dev.dcnVersion = (static_cast<uint32_t>(asic->dcn.major) << 16) | (static_cast<uint32_t>(asic->dcn.minor) << 8) | asic->dcn.rev;
    dev.segment2Dwords = b2;
    dev.barDwords = regs->getLength() / 4;
    dev.livePipeKnown = dev.safeReadConfirmed = true;
    dcn::Reader reader;
    reader.context = this;
    reader.read32 = [](void *ctx, uint64_t off, uint32_t *v) -> bool {
        RedNaviProbe *self = static_cast<RedNaviProbe *>(ctx);
        if (off + 4 > self->regs->getLength()) return false;
        *v = self->rd(static_cast<uint32_t>(off));
        return true;
    };
    dcn::Snapshot s;
    if (dcn::snapshot(dev, reader, 0, s) != dcn::Error::Ok || !s.timingAgrees) return false;
    uint32_t f0 = 0, f = 0;
    if (dcn::readFrameCounter(dev, reader, 0, &f0) != dcn::Error::Ok) return false;
    uint64_t limit = rn_now_ns() + 100000000ull;
    do { IODelay(20); dcn::readFrameCounter(dev, reader, 0, &f); } while (f == f0 && rn_now_ns() < limit);
    if (f == f0) return false;
    const uint64_t t0 = rn_now_ns();
    f0 = f;
    limit = t0 + 250000000ull;
    do { IODelay(20); dcn::readFrameCounter(dev, reader, 0, &f); } while (((f - f0) & dcn::kFrameMask) < 4 && rn_now_ns() < limit);
    const uint32_t frames = (f - f0) & dcn::kFrameMask;
    if (!frames) return false;
    const uint64_t periodNs = (rn_now_ns() - t0) / frames;
    if (periodNs < 2000000ull || periodNs > 50000000ull) return false;
    out.pclk_khz = static_cast<uint32_t>((static_cast<uint64_t>(s.hTotal) * s.vTotal * 1000000ull + periodNs / 2) / periodNs);
    out.hactive = static_cast<uint16_t>(s.hActive); out.hfp = static_cast<uint16_t>(s.hFrontPorch);
    out.hsync = static_cast<uint16_t>(s.hSyncWidth); out.hbp = static_cast<uint16_t>(s.hBackPorch);
    out.htotal = static_cast<uint16_t>(s.hTotal);
    out.vactive = static_cast<uint16_t>(s.vActive); out.vfp = static_cast<uint16_t>(s.vFrontPorch);
    out.vsync = static_cast<uint16_t>(s.vSyncWidth); out.vbp = static_cast<uint16_t>(s.vBackPorch);
    out.vtotal = static_cast<uint16_t>(s.vTotal);
    out.hsync_pos = s.hSyncPositive; out.vsync_pos = s.vSyncPositive;
    out.refresh_hz = static_cast<uint16_t>((1000000000ull + periodNs / 2) / periodNs);
    return true;
}

void RedNaviProbe::dcn321PublishModeset(uint32_t reason) {
    const char *const n[] = {"ready", "reason", "link_type", "dig", "fe", "hpd", "ddc_line", "max_tmds_khz",
                             "dispclk_khz", "dmub_ok", "dmub_rb_size", "modes", "current"};
    const uint32_t v[] = {dcn321ModesetReady ? 1u : 0u, reason, static_cast<uint32_t>(dcn321Link.type),
                          dcn321Link.dig, dcn321Link.fe, dcn321Link.hpdSel, dcn321Link.ddcLine,
                          dcn321Link.maxTmdsKhz, dcn321DispclkKhz, dcn321DmubUp ? 1u : 0u,
                          dcn321DmubRbSize, dcn321ModeCount, dcn321CurModeIdx};
    rnPublish(this, "dcn321-modeset", n, v, sizeof(v) / sizeof(v[0]));
}

// Capability-gated DCN 3.2.1 live HDMI TMDS modeset (resolution + refresh rate):
//   rednavi_dcn321_modeset=1: probe-only (attach DMUB, capture baseline, publish dcn321-modeset/candidates)
//   rednavi_dcn321_modeset=2: expose multi-mode fb-modes/fb-mode-timings fitting the inherited GOP slot (keeping display-fixed-mode=true for OrderedInherit)
// Every advertised mode fits within dcn321SlotCapacityBytes, so no VRAM reallocation is needed.
void RedNaviProbe::dcn321PrepareModeset(uint32_t b1, uint32_t b2, const rn_navi33::modeset::ActiveLink &link,
                                        uint8_t ddcLine, uint32_t edidBytes) {
    using namespace rn_navi33::modeset;
    // Verified Linux RX 7600 capture value (DENTIST_DISPCLK_CNTL 0x2e192d2d in rx7600-gigabyte/dcn_pipe.txt).
    constexpr uint32_t kDcn321SafeDispclkKhz = 373913u;
    static_assert(sizeof(Dcn321FbMode) == sizeof(RNFbMode), "fb mode entry layout mismatch");
    uint32_t arg = 0;
    if (!bootArg("rednavi_dcn321_modeset", &arg, sizeof(arg)) || arg == 0u) return;
    if (dcn321GuardArmed()) { dcn321PublishModeset(static_cast<uint32_t>(Reason::Guard)); return; }
    if (gopScaled) {
        dcn321Link = link;
        dcn321Link.ddcLine = ddcLine;
        dcn321AttachDmub(b2);
        // Still capture Pipe 0 baseline registers so secondary Pipe 1 bring-up can scale HUBP1/OTG1 cleanly.
        auto rd2 = [&](uint32_t off) { return rd((b2 + off) * 4u); };
        dcn321Baseline = PipeBaseline {};
        dcn321Baseline.valid = true;
        dcn321Baseline.mode = selMode;
        dcn321Baseline.dentistDispclk = rd((b1 + reg::kDentistDispclkCntl) * 4u);
        dcn321Baseline.otgHSyncCntl = rd2(reg::kOtg0HSyncACntl);
        dcn321Baseline.otgVSyncCntl = rd2(reg::kOtg0VSyncACntl);
        dcn321Baseline.otgVStartup = rd2(reg::kOtg0VStartup);
        dcn321Baseline.otgVUpdate = rd2(reg::kOtg0VUpdate);
        dcn321Baseline.otgVReady = rd2(reg::kOtg0VReady);
        dcn321Baseline.vtgControl = rd2(reg::kVtg0Control);
        dcn321Baseline.hubpreqPitch = rd2(reg::kHubpreqPitch);
        dcn321Baseline.hubpreqBlankOff0 = rd2(reg::kHubpreqBlankOffset0);
        dcn321Baseline.hubpreqBlankOff1 = rd2(reg::kHubpreqBlankOffset1);
        dcn321Baseline.hubpreqDstDim = rd2(reg::kHubpreqDstDimensions);
        dcn321Baseline.hubpreqDstAfterScaler = rd2(reg::kHubpreqDstAfterScaler);
        dcn321Baseline.hubpreqVblank1 = rd2(reg::kHubpreqVblankParams1);
        dcn321Baseline.hubpreqVblank3 = rd2(reg::kHubpreqVblankParams3);
        dcn321Baseline.hubpreqNom1 = rd2(reg::kHubpreqNomParams1);
        dcn321Baseline.hubpreqNom5 = rd2(reg::kHubpreqNomParams5);
        dcn321Baseline.hubpreqTtuQosWm = rd2(reg::kHubpreqTtuQosWm);
        dcn321Baseline.hubpreqGlobalTtuCntl = rd2(reg::kHubpreqGlobalTtuCntl);
        dcn321Baseline.hubpreqTtuCntl0 = rd2(reg::kHubpreqTtuCntl0);
        dcn321Baseline.hubpreqTtuCntl1 = rd2(reg::kHubpreqTtuCntl1);
        dcn321Baseline.hubpreqPerLineDelPre = rd2(reg::kHubpreqPerLineDelPre);
        dcn321Baseline.hubpreqPerLineDel = rd2(reg::kHubpreqPerLineDel);
        dcn321Baseline.hubpreqRefToPix = rd2(reg::kHubpreqRefFreqToPix);
        dcn321Baseline.dsclLbCtrl = rd2(reg::kDsclLbMemoryCtrl);
        dcn321DispclkKhz = dispclkKhz(dcn321Baseline.dentistDispclk);
        dcn321PublishModeset(static_cast<uint32_t>(Reason::TimingDisagrees));
        return;
    }
    const bool isDp = dpSstRoute(link);
    if (!link.valid || (!isDp && link.type != LinkType::Hdmi) || !edidBytes || !selMode.hactive || !selMode.vactive) {
        dcn321PublishModeset(static_cast<uint32_t>(Reason::UnsupportedRoute));
        return;
    }
    trace("dcn321: dmub");
    if (!isDp && !dcn321AttachDmub(b2)) {
        dcn321PublishModeset(static_cast<uint32_t>(Reason::NoDmub));
        trace("dcn321: nodmub");
        return;
    }
    if (isDp) dcn321AttachDmub(b2);   // best-effort for DP link retrain if needed
    trace("dcn321: baseline");
    dcn321Link = link;
    dcn321Link.ddcLine = ddcLine;
    dcn321Link.dpTrainAllowed = isDp;
    dcn321Link.hdmiScdcAllowed = !isDp;
    dcn321Link.hdmiFrlAllowed = false;
    dcn321Link.hdmiScdcPresent = (edidInfo.scdc_present != 0u);
    dcn321Link.hdmiLte340Scramble = (edidInfo.lte_340mcsc_scramble != 0u);
    dcn321Link.hdmiMaxFrlRate = edidInfo.max_frl_rate;
    dcn321Link.maxTmdsKhz = isDp ? 0u : tmdsLimitKhz(dcn321Link.type, edidInfo.max_tmds_mhz,
                                                     dcn321Link.hdmiScdcPresent && dcn321Link.hdmiScdcAllowed);

    auto R1 = [&](uint32_t d) { return rd((b1 + d) * 4); };
    auto R2 = [&](uint32_t d) { return rd((b2 + d) * 4); };
    dcn321Baseline = PipeBaseline {};
    dcn321Baseline.valid = true;
    dcn321Baseline.mode = selMode;
    dcn321Baseline.otgHSyncCntl = R2(reg::kOtg0HSyncACntl);
    dcn321Baseline.otgVSyncCntl = R2(reg::kOtg0VSyncACntl);
    dcn321Baseline.otgVStartup = R2(reg::kOtg0VStartup);
    dcn321Baseline.otgVUpdate = R2(reg::kOtg0VUpdate);
    dcn321Baseline.otgVReady = R2(reg::kOtg0VReady);
    dcn321Baseline.vtgControl = R2(reg::kVtg0Control);
    dcn321Baseline.hubpreqPitch = R2(reg::kHubpreqPitch);
    dcn321Baseline.hubpreqBlankOff0 = R2(reg::kHubpreqBlankOffset0);
    dcn321Baseline.hubpreqBlankOff1 = R2(reg::kHubpreqBlankOffset1);
    dcn321Baseline.hubpreqDstDim = R2(reg::kHubpreqDstDimensions);
    dcn321Baseline.hubpreqDstAfterScaler = R2(reg::kHubpreqDstAfterScaler);
    dcn321Baseline.hubpreqVblank1 = R2(reg::kHubpreqVblankParams1);
    dcn321Baseline.hubpreqVblank3 = R2(reg::kHubpreqVblankParams3);
    dcn321Baseline.hubpreqNom1 = R2(reg::kHubpreqNomParams1);
    dcn321Baseline.hubpreqNom5 = R2(reg::kHubpreqNomParams5);
    dcn321Baseline.hubpreqTtuQosWm = R2(reg::kHubpreqTtuQosWm);
    dcn321Baseline.hubpreqGlobalTtuCntl = R2(reg::kHubpreqGlobalTtuCntl);
    dcn321Baseline.hubpreqTtuCntl0 = R2(reg::kHubpreqTtuCntl0);
    dcn321Baseline.hubpreqTtuCntl1 = R2(reg::kHubpreqTtuCntl1);
    dcn321Baseline.hubpreqPerLineDel = R2(reg::kHubpreqPerLineDel);
    dcn321Baseline.hubpreqPerLineDelPre = R2(reg::kHubpreqPerLineDelPre);
    dcn321Baseline.hubpreqRefToPix = R2(reg::kHubpreqRefFreqToPix);
    dcn321Baseline.dentistDispclk = R1(reg::kDentistDispclkCntl);
    const bool dentistValid = dcn321Baseline.dentistDispclk != 0xffffffffu;
    dcn321DispclkKhz = dentistValid ? dispclkKhz(dcn321Baseline.dentistDispclk) : 0u;
    const uint32_t availDispclkKhz = dentistValid
        ? (dcn321DispclkKhz > kDcn321SafeDispclkKhz ? dcn321DispclkKhz : kDcn321SafeDispclkKhz)
        : 0u;

    int matched = -1;
    for (unsigned i = 0; i < edidInfo.mode_count; i++) {
        if (sameTiming(selMode, edidInfo.modes[i])) { matched = static_cast<int>(i); break; }
    }
    const rn_mode e0 = (matched >= 0) ? edidInfo.modes[matched] : selMode;
    dcn321Baseline.mode = e0;
    dcn321ModeTimings[0] = e0;
    dcn321FbModes[0] = {e0.hactive, e0.vactive, e0.refresh_hz, 0};
    dcn321ModeCount = 1;
    dcn321CurModeIdx = 0;

    dcn321SlotCapacityBytes = static_cast<uint64_t>(selPitch) * 4u * selMode.vactive;
    for (unsigned i = 0; i < edidInfo.mode_count && dcn321ModeCount < RN_EDID_MAX_MODES; i++) {
        if (static_cast<int>(i) == matched) continue;
        const rn_mode &em = edidInfo.modes[i];
        if (em.refresh_hz == 0) continue;
        if (!isDp && !tmdsModeFitsLink(dcn321Link, em.pclk_khz)) continue;
        if (!availDispclkKhz || !modeSupportedOnLink(dcn321Link, em, dcn321SlotCapacityBytes, availDispclkKhz)) continue;
        bool dup = false;
        for (uint32_t k = 0; k < dcn321ModeCount; k++) {
            const rn_mode &e = dcn321ModeTimings[k];
            if (e.hactive == em.hactive && e.vactive == em.vactive && e.refresh_hz == em.refresh_hz) { dup = true; break; }
        }
        if (dup) continue;
        const uint32_t idx = dcn321ModeCount++;
        dcn321ModeTimings[idx] = em;
        dcn321FbModes[idx] = {em.hactive, em.vactive, em.refresh_hz, idx};
    }

    if (dcn321ModeCount > 0) {
        if (OSData *cd = OSData::withBytes(dcn321FbModes, dcn321ModeCount * sizeof(Dcn321FbMode))) {
            setProperty("dcn321-mode-candidates", cd);
            cd->release();
        }
    }
    if (arg >= 2u && dcn321ModeCount > 1) {
        if (OSData *d = OSData::withBytes(dcn321FbModes, dcn321ModeCount * sizeof(Dcn321FbMode))) {
            setProperty("fb-modes", d);
            d->release();
        }
        if (OSData *mt = OSData::withBytes(dcn321ModeTimings, dcn321ModeCount * sizeof(rn_mode))) {
            setProperty("fb-mode-timings", mt);
            mt->release();
        }
        setProperty("fb-current-mode", 0ull, 32);
        dcn321ModesetReady = true;
    }
    dcn321PublishModeset(static_cast<uint32_t>(Reason::Ok));
    trace("dcn321: done");
    IOLog("RedNavi: DCN 3.2.1 modeset: arg=%u %u mode(s) ready=%d (max_tmds=%u kHz, dispclk=%u/%u kHz, slot=%llu bytes)\n",
          arg, dcn321ModeCount, dcn321ModesetReady ? 1 : 0, dcn321Link.maxTmdsKhz, dcn321DispclkKhz, availDispclkKhz, dcn321SlotCapacityBytes);
}

bool RedNaviProbe::dcn321ProgramMode(const rn_mode &m, rn_mode *measured, bool writeSize, bool restoring) {
    using namespace rn_navi33::modeset;
    if (measured) *measured = {};
    uint32_t b1 = 0, b2 = 0;
    const bool haveB1 = ipBase(kRNHwIdDmu, &b1, 1);
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return false;
    if (!haveB1 && static_cast<uint64_t>(m.pclk_khz) * 10175ull > static_cast<uint64_t>(dcn321DispclkKhz) * 10000ull)
        return false;
    auto R2 = [&](uint32_t d) { return rd((b2 + d) * 4); };
    auto W2 = [&](uint32_t d, uint32_t v) { wr((b2 + d) * 4, v); };
    auto waitFor = [&](uint32_t regOff, uint32_t mask, uint32_t want, int ms) {
        for (int i = 0; i < ms; i++) {
            if ((R2(regOff) & mask) == want) return true;
            IOSleep(1);
        }
        return (R2(regOff) & mask) == want;
    };
    const uint32_t so = dcn321Link.fe * reg::kDigStride;
    const uint32_t fifoReg = reg::kDig0FifoCtrl0 + so;
    const uint32_t hdmiCtrlReg = reg::kDig0HdmiControl + so;
    const uint32_t dpPixFmtReg = reg::kDp0PixelFormat + so;
    const uint32_t dpMsaColorReg = reg::kDp0MsaColorimetry + so;
    const uint32_t dpStreamReg = reg::kDp0StreamCntl + so;
    const uint32_t dpSteerReg = reg::kDp0SteerFifo + so;
    const uint32_t dpVidTimingReg = reg::kDp0VidTiming + so;
    const uint32_t dpVidNReg = reg::kDp0VidN + so;
    const uint32_t dpVidMReg = reg::kDp0VidM + so;
    const uint32_t dpMsaReg = reg::kDp0MsaTiming + so;
    const uint8_t dpBootRate = dcn321Link.dp.rate;
    const uint8_t dpBootLanes = dcn321Link.dp.lanes;
    uint32_t dpRetrained = 0, dpTrainOk = 1, dpDpcdOk = 0, dpDpcd03 = 0, dpPicked = 0;
    uint32_t dpReqRate = 0, dpReqLanes = 0, dpTxFail = 0, dpSymAfter = 0;
    uint32_t dpCrTries = 0, dpEqTries = 0, dpFallbacks = 0;
    const bool isDp = dpSstRoute(dcn321Link);
    bool dpTwoPix = dcn321DpBootTwoPix;
    const uint8_t tmdsConfig = isDp ? 0u : scdcTmdsConfigByte(dcn321Link, m.pclk_khz);
    const bool scramble = !isDp && (tmdsConfig & scdc::kTmdsScramblingEn) != 0u;
    const bool highClockRatio = !isDp && (tmdsConfig & scdc::kTmdsClockRatio40) != 0u;
    if (!isDp && highClockRatio && !tmdsModeFitsLink(dcn321Link, m.pclk_khz)) return false;

    bool ok = true;
    uint32_t failedStep = 0, underflow = 0, framesAdvancing = 0;
    uint32_t dentistBefore = haveB1 ? rd((b1 + reg::kDentistDispclkCntl) * 4) : 0u;
    uint32_t dentistAfter = dentistBefore;
    auto failAt = [&](uint32_t step) { if (ok) { ok = false; failedStep = step; } };
    uint8_t cmd[64] {};
    ComputedRegs r = computeModeRegs(dcn321Baseline, m);
    if (writeSize && dcn321Baseline.dsclLbCtrl == 0) {
        const uint32_t lb = R2(reg::kDsclLbMemoryCtrl);
        if (lb == 0xffffffffu) return false;
        dcn321Baseline.dsclLbCtrl = lb;
        r = computeModeRegs(dcn321Baseline, m);
    }

    if (isDp) {
        W2(dpStreamReg, R2(dpStreamReg) & ~1u);
        waitFor(dpStreamReg, 1u << 16, 0, 100);
    }

    const uint32_t hubp0 = R2(reg::kHubp0Cntl);
    const uint32_t hubpClean = (hubp0 & bit::kHubpConfigMask) & ~(bit::kHubpBlankEn | bit::kHubpTtuDisable);
    W2(reg::kHubp0Cntl, hubpClean | bit::kHubpBlankEn);
    for (int i = 0; i < 50; i++) {
        const uint32_t hc = R2(reg::kHubp0Cntl);
        if ((hc & bit::kHubpNoOutstandingReq) && (hc & bit::kHubpInBlank)) break;
        IOSleep(1);
    }

    const uint32_t otg0 = R2(reg::kOtg0Control);
    const uint32_t vtg0 = R2(reg::kVtg0Control);
    W2(reg::kOtg0Control, (otg0 & bit::kOtgConfigMask) | bit::kOtgDisablePointVblank);
    W2(reg::kVtg0Control, vtg0 & ~bit::kVtgEnable);
    if (!waitFor(reg::kOtg0ClockControl, bit::kOtgBusy, 0, 200)) {
        W2(reg::kVtg0Control, vtg0 | bit::kVtgEnable);
        W2(reg::kOtg0Control, (otg0 & bit::kOtgConfigMask) | bit::kOtgMasterEn);
        W2(reg::kHubp0Cntl, hubpClean);
        if (isDp) W2(dpStreamReg, R2(dpStreamReg) | 1u);
        failedStep = 2;
        ok = false;
    }

    if (ok && isDp) {
        W2(fifoReg, R2(fifoReg) & ~bit::kFifoEnable);
    }

    if (ok && !isDp) {
        buildTransmitterCmd(cmd, dcn321Link, kTransmitterDisable, 0);
        if (!dcn321DmubCmd(cmd)) {
            W2(reg::kVtg0Control, vtg0 | bit::kVtgEnable);
            W2(reg::kOtg0Control, (otg0 & bit::kOtgConfigMask) | bit::kOtgMasterEn);
            W2(reg::kHubp0Cntl, hubpClean);
            failedStep = 3;
            ok = false;
        }
    }

    if (ok) {
        if (!isDp) {
            const uint32_t current = R2(hdmiCtrlReg);
            const bool haveControl = current != 0xffffffffu;
            const bool wasScrambled = haveControl && (current & (bit::kHdmiDataScrambleEn | bit::kHdmiClockChannelRate));
            const bool requireScdc = tmdsConfig != 0u || wasScrambled;
            const bool sinkConfigured = haveControl && dcn321ScdcWriteTmds(b2, dcn321Link.ddcLine, tmdsConfig);
            if (requireScdc && !sinkConfigured) {
                failAt(16);
            } else if (haveControl) {
                const uint32_t next = computeHdmiControlReg(current, scramble, highClockRatio);
                if (next != current) W2(hdmiCtrlReg, next);
            }
        }
        if (ok) {
            if (haveB1) {
                dentistBefore = rd((b1 + reg::kDentistDispclkCntl) * 4);
                if (dentistBefore == 0xffffffffu) {
                    failAt(17);
                } else {
                    int dentistChanged = 0;
                    const uint32_t nextDentist = rn_dispclk_register(dentistBefore, &m, &dentistChanged);
                    if (dentistChanged) {
                        wr((b1 + reg::kDentistDispclkCntl) * 4, nextDentist);
                        IOSleep(5);
                    }
                    dentistAfter = rd((b1 + reg::kDentistDispclkCntl) * 4);
                    const uint32_t effKhz = dentistAfter != 0xffffffffu ? dispclkKhz(dentistAfter) : 0u;
                    if (effKhz) dcn321DispclkKhz = effKhz;
                    if (static_cast<uint64_t>(m.pclk_khz) * 10175ull > static_cast<uint64_t>(effKhz) * 10000ull)
                        failAt(17);
                }
            }
        }
        if (ok) {
            if (isDp) {
                // DCN 3.2.1 DIO DP_STEER_FIFO drains at symclk (= rate * 27 MHz).
                // In 1-pix/cycle mode pclk must stay below symclk; in 2-pix/cycle mode
                // (dcn32_is_dp_dig_pixel_rate_div_policy, requires even H timings), DIO runs at pclk/2
                // so 1920x1080@144 (325.67 MHz -> 162.84 MHz DIO) fits cleanly over 4-lane HBR (270 MHz).
                const bool hTimingEven = ((m.hactive | m.htotal | m.hfp | m.hsync | m.hbp) & 1u) == 0u;
                auto linkCarriesDio = [&](uint8_t rate, uint8_t lanes, uint32_t pclkKhz, uint8_t bpp) -> bool {
                    if (!rn_navi33::dp_train::configCarriesMode(rate, lanes, pclkKhz, bpp)) return false;
                    const uint64_t symclkKhz = static_cast<uint64_t>(rate) * 27000ull;
                    const uint64_t dioPclkKhz = hTimingEven ? ((static_cast<uint64_t>(pclkKhz) + 1ull) / 2ull)
                                                            : static_cast<uint64_t>(pclkKhz);
                    return dioPclkKhz * 100ull <= symclkKhz * 98ull;
                };
                if (!linkCarriesDio(dcn321Link.dp.rate, dcn321Link.dp.lanes, m.pclk_khz, dcn321Link.dp.bitsPerPixel)) {
                    auto auxRd = [&](uint32_t addr, uint8_t *buf, uint32_t len) -> bool {
                        for (int t = 0; t < 6; t++) {
                            if (dpcdRead(dcn321Link.dp.aux, addr, buf, len)) return true;
                            IODelay(500);
                        }
                        return false;
                    };
                    auto auxWr = [&](uint32_t addr, const uint8_t *buf, uint32_t len) -> bool {
                        for (int t = 0; t < 6; t++) {
                            if (dpcdWrite(dcn321Link.dp.aux, addr, buf, len)) return true;
                            IODelay(500);
                        }
                        return false;
                    };
                    uint8_t dpcd[16] {};
                    rn_navi33::dp_train::SinkCaps caps {};
                    uint8_t reqRate = 0, reqLanes = 0;
                    bool picked = false;
                    const bool gotDpcd = auxRd(0, dpcd, 16);
                    dpDpcdOk = gotDpcd ? 1u : 0u;
                    dpDpcd03 = static_cast<uint32_t>(dpcd[0]) | (static_cast<uint32_t>(dpcd[1]) << 8) |
                               (static_cast<uint32_t>(dpcd[2]) << 16) | (static_cast<uint32_t>(dpcd[3]) << 24);
                    if (dcn321DmubUp && gotDpcd && rn_navi33::dp_train::parseSinkCaps(dpcd, &caps)) {
                        // Prefer full lane count at lowest link rate whose symclk > pclk (e.g. 4-lane HBR2 for 1080p144).
                        static constexpr uint8_t kRatesAsc[4] = {
                            rn_navi33::dp_train::kRateRbr, rn_navi33::dp_train::kRateHbr,
                            rn_navi33::dp_train::kRateHbr2, rn_navi33::dp_train::kRateHbr3
                        };
                        static constexpr uint8_t kLanesDesc[3] = {4u, 2u, 1u};
                        for (uint8_t rt : kRatesAsc) {
                            if (rt > caps.maxLinkRate) continue;
                            for (uint8_t ln : kLanesDesc) {
                                if (ln > caps.maxLaneCount) continue;
                                if (linkCarriesDio(rt, ln, m.pclk_khz, dcn321Link.dp.bitsPerPixel)) {
                                    reqRate = rt; reqLanes = ln; picked = true; break;
                                }
                            }
                            if (picked) break;
                        }
                    }
                    dpPicked = picked ? 1u : 0u;
                    dpReqRate = reqRate;
                    dpReqLanes = reqLanes;
                    if (!picked) {
                        dpTrainOk = 0;
                        failAt(4);
                    } else {
                        dpRetrained = 1;
                        const uint8_t phy = dcn321Link.dig;
                        const uint32_t dig = dcn321Link.dig;
                        const uint32_t digBeCntl = (b2 + reg::kDig0BeCntl + dig * reg::kDigStride) * 4u;
                        const uint32_t digBeEnCntl = (b2 + reg::kDig0BeEnCntl + dig * reg::kDigStride) * 4u;
                        const uint32_t dpLinkCntl = (b2 + rn_navi33::dp_train::kRegDpLinkCntl + dig * reg::kDigStride) * 4u;
                        const uint32_t dpConfig = (b2 + rn_navi33::dp_train::kRegDpConfig + dig * reg::kDigStride) * 4u;
                        const uint32_t dpDphyCntl = (b2 + rn_navi33::dp_train::kRegDpDphyCntl + dig * reg::kDigStride) * 4u;
                        const uint32_t dpPatSel = (b2 + rn_navi33::dp_train::kRegDpDphyTrainingPatternSel + dig * reg::kDigStride) * 4u;
                        const uint32_t dpScram = (b2 + rn_navi33::dp_train::kRegDpDphyScramCntl + dig * reg::kDigStride) * 4u;
                        auto upd = [&](uint32_t regByte, uint32_t mask, uint32_t val) { wr(regByte, (rd(regByte) & ~mask) | (val & mask)); };
                        auto sendDpTx = [&](uint8_t action, uint8_t modeOrLane, uint8_t lanes, uint32_t symclk10k) -> bool {
                            uint8_t txCmd[64] {};
                            txCmd[0] = 128; txCmd[1] = 1; txCmd[3] = 60;
                            txCmd[4 + 0] = phy; txCmd[4 + 1] = action; txCmd[4 + 2] = modeOrLane; txCmd[4 + 3] = lanes;
                            memcpy(txCmd + 4 + 4, &symclk10k, 4);
                            txCmd[4 + 8] = static_cast<uint8_t>(dcn321Link.hpdSel + 1u);
                            txCmd[4 + 10] = (action == 1) ? 0 : 19;
                            txCmd[4 + 11] = (action == 11) ? 0xf6 : 0xf4;
                            return dcn321DmubCmd(txCmd);
                        };
                        bool phyActive = true, phyTouched = false;
                        uint8_t activeRate = dcn321Link.dp.rate, activeLanes = dcn321Link.dp.lanes;
                        auto setPhy = [&](uint8_t rate, uint8_t lanes, const uint8_t swing[4], const uint8_t pre[4]) -> bool {
                            const uint32_t symclk10k = static_cast<uint32_t>(rate) * 2700u;
                            if (!phyActive || rate != activeRate || lanes != activeLanes) {
                                phyTouched = true;
                                uint8_t d3 = 2, d0 = 1, ds = (dpcd[3] & 1u) ? 0x10u : 0x00u;
                                auxWr(0x600, &d3, 1);
                                if (phyActive && !sendDpTx(0, 0, activeLanes, 0)) { dpTxFail = 1; return false; }
                                if (!sendDpTx(1, 0, lanes, symclk10k)) { dpTxFail = 2; return false; }
                                dpSymAfter = haveB1 ? rd((b1 + reg::kSymClkEnable[phy]) * 4u) : 1u;
                                if (haveB1 && !(dpSymAfter & 1u)) { dpTxFail = 3; return false; }
                                upd(digBeCntl, 7u << 28, static_cast<uint32_t>(dcn321Link.hpdSel) << 28);
                                upd(digBeCntl, 0x7Fu << 8, 1u << (8u + dcn321Link.fe));
                                upd(digBeCntl, 0xFu << 16, 0);
                                upd(digBeEnCntl, 1u, 1u);
                                upd(dpConfig, 3u, static_cast<uint32_t>(lanes - 1u));
                                upd(dpScram, 1u << 4, 1u << 4);
                                auxWr(0x600, &d0, 1);
                                IOSleep(10);
                                uint8_t tps0 = 0;
                                auxWr(0x102, &tps0, 1);
                                auxWr(0x107, &ds, 1);
                                phyActive = true; activeRate = rate; activeLanes = lanes;
                            }
                            for (uint8_t i = 0; i < lanes; i++) {
                                sendDpTx(11, rn_navi33::dp_train::encodeLaneDrive(swing[i], pre[i]), lanes, symclk10k);
                            }
                            return true;
                        };
                        auto setPat = [&](uint8_t dpcdTps) {
                            if (dpcdTps == rn_navi33::dp_train::kTpsDisable) {
                                upd(dpLinkCntl, 1u << 4, 1u << 4);
                                return;
                            }
                            uint32_t hwPat = rn_navi33::dp_train::kHwPatTps1;
                            if (dpcdTps == rn_navi33::dp_train::kTps2) hwPat = rn_navi33::dp_train::kHwPatTps2;
                            else if (dpcdTps == rn_navi33::dp_train::kTps3) hwPat = rn_navi33::dp_train::kHwPatTps3;
                            else if (dpcdTps == rn_navi33::dp_train::kTps4) hwPat = rn_navi33::dp_train::kHwPatTps4;
                            upd(dpPatSel, 3u, hwPat);
                            upd(dpLinkCntl, 1u << 4, 0);
                            upd(dpDphyCntl, 1u << 16, 0);
                        };
                        auto delayUs = [&](uint32_t us) { if (us >= 1000u) IOSleep((us + 999u) / 1000u); else IODelay(us); };
                        rn_navi33::dp_train::TrainResult tr = rn_navi33::dp_train::trainLink(
                            caps, reqRate, reqLanes, auxRd, auxWr, setPhy, setPat, delayUs);
                        dpCrTries = tr.crAttempts;
                        dpEqTries = tr.eqAttempts;
                        dpFallbacks = tr.fallbackCount;
                        dpTrainOk = (tr.ok && linkCarriesDio(tr.trainedRate, tr.trainedLanes, m.pclk_khz, dcn321Link.dp.bitsPerPixel)) ? 1u : 0u;
                        if (dpTrainOk) {
                            dcn321Link.dp.rate = tr.trainedRate;
                            dcn321Link.dp.lanes = tr.trainedLanes;
                        } else {
                            // Safety: if PHY rate was changed, restore boot link rate so 60 Hz rollback always lights the screen!
                            if (phyTouched && (activeRate != dpBootRate || activeLanes != dpBootLanes)) {
                                rn_navi33::dp_train::TrainResult rb = rn_navi33::dp_train::trainLink(
                                    caps, dpBootRate, dpBootLanes, auxRd, auxWr, setPhy, setPat, delayUs);
                                if (rb.ok) { dcn321Link.dp.rate = rb.trainedRate; dcn321Link.dp.lanes = rb.trainedLanes; }
                            }
                            failAt(4);
                        }
                    }
                }
                const bool needTwoPix = hTimingEven &&
                    (static_cast<uint64_t>(m.pclk_khz) * 100ull > static_cast<uint64_t>(dcn321Link.dp.rate) * 27000ull * 98ull);
                dpTwoPix = needTwoPix || (dcn321DpBootTwoPix && hTimingEven);
                if (ok && haveB1) {
                    const uint32_t basePhase = dpDtoPhase(dcn321Link.dp, m.pclk_khz);
                    uint32_t phase = basePhase;
                    if (dpTwoPix && !dcn321DpBootTwoPix) phase = (basePhase + 1u) / 2u;
                    else if (!dpTwoPix && dcn321DpBootTwoPix) phase = (basePhase <= 0x7fffffffu) ? (basePhase * 2u) : 0u;
                    if (!phase) {
                        failAt(4);
                    } else {
                        const uint32_t curDiv = rd((b1 + reg::kOtgPixelRateDiv) * 4u);
                        const uint32_t wantDiv = (curDiv & ~(bit::kOtg0DivK1Mask | bit::kOtg0DivK2Mask)) |
                                                 (dpTwoPix ? bit::kOtg0DivK2By2 : bit::kOtg0DivK2By4);
                        if (wantDiv != curDiv) wr((b1 + reg::kOtgPixelRateDiv) * 4u, wantDiv);
                        wr((b1 + reg::kDpDto0Phase) * 4u, phase);
                        if (wantDiv != curDiv) {
                            // dccg32_trigger_dio_fifo_resync(): write DISPCLK WDIVIDER = RDIVIDER
                            const uint32_t dent = rd((b1 + reg::kDentistDispclkCntl) * 4u);
                            const uint32_t rdiv = (dent & bit::kDentistRdivMask) >> bit::kDentistRdivShift;
                            if (dent != 0xffffffffu && rdiv != 0u) {
                                wr((b1 + reg::kDentistDispclkCntl) * 4u, (dent & ~bit::kDentistWdivMask) | rdiv);
                                IOSleep(1);
                            }
                        }
                    }
                }
            } else {
                buildSetPixelClockCmd(cmd, dcn321Link, m.pclk_khz);
                if (!dcn321DmubCmd(cmd)) failAt(4);
            }
        }
    }

    if (ok) {
        W2(reg::kOtg0HTotal, r.otgHTotal);
        W2(reg::kOtg0HBlankStartEnd, r.otgHBlankStartEnd);
        W2(reg::kOtg0HSyncA, r.otgHSyncA);
        W2(reg::kOtg0HSyncACntl, r.otgHSyncACntl);
        W2(reg::kOtg0VTotal, r.otgVTotal);
        W2(reg::kOtg0VBlankStartEnd, r.otgVBlankStartEnd);
        W2(reg::kOtg0VSyncA, r.otgVSyncA);
        W2(reg::kOtg0VSyncACntl, r.otgVSyncACntl);
        W2(reg::kOtg0VStartup, r.otgVStartup);
        W2(reg::kOtg0VUpdate, r.otgVUpdate);
        W2(reg::kOtg0VReady, r.otgVReady);

        W2(reg::kHubpreqBlankOffset0, r.blankOffset0);
        W2(reg::kHubpreqBlankOffset1, r.blankOffset1);
        W2(reg::kHubpreqDstDimensions, r.dstDimensions);
        W2(reg::kHubpreqDstAfterScaler, r.dstAfterScaler);
        W2(reg::kHubpreqVblankParams1, r.vblank1);
        W2(reg::kHubpreqVblankParams3, r.vblank3);
        W2(reg::kHubpreqNomParams1, r.nom1);
        W2(reg::kHubpreqNomParams5, r.nom5);
        W2(reg::kHubpreqTtuQosWm, r.ttuQosWm);
        W2(reg::kHubpreqGlobalTtuCntl, r.globalTtuCntl);
        const uint32_t dramCtl0 = R2(reg::kDchubbubArbDramStateCntl);
        const uint32_t uclkWmA = R2(reg::kDchubbubArbUclkPstateWmA);
        const uint32_t dramCtl = computeDramStateCntl(dramCtl0, r.globalTtuCntl, uclkWmA, uclkLocked);
        if (dramCtl != dramCtl0) W2(reg::kDchubbubArbDramStateCntl, dramCtl);
        W2(reg::kHubpreqTtuCntl0, r.ttuCntl0);
        W2(reg::kHubpreqTtuCntl1, r.ttuCntl1);
        W2(reg::kHubpreqPerLineDelPre, r.perLineDelPre);
        W2(reg::kHubpreqPerLineDel, r.perLineDel);
        W2(reg::kHubpreqRefFreqToPix, r.refFreqToPix);
        if (writeSize) {
            constexpr uint32_t kFlipImmediate = 1u << 1;
            W2(reg::kHubpPriViewportDim, r.viewportDim);
            W2(reg::kHubpSecViewportDim, r.viewportDim);
            W2(reg::kHubpreqPitch, r.pitchReg);
            W2(reg::kDsclRecoutSize, r.viewportDim);
            W2(reg::kDsclMpcSize, r.viewportDim);
            W2(reg::kDsclLbMemoryCtrl, r.dsclLbCtrl);
            const uint64_t mc = kRNVramMcBase + scanoutBase;
            W2(reg::kHubpreqFlipControl, R2(reg::kHubpreqFlipControl) & ~kFlipImmediate);
            W2(reg::kHubpreqSurfaceHigh, static_cast<uint32_t>(mc >> 32));
            W2(reg::kHubpreqSurfaceLow, static_cast<uint32_t>(mc));
        }
        if (isDp) {
            uint32_t msa[4] {};
            dpMsaTiming(m, msa);
            for (uint32_t i = 0; i < 4u; i++) W2(dpMsaReg + i, msa[i]);
            // Match enc32_stream_encoder_dp_unblank(): disable auto M/N, seed N & M,
            // then enable M/N generation with DP_VID_N_MUL=1 for 2-pixel-per-cycle mode.
            W2(dpVidTimingReg, R2(dpVidTimingReg) & ~bit::kDpMnGenerate);
            W2(dpVidNReg, kDpVideoN);
            W2(dpVidMReg, dpVideoM(dcn321Link.dp.rate, m.pclk_khz));
            W2(dpVidTimingReg, (R2(dpVidTimingReg) & ~bit::kDpNMultiply) | bit::kDpMnGenerate |
                               (dpTwoPix ? bit::kDpNMultiply2 : 0u));
            // UEFI GOP may boot DP in 10 bpc (30 bpp), which overflows HBRx4 at 1080p120/144
            // (325.67 MHz * 30 = 9.77 Gbps > 8.64 Gbps). RedNavi scanout is 8 bpc ARGB8888 (24 bpp),
            // so program 8 bpc on DP_PIXEL_FORMAT (0x01<<24), DP_MSA_COLORIMETRY (MISC0 8bpc), and FMT0.
            W2(dpPixFmtReg, (R2(dpPixFmtReg) & ~(bit::kDpPixelPerCycle2 | bit::kDpComponentDepthMask)) |
                            bit::kDpComponentDepth8bpc |
                            (dpTwoPix ? bit::kDpPixelPerCycle2 : 0u));
            W2(dpMsaColorReg, (R2(dpMsaColorReg) & ~bit::kDpMsaMisc0BpcMask) | bit::kDpMsaMisc0Bpc8);
            const uint32_t fmtCur = R2(reg::kFmtBitDepthControl[0]);
            const DeepColorRegs dc8 = computeDeepColorRegs(false, fmtCur, 0u, 0u, 0u, 0u);
            W2(reg::kFmtBitDepthControl[0], dc8.fmtBitDepthControl);
            W2(fifoReg, (R2(fifoReg) & ~bit::kFifoOutputPixelMode) |
                        (dpTwoPix ? bit::kFifoOutputPixelMode : 0u));
        }
        W2(reg::kOptcInputGlobalControl, (R2(reg::kOptcInputGlobalControl) & bit::kOptcConfigMask) | bit::kOptcUnderflowClear);
    }

    W2(reg::kVtg0Control, (ok ? r.vtgControl : vtg0) | bit::kVtgEnable);
    const uint32_t otgBase = (otg0 & bit::kOtgConfigMask) & ~bit::kOtgOutMuxMask;
    W2(reg::kOtg0Control, otgBase | bit::kOtgOutMuxDio | bit::kOtgMasterEn);
    if (!waitFor(reg::kOtg0Control, bit::kOtgCurrentMasterEnState, bit::kOtgCurrentMasterEnState, 200)) failAt(7);

    auto fifoReset = [&]() {
        uint32_t f = R2(fifoReg) & bit::kFifoConfigMask;
        f = (f & ~bit::kFifoReadStartLevelMask) | bit::kFifoReadStartLevel7;
        f &= ~bit::kFifoReset;
        W2(fifoReg, f | bit::kFifoReset);
        const bool reset = waitFor(fifoReg, bit::kFifoResetDone, bit::kFifoResetDone, 10);
        W2(fifoReg, f);
        const bool released = waitFor(fifoReg, bit::kFifoResetDone, 0, 10);
        W2(fifoReg, f | bit::kFifoEnable);
        return reset && released;
    };
    if (isDp) {
        // Match enc32_stream_encoder_dp_unblank(): stream off, reset steer FIFO + clear sticky overflow flags,
        // reset/enable DIG FIFO once, prime 100us, then enable DP_VID_STREAM.
        const uint32_t stBase = R2(dpSteerReg) & ~(bit::kDpSteerFifoReset | bit::kDpSteerOverflowAck | bit::kDpTuOverflowAck);
        W2(dpStreamReg, R2(dpStreamReg) & ~bit::kDpStreamEnable);
        waitFor(dpStreamReg, bit::kDpStreamActive, 0, 50);
        W2(dpSteerReg, stBase | bit::kDpSteerFifoReset | bit::kDpSteerOverflowAck | bit::kDpTuOverflowAck);
        IODelay(10);
        W2(dpSteerReg, stBase);
        fifoReset();
        IODelay(100);
        W2(dpStreamReg, R2(dpStreamReg) | bit::kDpStreamEnable);
        if (!waitFor(dpStreamReg, bit::kDpStreamActive, bit::kDpStreamActive, 100)) failAt(8);
        IOSleep(20);
        // Clear any transient pre-stream overflow flag once active, then verify steady-state zero overflow.
        W2(dpSteerReg, stBase | bit::kDpSteerOverflowAck | bit::kDpTuOverflowAck);
        IODelay(10);
        W2(dpSteerReg, stBase);
    } else {
        fifoReset();
        buildTransmitterCmd(cmd, dcn321Link, kTransmitterEnable, ok ? m.pclk_khz : selMode.pclk_khz);
        if (!dcn321DmubCmd(cmd)) failAt(8);
        IOSleep(20);
    }

    W2(reg::kHubp0Cntl, hubpClean | bit::kHubpUnderflowClear);
    const uint64_t frameMs = m.pclk_khz ? (static_cast<uint64_t>(m.htotal) * m.vtotal / m.pclk_khz + 1) : 1;
    IOSleep(static_cast<uint32_t>(2 * frameMs));
    uint32_t g = R2(reg::kOptcInputGlobalControl);
    W2(reg::kOptcInputGlobalControl, (g & bit::kOptcConfigMask) | bit::kOptcUnderflowClear);
    IOSleep(static_cast<uint32_t>(3 * frameMs));
    g = R2(reg::kOptcInputGlobalControl);
    if (g & bit::kOptcUnderflowOccurredCurrent) { underflow = 1; failAt(9); }
    if (R2(fifoReg) & bit::kFifoError) {
        fifoReset();
        IOSleep(5);
        if (R2(fifoReg) & bit::kFifoError) failAt(10);
    }
    if (isDp && (R2(dpSteerReg) & (bit::kDpSteerOverflowFlag | bit::kDpTuOverflowFlag))) {
        failAt(13);
    }
    const uint32_t fc0 = R2(reg::kOtg0FrameCount) & 0x00ffffffu;
    IOSleep(static_cast<uint32_t>(2 * frameMs));
    const uint32_t fc1 = R2(reg::kOtg0FrameCount) & 0x00ffffffu;
    framesAdvancing = (fc0 != fc1) ? 1u : 0u;
    if (!framesAdvancing) failAt(11);

    if (measured) {
        if (!dcn321MeasureTiming(b2, *measured) || !sameTiming(*measured, m)) failAt(12);
    } else {
        failAt(12);
    }
    const uint32_t optcNow = R2(reg::kOptcInputGlobalControl);
    const uint32_t fifoNow = R2(fifoReg);
    const uint32_t hubpNow = R2(reg::kHubp0Cntl);
    if (isDp) {
        uint8_t sinkSt[4] {};
        const bool sinkOk = dpcdRead(dcn321Link.dp.aux, 0x202, sinkSt, 4);
        const uint32_t dpcd202 = sinkOk ? (static_cast<uint32_t>(sinkSt[0]) | (static_cast<uint32_t>(sinkSt[1]) << 8) |
                                           (static_cast<uint32_t>(sinkSt[2]) << 16) | (static_cast<uint32_t>(sinkSt[3]) << 24)) : 0xffffffffu;
        const uint32_t dig = dcn321Link.dig;
        const char *const dn[] = {"boot_rate", "boot_lanes", "rate", "lanes", "retrained", "train_ok", "dpcd_ok", "dpcd_0_3",
                                  "picked", "req_rate", "req_lanes", "tx_fail", "sym_after", "cr_tries", "eq_tries", "fallbacks",
                                  "dpcd_202_205", "vid_stream", "steer_fifo", "vid_timing", "vid_m", "vid_n", "be_cntl", "be_en", "link_cntl",
                                  "dto_phase", "two_pix", "pix_div", "dp_pix_fmt", "dp_msa_color"};
        const uint32_t dv[] = {dpBootRate, dpBootLanes, dcn321Link.dp.rate, dcn321Link.dp.lanes, dpRetrained, dpTrainOk, dpDpcdOk, dpDpcd03,
                               dpPicked, dpReqRate, dpReqLanes, dpTxFail, dpSymAfter, dpCrTries, dpEqTries, dpFallbacks,
                               dpcd202, R2(dpStreamReg), R2(dpSteerReg), R2(dpVidTimingReg), R2(dpVidMReg), R2(dpVidNReg),
                               R2(reg::kDig0BeCntl + dig * reg::kDigStride), R2(reg::kDig0BeEnCntl + dig * reg::kDigStride),
                               R2(reg::kDp0LinkCntl + dig * reg::kDigStride), haveB1 ? rd((b1 + reg::kDpDto0Phase) * 4u) : 0u,
                               dpTwoPix ? 1u : 0u, haveB1 ? rd((b1 + reg::kOtgPixelRateDiv) * 4u) : 0u, R2(dpPixFmtReg), R2(dpMsaColorReg)};
        rnPublish(this, restoring ? "dcn321-dp-modeset-restore" : "dcn321-dp-modeset", dn, dv, sizeof(dv) / sizeof(dv[0]));
    }
    const char *const ln[] = {"ok", "failed_step", "underflow", "frames_advancing", "width", "height", "pclk_khz",
                              "measured_pclk_khz", "measured_refresh", "dentist_before", "dentist_after",
                              "optc", "fifo", "hubp_after"};
    const uint32_t lv[] = {ok ? 1u : 0u, failedStep, underflow, framesAdvancing, m.hactive, m.vactive, m.pclk_khz,
                           measured ? measured->pclk_khz : 0u, measured ? measured->refresh_hz : 0u,
                           dentistBefore, dentistAfter, optcNow, fifoNow, hubpNow};
    rnPublish(this, restoring ? "dcn321-modeset-restore" : "dcn321-modeset-last", ln, lv, sizeof(lv) / sizeof(lv[0]));
    IOLog("RedNavi: DCN 3.2.1 modeset %s: %ux%u@%u pclk=%u -> meas=%u@%u ok=%d step=%u dentist 0x%08x->0x%08x\n",
          restoring ? "restore" : "switch", m.hactive, m.vactive, m.refresh_hz, m.pclk_khz,
          measured ? measured->pclk_khz : 0u, measured ? measured->refresh_hz : 0u,
          ok ? 1 : 0, failedStep, dentistBefore, dentistAfter);
    return ok;
}

static bool rnUclkMayChange(const rn_mode &m);

IOReturn RedNaviProbe::dcn321SetModeLive(uint32_t index) {
    if (!modeLock) return kIOReturnNotReady;
    IOLockLock(modeLock);
    if (index >= dcn321ModeCount) { IOLockUnlock(modeLock); return kIOReturnBadArgument; }
    if (dcn321RestoreFailed) { IOLockUnlock(modeLock); return kIOReturnNotReady; }
    if (index == dcn321CurModeIdx) { IOLockUnlock(modeLock); return kIOReturnSuccess; }
    if (!dcn321ModesetReady) { IOLockUnlock(modeLock); return kIOReturnUnsupportedMode; }

    const rn_mode m = dcn321ModeTimings[index];
    const rn_mode prev = dcn321ModeTimings[dcn321CurModeIdx];
    if (rn_navi33::modeset::surfaceBytes(m.hactive, m.vactive) > dcn321SlotCapacityBytes) {
        IOLockUnlock(modeLock);
        return kIOReturnUnsupportedMode;
    }
    const bool resChange = (m.hactive != selMode.hactive || m.vactive != selMode.vactive);
    uclkApply(true);
    dcn321GuardSet("armed-switch");
    trace("dcn321: setmode start");
    IOLog("RedNavi: DCN 3.2.1 mode change %ux%u@%u -> %ux%u@%u (writeSize=%d)\n",
          prev.hactive, prev.vactive, prev.refresh_hz, m.hactive, m.vactive, m.refresh_hz, resChange ? 1 : 0);
    rn_mode meas {};
    IOReturn rc = kIOReturnSuccess;
    if (!dcn321ProgramMode(m, &meas, resChange, false)) {
        trace("dcn321: setmode fail");
        IOLog("RedNavi: DCN 3.2.1 mode change failed, restoring %ux%u@%u\n",
              prev.hactive, prev.vactive, prev.refresh_hz);
        if (dcn321ProgramMode(prev, &meas, resChange, true)) {
            if (meas.pclk_khz) selMode = meas;
            rn_stage::drop(stage); stage.heads[0].prev = 0; stage.heads[0].expiries = 0;
            gpuDirect = 0;
            (void)present(0, false);
            setProperty("dcn321-modeset-resets", ++dcn321ModeResets, 32);
            dcn321GuardSet("idle");
        } else {
            dcn321RestoreFailed = true;
            dcn321ModesetReady = false;
        }
        setProperty("fb-refresh", selMode.refresh_hz, 32);
        if (OSData *t = OSData::withBytes(&selMode, sizeof(selMode))) { setProperty("fb-timing", t); t->release(); }
        dcn321PublishModeset(static_cast<uint32_t>(dcn321RestoreFailed ? rn_navi33::modeset::Reason::RestoreFailed
                                                                        : rn_navi33::modeset::Reason::Ok));
        rc = kIOReturnIOError;
    } else {
        trace("dcn321: setmode ok");
        dcn321CurModeIdx = index;
        selMode = meas;
        if (resChange) {
            selPitch = rn_navi33::modeset::pitchPixels(m.hactive);
            setProperty("fb-width", selMode.hactive, 32);
            setProperty("fb-height", selMode.vactive, 32);
            setProperty("fb-pitch", selPitch * 4, 32);
        }
        setProperty("fb-refresh", selMode.refresh_hz, 32);
        setProperty("fb-current-mode", static_cast<uint64_t>(index), 32);
        if (OSData *t = OSData::withBytes(&selMode, sizeof(selMode))) { setProperty("fb-timing", t); t->release(); }
        if (cursor[0].have) cursorProgram(0, true);
        // Reset staged-flip state and return scanout to surface 0 so live refresh/resolution switches never stall flips.
        rn_stage::drop(stage); stage.heads[0].prev = 0; stage.heads[0].expiries = 0;
        gpuDirect = 0;
        (void)present(0, false);
        setProperty("dcn321-modeset-resets", ++dcn321ModeResets, 32);
        dcn321GuardSet("idle");
        dcn321PublishModeset(static_cast<uint32_t>(rn_navi33::modeset::Reason::Ok));
    }
    uclkApply(uclkMustLock(selMode));
    IOLockUnlock(modeLock);
    return rc;
}

// Opt-in DCN 3.2.1 DisplayPort probe (rednavi_dcn321_dp=1: VBIOS connector table + HPD + AUX DPCD/EDID;
// rednavi_dcn321_dp=2: also tests DMUB transmitter + DP 1.4 SST link training and then turns the DP
// transmitter back off, leaving the active HDMI pipe untouched).

uint64_t RedNaviProbe::dcn321Pipe1AllocOff(uint64_t surfBytes, uint64_t bar0Len) {
    const uint64_t p1Aligned = (surfBytes + 0xFFFFFull) & ~0xFFFFFull;
    if (inheritPipe && dcn321FlipEnabled) {
        const uint64_t afterP0 = kRNScanoutVramOff + 2ull * scanoutStride();
        if (afterP0 + p1Aligned <= kRNCursorVramOff && afterP0 + surfBytes <= bar0Len)
            return afterP0;
        // Pipe 0 triple-buffer + Pipe 1 do not both fit below kRNCursorVramOff: keep Pipe 0 single-buffered so Pipe 1 never overlaps it.
        dcn321FlipEnabled = false;
        setProperty("inherit-flip", kOSBooleanFalse);
    }
    return kRNScanoutVramOff;
}

bool RedNaviProbe::dcn321BringUpSecondaryHdmi(uint32_t b1, uint32_t b2, uint32_t b3,
                                              uint8_t dig, uint8_t phy, uint8_t hpd, uint8_t ddc,
                                              const rn_edid_info &edid, const uint8_t *rawEdid, uint32_t rawEdidBytes) {
    using namespace rn_navi33::modeset;
    uint32_t mpArg = 0;
    if (!bootArg("rednavi_multipipe", &mpArg, sizeof(mpArg)) || mpArg == 0u) return false;
    if (!regs || !asic || !dcn321Baseline.valid || edid.mode_count == 0) return false;
    if (dcn321Link.valid && dcn321Link.dig == dig) return false;
    if (!dcn321DmubUp && !dcn321AttachDmub(b2)) return false;

    const rn_mode *chosen = nullptr;
    for (unsigned i = 0; i < edid.mode_count; i++) {
        const rn_mode &c = edid.modes[i];
        if (!c.pclk_khz || !c.refresh_hz || c.pclk_khz > kTmdsNoScrambleMaxKhz) continue;
        if (c.hactive < kMinModeWidth || c.vactive < kMinModeHeight) continue;
        if (c.hactive > kMaxModeWidth || c.vactive > kMaxModeHeight) continue;
        if (c.htotal <= c.hactive || c.vtotal <= c.vactive + 1u || !c.hsync || !c.vsync) continue;
        const uint64_t needBytes = static_cast<uint64_t>(rn_pitch_pixels(c.hactive)) * 4ull * c.vactive;
        if (kRNScanoutVramOff + needBytes > kRNCursorVramOff) continue;
        chosen = &c;
        break;
    }
    if (!chosen) return false;
    const rn_mode m = *chosen;

    auto R1 = [&](uint32_t d) { return rd((b1 + d) * 4u); };
    auto W1 = [&](uint32_t d, uint32_t v) { wr((b1 + d) * 4u, v); };
    auto R2 = [&](uint32_t d) { return rd((b2 + d) * 4u); };
    auto W2 = [&](uint32_t d, uint32_t v) { wr((b2 + d) * 4u, v); };
    auto W3 = [&](uint32_t d, uint32_t v) { wr((b3 + d) * 4u, v); };
    auto waitR2 = [&](uint32_t d, uint32_t mask, uint32_t want, int ms) {
        for (int i = 0; i < ms; i++) {
            if ((R2(d) & mask) == want) return true;
            IOSleep(1);
        }
        return (R2(d) & mask) == want;
    };

    const uint8_t fe = (!dcn321Link.valid || dcn321Link.fe != dig) ? dig : ((dcn321Link.fe == 1u) ? 0u : 1u);
    const uint32_t pitchPx = rn_pitch_pixels(m.hactive);
    const uint64_t surfBytes = static_cast<uint64_t>(pitchPx) * 4ull * m.vactive;
    IODeviceMemory *bar0Alloc = bar0Mem ? bar0Mem : pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
    const uint64_t surfOff = dcn321Pipe1AllocOff(surfBytes, bar0Alloc ? static_cast<uint64_t>(bar0Alloc->getLength()) : 0ull);
    const bool useHubp = (mpArg >= 2u);

    uint32_t ok = 1u, step = 0u;
    uint32_t dom1Before = R2(0x0083u), dom1After = dom1Before;
    uint32_t compbuf = R2(0x04bau), det0 = R2(0x04bbu), det1 = R2(0x04bcu);
    uint32_t otg1Fc0 = 0, otg1Fc1 = 0, optc1 = 0, fifo1 = 0, hubp1 = 0, beCntl = 0, beEn = 0, optc0After = 0;
    uint32_t dmubCntl = R2(reg::kDmubCntl), dmubScr0 = R2(reg::kDmubScratch0);
    uint32_t dmubWp0 = R2(reg::kDmubInbox1Wptr), dmubRp0 = R2(reg::kDmubInbox1Rptr), dmubRp1 = 0;
    auto fail = [&](uint32_t s) { if (ok) { ok = 0u; step = s; } };

    {
        const uint32_t dent = R1(reg::kDentistDispclkCntl);
        if (dent != 0xffffffffu) {
            int chg = 0;
            const uint32_t nextDent = rn_dispclk_register(dent, &m, &chg);
            if (chg) { W1(reg::kDentistDispclkCntl, nextDent); IOSleep(5); }
            const uint32_t eff = dispclkKhz(R1(reg::kDentistDispclkCntl));
            if (eff) dcn321DispclkKhz = eff;
            if (static_cast<uint64_t>(m.pclk_khz) * 10175ull > static_cast<uint64_t>(eff) * 10000ull) fail(1);
        }
    }

    bool hubpReady = false;
    if (ok && useHubp) {
        if ((dom1Before & 0xC0000000u) != 0u) {
            const uint32_t origIpReq = R2(0x0095u) & 1u;
            if (!origIpReq) W2(0x0095u, 1u);
            W2(0x0082u, 0x1u);
            waitR2(0x0083u, 0xC0000000u, 0u, 10);
            if (!origIpReq) W2(0x0095u, 0u);
        }
        dom1After = R2(0x0083u);
        if ((dom1After & 0xC0000000u) != 0u) {
            fail(2);
        } else {
            W1(0x009au, 0x00ff00ffu);
            W1(0x00b6u, R1(0x00b6u) | (1u << 4));

            compbuf = R2(0x04bau);
            const uint32_t curComp = (compbuf >> 8) & 0x1fu;
            const uint32_t avail = (curComp < 18u) ? (20u - curComp) : 0u;
            const uint32_t half = avail / 2u;
            if (half < 4u) {
                fail(3);
            } else {
                const uint32_t curDet0 = (R2(0x04bbu) >> 8) & 0x1fu;
                W2(0x04bbu, (R2(0x04bbu) & ~0x1fu) | half);
                if (curDet0 > half && !waitR2(0x04bbu, 0x1f00u, half << 8, 100)) {
                    fail(4);
                } else {
                    // Match dcn32_program_det_size(): DET1_SIZE_CURRENT stays 0 until HUBP1/OTG1 start,
                    // so program DET1_SIZE and check COMPBUF CONFIG_ERROR (bit 31) instead of polling DET1_SIZE_CURRENT.
                    W2(0x04bcu, (R2(0x04bcu) & ~0x1fu) | half);
                    if (R2(0x04bau) & 0x80000000u) {
                        fail(5);
                    } else {
                        det0 = R2(0x04bbu);
                        det1 = R2(0x04bcu);
                        compbuf = R2(0x04bau);
                        IODeviceMemory *bar0 = bar0Mem ? bar0Mem : pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
                        if (bar0 && surfOff + surfBytes <= bar0->getLength()) {
                            IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
                                bar0->getPhysicalAddress() + surfOff, surfBytes, kIODirectionOut);
                            if (md) {
                                if (md->prepare() == kIOReturnSuccess) {
                                    IOMemoryMap *mp = md->map(kIOMapWriteCombineCache);
                                    if (mp) {
                                        uint32_t *dst = reinterpret_cast<uint32_t *>(mp->getVirtualAddress());
                                        for (uint32_t y = 0; y < m.vactive; y++) {
                                            uint32_t *row = dst + static_cast<size_t>(y) * pitchPx;
                                            const bool yb = (y < 4 || y + 4 >= m.vactive);
                                            const uint32_t g = (y * 200u) / m.vactive;
                                            for (uint32_t x = 0; x < m.hactive; x++) {
                                                if (yb || x < 4 || x + 4 >= m.hactive) row[x] = 0x00ffffffu;
                                                else {
                                                    const uint32_t r = (x * 180u) / m.hactive;
                                                    const uint32_t b = 120u + (((x >> 5) ^ (y >> 5)) & 1u) * 80u;
                                                    row[x] = (r << 16) | (g << 8) | b;
                                                }
                                            }
                                        }
                                        __sync_synchronize();
                                        mp->release();
                                        hubpReady = true;
                                    }
                                    md->complete();
                                }
                                md->release();
                            }
                        }
                        if (!hubpReady) fail(6);
                    }
                }
            }
        }
    }

    if (ok) {
        W2(0x18e6u, R2(0x18e6u) | 1u);
        waitR2(0x18e6u, 2u, 2u, 10);
        W2(0x1adfu, 3u);
        waitR2(0x1adfu, 4u, 4u, 10);
        W2(0x1c05u, 3u);
        if (!waitR2(0x1c05u, 0x100u, 0x100u, 10)) fail(7);
    }

    uint8_t cmd[64] {};
    if (ok) {
        // Save Pipe 0 DCCG clock routing before SET_PIXEL_CLOCK (cmd[12]=0 is proven on boot DMCUB,
        // whereas 0xff stalls boot DMCUB), then immediately restore OTG0 so Pipe 0 DP stays untouched.
        const uint32_t savedOtg0Rate = R1(reg::kOtg0PixelRateCntl);
        const uint32_t savedOtg0Phase = R1(reg::kDpDto0Phase);
        const uint32_t savedOtg0Mod = R1(reg::kDpDto0Modulo);
        const uint32_t savedOtg0Phy = R1(0x0083u);
        const uint32_t savedOtg0Div = R1(reg::kOtgPixelRateDiv) & 0x7u;
        memset(cmd, 0, sizeof(cmd));
        cmd[0] = 128; cmd[1] = 2; cmd[3] = 16;
        const uint32_t clk100Hz = m.pclk_khz * 10u;
        memcpy(cmd + 4, &clk100Hz, 4);
        cmd[8] = static_cast<uint8_t>(20u + phy);
        cmd[9] = rn_hdmi::encoderObjectId(phy);
        cmd[10] = 3u;
        cmd[12] = 1u; // ATOM_CRTC2 (OTG1): program PHYPLL0 for Pipe 1 without touching OTG0 DP!
        bool spcOk = dcn321DmubCmd(cmd);
        if (!spcOk) {
            cmd[12] = 0u;
            spcOk = dcn321DmubCmd(cmd);
        }
        dmubRp1 = R2(reg::kDmubInbox1Rptr);
        // Always ensure Pipe 0 OTG0 clock routing & DP DTO stay untouched!
        if (R1(reg::kDpDto0Modulo) != savedOtg0Mod) W1(reg::kDpDto0Modulo, savedOtg0Mod);
        if (R1(reg::kDpDto0Phase) != savedOtg0Phase) W1(reg::kDpDto0Phase, savedOtg0Phase);
        if (R1(0x0083u) != savedOtg0Phy) W1(0x0083u, savedOtg0Phy);
        if (R1(reg::kOtg0PixelRateCntl) != savedOtg0Rate) W1(reg::kOtg0PixelRateCntl, savedOtg0Rate);
        if (!spcOk) {
            fail(8);
        } else {
            W1(rn_hdmi::kPllResyncRegs[phy], 0x00000103u);
            W1(reg::kOtgPixelRateDiv, (R1(reg::kOtgPixelRateDiv) & ~0x3fu) | 0x30u | savedOtg0Div);
            W1(0x0084u, 0u);
            W1(0x0087u, static_cast<uint32_t>(phy));
        }
    }

    PipeBaseline baseCopy = dcn321Baseline;
    if (baseCopy.dsclLbCtrl == 0) {
        const uint32_t lb0 = R2(reg::kDsclLbMemoryCtrl);
        if (lb0 != 0xffffffffu) baseCopy.dsclLbCtrl = lb0;
    }
    const ComputedRegs r = computeModeRegs(baseCopy, m);

    if (ok) {
        W3(0x0015u, 1u);
        W3(0x0016u, 0xfu);
        W3(0x0017u, 1u);
        W3(0x0018u, 0xffff0422u);
        W3(0x001au, 1u);
        W3(0x001bu, 0x0001f000u);
        W3(0x001cu, 0x0001f000u);
        W3(0x001du, 0x0001f000u);
        W3(0x001fu, 0u); W3(0x0020u, 0u); W3(0x0021u, 0u);
        W3(0x0022u, 0x00000014u);
        W3(0x03dcu, 0x00000101u);
        W3(0x03ddu, 0x00fff000u); W3(0x03deu, 0x00fff000u); W3(0x03dfu, 0x00fff000u);
        W3(0x03feu, 0x00000081u);
        W3(0x03ffu, 0x00002000u); W3(0x0400u, 0u);
        W3(0x0401u, 0x20000000u); W3(0x0402u, 0u);
        W3(0x0403u, 0u);          W3(0x0404u, 0x00002000u);

        W2(0x1899u, 0x00000011u);
        W2(0x189au, 0x00000000u);
        W2(0x189bu, 0x00000011u);
        W2(0x189fu, 0x00000001u);
        W2(0x18a1u, 0x00003300u);

        W2(0x18b0u, (static_cast<uint32_t>(m.hactive) << 16) | m.vactive);
        W2(0x18b4u, 0u);
        W2(0x18aeu, hubpReady ? 0u : 0x00661001u);

        if (hubpReady) {
            constexpr uint32_t kHubpOff = 0x0dcu;
            constexpr uint32_t kDppOff = 0x16bu;
            W2(0x05f4u + kHubpOff, 0x00000001u);
            W2(0x05f3u + kHubpOff, 0x004e0011u); // HUBP_VTG_SEL=1 (VTG1), HUBP_BLANK_EN=1
            W2(0x05e5u + kHubpOff, 0x00000008u);
            W2(0x05e6u + kHubpOff, R2(0x05e6u));
            W2(0x05e7u + kHubpOff, 0x00000080u);
            W2(0x05e9u + kHubpOff, 0u); W2(0x05ebu + kHubpOff, 0u);
            W2(0x05edu + kHubpOff, 0u); W2(0x05efu + kHubpOff, 0u);
            W2(0x05eau + kHubpOff, r.viewportDim); W2(0x05ecu + kHubpOff, r.viewportDim);
            W2(0x05eeu + kHubpOff, r.viewportDim); W2(0x05f0u + kHubpOff, r.viewportDim);
            W2(0x05f1u + kHubpOff, R2(0x05f1u));
            W2(0x05f2u + kHubpOff, R2(0x05f2u));
            W2(0x05f6u + kHubpOff, R2(0x05f6u));
            W2(0x0607u + kHubpOff, (pitchPx - 1u));
            W2(0x061au + kHubpOff, 0u);
            W2(0x061bu + kHubpOff, 0x04100100u);
            W2(0x061cu + kHubpOff, 0x00000040u);
            const uint64_t mc = kRNVramMcBase + surfOff;
            W2(0x060bu + kHubpOff, static_cast<uint32_t>(mc >> 32));
            W2(0x060au + kHubpOff, static_cast<uint32_t>(mc));
            W2(0x0628u + kHubpOff, R2(0x0628u));
            W2(0x0647u + kHubpOff, R2(0x0647u));
            W2(0x0648u + kHubpOff, R2(0x0648u));
            W2(0x0649u + kHubpOff, R2(0x0649u));
            W2(0x0651u + kHubpOff, R2(0x0651u));
            W2(0x0655u + kHubpOff, R2(0x0655u));
            W2(0x065bu + kHubpOff, R2(0x065bu));
            W2(0x065du + kHubpOff, R2(0x065du));
            W2(0x066cu + kHubpOff, R2(0x066cu));
            W2(0x062du + kHubpOff, R2(0x062du));
            W2(0x062fu + kHubpOff, R2(0x062fu));
            W2(reg::kHubpreqBlankOffset0 + kHubpOff, r.blankOffset0);
            W2(reg::kHubpreqBlankOffset1 + kHubpOff, r.blankOffset1);
            W2(reg::kHubpreqDstDimensions + kHubpOff, r.dstDimensions);
            W2(reg::kHubpreqDstAfterScaler + kHubpOff, r.dstAfterScaler);
            W2(reg::kHubpreqVblankParams1 + kHubpOff, r.vblank1);
            W2(reg::kHubpreqVblankParams3 + kHubpOff, r.vblank3);
            W2(reg::kHubpreqNomParams1 + kHubpOff, r.nom1);
            W2(reg::kHubpreqNomParams5 + kHubpOff, r.nom5);
            W2(reg::kHubpreqTtuQosWm + kHubpOff, r.ttuQosWm);
            W2(reg::kHubpreqGlobalTtuCntl + kHubpOff, r.globalTtuCntl);
            W2(reg::kHubpreqTtuCntl0 + kHubpOff, r.ttuCntl0);
            W2(reg::kHubpreqTtuCntl1 + kHubpOff, r.ttuCntl1);
            W2(reg::kHubpreqPerLineDelPre + kHubpOff, r.perLineDelPre);
            W2(reg::kHubpreqPerLineDel + kHubpOff, r.perLineDel);
            W2(reg::kHubpreqRefFreqToPix + kHubpOff, r.refFreqToPix);

            static constexpr uint32_t kDppCopyRegs[] = {
                0x0cc5u, 0x0ccfu, 0x0cd0u, 0x0cd4u, 0x0cd5u, 0x0cd6u, 0x0cddu,
                0x0ce0u, 0x0ce1u, 0x0ce2u, 0x0ce3u, 0x0ce4u, 0x0ce5u,
                0x0cfeu, 0x0d19u,
                0x0d22u, 0x0d23u, 0x0d24u, 0x0d25u, 0x0d26u, 0x0d27u,
                0x0d2fu, 0x0d30u, 0x0d31u, 0x0d32u, 0x0d33u, 0x0d34u,
                0x0d40u, 0x0d87u
            };
            for (uint32_t r0 : kDppCopyRegs) W2(r0 + kDppOff, R2(r0));
            W2(0x0cfbu + kDppOff, 0u); // DSCL1_SCL_MODE = bypass
            W2(reg::kDsclRecoutSize + kDppOff, r.viewportDim);
            W2(reg::kDsclMpcSize + kDppOff, r.viewportDim);
            W2(reg::kDsclLbMemoryCtrl + kDppOff, r.dsclLbCtrl);
            W2(reg::kDsclLbMemoryCtrl + kDppOff, r.dsclLbCtrl);
        }

        W2(0x1adau, 0x00001000u);
        W2(0x1adbu, 0xfff10000u);
        W2(0x1adcu, 0u);
        W2(0x1adeu, 0u);
        W2(0x1ae0u, 0u);
        constexpr uint32_t kOtgOff = 0x080u;
        W2(reg::kOtg0HTotal + kOtgOff, r.otgHTotal);
        W2(reg::kOtg0HBlankStartEnd + kOtgOff, r.otgHBlankStartEnd);
        W2(reg::kOtg0HSyncA + kOtgOff, r.otgHSyncA);
        W2(reg::kOtg0HSyncACntl + kOtgOff, r.otgHSyncACntl);
        W2(0x1b2eu + kOtgOff, 0x00030000u);
        W2(reg::kOtg0VTotal + kOtgOff, r.otgVTotal);
        W2(0x1b30u + kOtgOff, r.otgVTotal);
        W2(0x1b31u + kOtgOff, r.otgVTotal);
        W2(0x1b33u + kOtgOff, 0x00020003u);
        W2(reg::kOtg0VBlankStartEnd + kOtgOff, r.otgVBlankStartEnd);
        W2(reg::kOtg0VSyncA + kOtgOff, r.otgVSyncA);
        W2(reg::kOtg0VSyncACntl + kOtgOff, r.otgVSyncACntl);
        W2(reg::kOtg0VStartup + kOtgOff, r.otgVStartup);
        W2(reg::kOtg0VUpdate + kOtgOff, r.otgVUpdate);
        W2(reg::kOtg0VReady + kOtgOff, r.otgVReady);
        W2(0x1bdbu, 0x02000000u);
        W2(0x1c04u, 0u); // OTG1_OTG_MASTER_UPDATE_MODE
        W2(0x1c0au, 0u); // OTG1_OTG_MASTER_UPDATE_LOCK = unlocked
        W2(0x052fu, r.vtgControl | bit::kVtgEnable);
        W2(reg::kOtg0Control + kOtgOff, 0x00000201u);
        if (!waitR2(reg::kOtg0Control + kOtgOff, bit::kOtgCurrentMasterEnState, bit::kOtgCurrentMasterEnState, 200)) fail(9);
    }

    const uint32_t feOff = static_cast<uint32_t>(fe) * reg::kDigStride;
    const uint32_t beOff = static_cast<uint32_t>(dig) * reg::kDigStride;
    const uint32_t beReg = reg::kDig0BeCntl + beOff;
    const uint32_t fifoReg = reg::kDig0FifoCtrl0 + feOff;
    const uint32_t feBit = 1u << (8u + fe);
    const rn_hdmi::Link hlink {phy, fe, hpd};
    auto resetFifo1 = [&]() {
        const uint32_t f = ((R2(fifoReg) & 0x1ffu & ~(0x7cu | 2u | 0x100u)) | (7u << 2));
        W2(fifoReg, f | 2u);
        waitR2(fifoReg, 1u << 20, 1u << 20, 10);
        W2(fifoReg, f);
        waitR2(fifoReg, 1u << 20, 0u, 10);
        W2(fifoReg, f | 1u);
    };
    if (ok) {
        W1(reg::kSymClkEnable[phy], R1(reg::kSymClkEnable[phy]) | 1u);
        if (fe != phy && fe < 5u) {
            W1(reg::kSymClkEnable[fe], (R1(reg::kSymClkEnable[fe]) & ~(7u << 8)) | (static_cast<uint32_t>(phy) << 8) | 1u);
        }
        W2(beReg, (R2(beReg) & ~((7u << 28) | (7u << 16) | (0x7fu << 8))) |
                  (static_cast<uint32_t>(hpd) << 28) | (3u << 16));
        W2(reg::kDig0FeCntl + feOff, 0x01000101u);
        rn_hdmi::encoderSetupCmd(cmd, hlink, m.pclk_khz);
        if (!dcn321DmubCmd(cmd)) fail(10);
        W2(reg::kDig0ClockPattern + feOff, 0x0000001fu);
        // HDMI 1.4 (<= 340 MHz): keep HDMI_DATA_SCRAMBLE_EN (bit 1) and HDMI_CLOCK_CHANNEL_RATE (bit 2, 1/40 clock) CLEAR!
        W2(reg::kDig0HdmiControl + feOff, 0x00010011u);
        W2(reg::kDig0HdmiVbiPacketControl + feOff, 0x00000031u);
        W2(reg::kDig0HdmiGc + feOff, 0x00000004u);
        W2(0x20a7u + feOff, 0x00001000u);
        W2(0x20b0u + feOff, 0x00000101u);
        W2(reg::kDig0TmdsCntl + feOff, 0x00000001u);
        W2(0x20dfu + feOff, 0x00000001u);
        W2(0x20e0u + feOff, 0x00000001u);
        W2(0x20e1u + feOff, 0x00aa0355u);
        W2(0x2092u + feOff, 0x21c87400u);
        W2(beReg, R2(beReg) | feBit);
        resetFifo1();
        // Cold PHY (never lit by UEFI GOP): run ATOM_TRANSMITTER_ACTION_INIT (7) before ENABLE (1)
        uint32_t phyInitOk = 0;
        {
            uint8_t initCmd[64];
            memset(initCmd, 0, sizeof(initCmd));
            initCmd[0] = 128; // DMUB_CMD__VBIOS
            initCmd[1] = 1;   // DIG1_TRANSMITTER_CONTROL
            initCmd[3] = 60;
            initCmd[4] = phy;
            initCmd[5] = 7;   // ATOM_TRANSMITTER_ACTION_INIT
            initCmd[6] = 0;
            initCmd[7] = 4;
            initCmd[12] = static_cast<uint8_t>(hpd + 1);
            initCmd[13] = 0;
            initCmd[14] = 0x0c; // HDMI Type A
            initCmd[15] = 0xf6; // non-HPO
            phyInitOk = dcn321DmubCmd(initCmd) ? 1u : 0u;
        }
        rn_hdmi::transmitterCmd(cmd, hlink, true, m.pclk_khz);
        if (!dcn321DmubCmd(cmd)) fail(11);
        W2(beReg, R2(beReg) & ~feBit);
        W2(beReg, R2(beReg) | feBit);
        W2(fifoReg, R2(fifoReg) & ~1u);
        resetFifo1();
        IOSleep(20);
        if (hubpReady) {
            W2(0x05f3u + 0x0dcu, 0x004e0010u | (1u << 31)); // HUBP_VTG_SEL=1 (VTG1), unblank + clear underflow
        }
        const uint32_t frameMs = m.pclk_khz ? static_cast<uint32_t>(static_cast<uint64_t>(m.htotal) * m.vtotal / m.pclk_khz) + 1u : 17u;
        IOSleep(2 * frameMs);
        W2(0x1adau, 0x00001000u);
        IOSleep(3 * frameMs);
        uint64_t t0Abs = 0, t1Abs = 0, dtNs = 0;
        clock_get_uptime(&t0Abs);
        otg1Fc0 = R2(reg::kOtg0FrameCount + 0x080u) & 0x00ffffffu;
        IOSleep(100);
        otg1Fc1 = R2(reg::kOtg0FrameCount + 0x080u) & 0x00ffffffu;
        clock_get_uptime(&t1Abs);
        absolutetime_to_nanoseconds(t1Abs - t0Abs, &dtNs);
        const uint32_t fcDelta = (otg1Fc1 - otg1Fc0) & 0x00ffffffu;
        const uint32_t otg1MeasHz = dtNs ? static_cast<uint32_t>((static_cast<uint64_t>(fcDelta) * 1000000000ull + dtNs / 2) / dtNs) : 0u;
        const uint32_t hdmiCtlRb = R2(reg::kDig0HdmiControl + feOff);
        const uint32_t pllResyncRb = phy < 5u ? R1(rn_hdmi::kPllResyncRegs[phy]) : 0u;
        const uint32_t symClkRb = phy < 5u ? R1(reg::kSymClkEnable[phy]) : 0u;
        const uint32_t gate4Rb = R1(0x49u);
        const uint32_t dentAfterRb = R1(0x64u);
        optc1 = R2(0x1adau);
        fifo1 = R2(fifoReg);
        hubp1 = hubpReady ? R2(0x05f3u + 0x0dcu) : 0u;
        beCntl = R2(beReg);
        beEn = R2(reg::kDig0BeEnCntl + beOff);
        setProperty("dcn321-pipe1-phy-init-ok", static_cast<uint64_t>(phyInitOk), 32);
        setProperty("dcn321-pipe1-meas-hz", static_cast<uint64_t>(otg1MeasHz), 32);
        setProperty("dcn321-pipe1-hdmi-ctl", static_cast<uint64_t>(hdmiCtlRb), 32);
        setProperty("dcn321-pipe1-pll-resync", static_cast<uint64_t>(pllResyncRb), 32);
        setProperty("dcn321-pipe1-symclk", static_cast<uint64_t>(symClkRb), 32);
        setProperty("dcn321-pipe1-gate4", static_cast<uint64_t>(gate4Rb), 32);
        setProperty("dcn321-pipe1-dent-after", static_cast<uint64_t>(dentAfterRb), 32);
        if (dcn321Link.valid && dpSstRoute(dcn321Link)) {
            const uint32_t dp0Steer = reg::kDp0SteerFifo + static_cast<uint32_t>(dcn321Link.fe) * reg::kDigStride;
            if (R2(dp0Steer) & bit::kDpSteerOverflowFlag) {
                W2(dp0Steer, 0x3f000040u);
                W2(dp0Steer, 0x3f000000u);
            }
        }
        optc0After = R2(reg::kOptcInputGlobalControl);
        if (otg1Fc0 == otg1Fc1) fail(12);
        if (optc1 & bit::kOptcUnderflowOccurredCurrent) {
            // If HUBP1 underflowed, switch OPP1 to DPG1 color squares so we immediately verify HDMI link lock!
            if (hubpReady) {
                W2(0x05f3u + 0x0dcu, 0x004e0011u);
                W2(0x18aeu, 0x00661001u);
                W2(0x1adau, 0x00001000u);
                IOSleep(3 * frameMs);
                optc1 = R2(0x1adau);
            }
            fail(13);
        }
        if (fifo1 & bit::kFifoError) fail(14);
    }

    if (ok) {
        dcn321Pipe1Active = true;
        dcn321Pipe1Mode = m;
        dcn321Pipe1Pitch = pitchPx;
        dcn321Pipe1ScanoutOff = surfOff;
        dcn321Pipe1Dig = dig;
        dcn321Pipe1Fe = fe;
        dcn321Pipe1Hpd = hpd;
        dcn321Pipe1Ddc = ddc;
        dcn321Pipe1EdidBytes = (rawEdid && rawEdidBytes <= sizeof(dcn321Pipe1Edid)) ? rawEdidBytes : 0u;
        if (dcn321Pipe1EdidBytes) memcpy(dcn321Pipe1Edid, rawEdid, dcn321Pipe1EdidBytes);
    }
    const char *const pn[] = {"ok", "step", "mp_arg", "hubp_ready", "dig", "fe", "hpd", "width", "height", "refresh", "pclk_khz",
                              "dom1_before", "dom1_after", "compbuf", "det0", "det1", "otg1_fc0", "otg1_fc1",
                              "optc1", "fifo1", "hubp1", "be_cntl", "be_en", "optc0_after",
                              "dmub_cntl", "dmub_scr0", "dmub_wp0", "dmub_rp0", "dmub_rp1"};
    const uint32_t pv[] = {ok, step, mpArg, hubpReady ? 1u : 0u, dig, fe, hpd, m.hactive, m.vactive, m.refresh_hz, m.pclk_khz,
                           dom1Before, dom1After, compbuf, det0, det1, otg1Fc0, otg1Fc1,
                           optc1, fifo1, hubp1, beCntl, beEn, optc0After,
                           dmubCntl, dmubScr0, dmubWp0, dmubRp0, dmubRp1};
    rnPublish(this, "dcn321-pipe1", pn, pv, sizeof(pv) / sizeof(pv[0]));
    IOLog("RedNavi: DCN 3.2.1 Pipe 1 HDMI (%ux%u@%u pclk=%u, dig=%u fe=%u hpd=%u mp=%u): ok=%u step=%u fc=%u->%u optc1=0x%x fifo1=0x%x optc0=0x%x\n",
          m.hactive, m.vactive, m.refresh_hz, m.pclk_khz, dig, fe, hpd, mpArg, ok, step, otg1Fc0, otg1Fc1, optc1, fifo1, optc0After);
    return ok != 0u;
}

bool RedNaviProbe::dcn321BringUpSecondaryDp(uint32_t b1, uint32_t b2, uint32_t b3,
                                            uint8_t dig, uint8_t phy, uint8_t hpd, uint8_t aux,
                                            const rn_navi33::dp_train::SinkCaps &caps,
                                            const rn_edid_info &edid, const uint8_t *rawEdid, uint32_t rawEdidBytes) {
    using namespace rn_navi33::modeset;
    uint32_t mpArg = 0;
    if (!bootArg("rednavi_multipipe", &mpArg, sizeof(mpArg)) || mpArg == 0u) return false;
    if (!regs || !asic || !dcn321Baseline.valid || edid.mode_count == 0) return false;
    if (dcn321Link.valid && dcn321Link.dig == dig) return false;
    if (!dcn321DmubUp && !dcn321AttachDmub(b2)) return false;

    auto R1 = [&](uint32_t d) { return rd((b1 + d) * 4u); };
    auto W1 = [&](uint32_t d, uint32_t v) { wr((b1 + d) * 4u, v); };
    auto R2 = [&](uint32_t d) { return rd((b2 + d) * 4u); };
    auto W2 = [&](uint32_t d, uint32_t v) { wr((b2 + d) * 4u, v); };
    auto W3 = [&](uint32_t d, uint32_t v) { wr((b3 + d) * 4u, v); };
    auto waitR2 = [&](uint32_t d, uint32_t mask, uint32_t want, int ms) {
        for (int i = 0; i < ms; i++) {
            if ((R2(d) & mask) == want) return true;
            IOSleep(1);
        }
        return (R2(d) & mask) == want;
    };

    const uint32_t curDispclk = dispclkKhz(R1(reg::kDentistDispclkCntl));
    // Keep Pipe 1 DP within the live Pipe 0 DISPCLK so we never disturb DENTIST_DISPCLK_CNTL on an active GOP HDMI pipe.
    const uint32_t maxDispclk = curDispclk ? curDispclk : 200000u;

    auto modeFitsDp = [&](const rn_mode &c, uint8_t *outRate, uint8_t *outLanes, bool *outTwoPix) -> bool {
        if (!c.pclk_khz || !c.refresh_hz) return false;
        if (c.hactive < kMinModeWidth || c.vactive < kMinModeHeight) return false;
        if (c.hactive > kMaxModeWidth || c.vactive > kMaxModeHeight) return false;
        if (c.htotal <= c.hactive || c.vtotal <= c.vactive + 1u || !c.hsync || !c.vsync) return false;
        if (static_cast<uint64_t>(c.pclk_khz) * 10175ull > static_cast<uint64_t>(maxDispclk) * 10000ull) return false;
        const uint64_t needBytes = static_cast<uint64_t>(rn_pitch_pixels(c.hactive)) * 4ull * c.vactive;
        if (kRNScanoutVramOff + needBytes > kRNCursorVramOff) return false;
        const bool hEven = ((c.hactive | c.htotal | c.hfp | c.hsync | c.hbp) & 1u) == 0u;
        static constexpr uint8_t kRatesAsc[4] = {
            rn_navi33::dp_train::kRateRbr, rn_navi33::dp_train::kRateHbr,
            rn_navi33::dp_train::kRateHbr2, rn_navi33::dp_train::kRateHbr3
        };
        static constexpr uint8_t kLanesDesc[3] = {4u, 2u, 1u};
        for (uint8_t rt : kRatesAsc) {
            if (rt > caps.maxLinkRate) continue;
            for (uint8_t ln : kLanesDesc) {
                if (ln > caps.maxLaneCount) continue;
                if (!rn_navi33::dp_train::configCarriesMode(rt, ln, c.pclk_khz, 24u)) continue;
                const uint64_t symKhz = static_cast<uint64_t>(rt) * 27000ull;
                const bool need2 = hEven && (static_cast<uint64_t>(c.pclk_khz) * 100ull > symKhz * 98ull);
                const uint64_t dioKhz = need2 ? ((static_cast<uint64_t>(c.pclk_khz) + 1ull) / 2ull) : c.pclk_khz;
                if (dioKhz * 100ull <= symKhz * 98ull) {
                    if (outRate) *outRate = rt;
                    if (outLanes) *outLanes = ln;
                    if (outTwoPix) *outTwoPix = need2;
                    return true;
                }
            }
        }
        return false;
    };

    // Prefer highest refresh at native resolution (e.g. 1920x1080@144 on AOC 24G50F), else first supported mode.
    const rn_mode *chosen = nullptr;
    uint8_t reqRate = 0, reqLanes = 0;
    bool twoPix = false;
    const uint16_t prefW = edid.modes[0].hactive;
    const uint16_t prefH = edid.modes[0].vactive;
    for (unsigned i = 0; i < edid.mode_count; i++) {
        const rn_mode &c = edid.modes[i];
        if (c.hactive != prefW || c.vactive != prefH) continue;
        uint8_t rt = 0, ln = 0; bool tp = false;
        if (!modeFitsDp(c, &rt, &ln, &tp)) continue;
        if (!chosen || c.refresh_hz > chosen->refresh_hz) {
            chosen = &c; reqRate = rt; reqLanes = ln; twoPix = tp;
        }
    }
    if (!chosen) {
        for (unsigned i = 0; i < edid.mode_count; i++) {
            uint8_t rt = 0, ln = 0; bool tp = false;
            if (modeFitsDp(edid.modes[i], &rt, &ln, &tp)) {
                chosen = &edid.modes[i]; reqRate = rt; reqLanes = ln; twoPix = tp;
                break;
            }
        }
    }
    if (!chosen) return false;
    const rn_mode m = *chosen;

    // Use fe == dig (e.g. DIG_FE4 -> DIG_BE4) when free so FE and BE indices match dcn_replay.h cleanly.
    const uint8_t fe = (!dcn321Link.valid || dcn321Link.fe != dig) ? dig : ((dcn321Link.fe == 1u) ? 0u : 1u);
    const uint32_t pitchPx = rn_pitch_pixels(m.hactive);
    const uint64_t surfBytes = static_cast<uint64_t>(pitchPx) * 4ull * m.vactive;
    IODeviceMemory *bar0Alloc = bar0Mem ? bar0Mem : pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
    const uint64_t surfOff = dcn321Pipe1AllocOff(surfBytes, bar0Alloc ? static_cast<uint64_t>(bar0Alloc->getLength()) : 0ull);
    const bool useHubp = (mpArg >= 2u);

    uint32_t ok = 1u, step = 0u;
    uint32_t dom1Before = R2(0x0083u), dom1After = dom1Before;
    uint32_t compbuf = R2(0x04bau), det0 = R2(0x04bbu), det1 = R2(0x04bcu);
    uint32_t otg1Fc0 = 0, otg1Fc1 = 0, optc1 = 0, fifo1 = 0, hubp1 = 0, beCntl = 0, beEn = 0, optc0After = 0;
    uint32_t dmubCntl = R2(reg::kDmubCntl), dmubScr0 = R2(reg::kDmubScratch0);
    uint32_t dmubWp0 = R2(reg::kDmubInbox1Wptr), dmubRp0 = R2(reg::kDmubInbox1Rptr), dmubRp1 = 0;
    uint32_t dpTrainedRate = 0, dpTrainedLanes = 0, dpSteer = 0, dpStream = 0;
    auto fail = [&](uint32_t s) { if (ok) { ok = 0u; step = s; } };

    {
        const uint32_t dent = R1(reg::kDentistDispclkCntl);
        if (dent != 0xffffffffu) {
            int chg = 0;
            const uint32_t nextDent = rn_dispclk_register(dent, &m, &chg);
            if (chg) { W1(reg::kDentistDispclkCntl, nextDent); IOSleep(5); }
            const uint32_t eff = dispclkKhz(R1(reg::kDentistDispclkCntl));
            if (eff) dcn321DispclkKhz = eff;
            if (static_cast<uint64_t>(m.pclk_khz) * 10175ull > static_cast<uint64_t>(eff) * 10000ull) fail(1);
        }
    }

    bool hubpReady = false;
    if (ok && useHubp) {
        if ((dom1Before & 0xC0000000u) != 0u) {
            const uint32_t origIpReq = R2(0x0095u) & 1u;
            if (!origIpReq) W2(0x0095u, 1u);
            W2(0x0082u, 0x1u);
            waitR2(0x0083u, 0xC0000000u, 0u, 10);
            if (!origIpReq) W2(0x0095u, 0u);
        }
        dom1After = R2(0x0083u);
        if ((dom1After & 0xC0000000u) != 0u) {
            fail(2);
        } else {
            W1(0x009au, 0x00ff00ffu);
            W1(0x00b6u, R1(0x00b6u) | (1u << 4));

            compbuf = R2(0x04bau);
            const uint32_t curComp = (compbuf >> 8) & 0x1fu;
            const uint32_t avail = (curComp < 18u) ? (20u - curComp) : 2u;
            const uint32_t det0Cur = (R2(0x04bbu) >> 8) & 0x1fu;
            const uint32_t seg0 = (det0Cur >= 3u && det0Cur + 6u <= avail) ? det0Cur : (avail * 2u / 3u);
            const uint32_t seg1 = (avail > seg0) ? (avail - seg0) : 0u;
            if (seg1 == 0u) {
                fail(3);
            } else {
                if (seg0 != det0Cur) {
                    W2(0x04bbu, seg0);
                    if (det0Cur > seg0) waitR2(0x04bbu, 0x1f00u, seg0 << 8, 200);
                }
                W2(0x04bcu, seg1 > 9u ? 9u : seg1);
                det0 = R2(0x04bbu);
                det1 = R2(0x04bcu);
                compbuf = R2(0x04bau);
                if ((compbuf & 0x80000000u) != 0u) {
                    fail(5);
                } else {
                    IODeviceMemory *bar0 = bar0Mem ? bar0Mem : pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
                    if (bar0 && surfOff + surfBytes <= bar0->getLength()) {
                        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
                            bar0->getPhysicalAddress() + surfOff, surfBytes, kIODirectionOut);
                        if (md) {
                            if (md->prepare() == kIOReturnSuccess) {
                                IOMemoryMap *mp = md->map(kIOMapWriteCombineCache);
                                if (mp) {
                                    uint32_t *dst = reinterpret_cast<uint32_t *>(mp->getVirtualAddress());
                                    for (uint32_t y = 0; y < m.vactive; y++) {
                                        uint32_t *row = dst + static_cast<size_t>(y) * pitchPx;
                                        const bool yb = (y < 4 || y + 4 >= m.vactive);
                                        const uint32_t g = (y * 200u) / m.vactive;
                                        for (uint32_t x = 0; x < m.hactive; x++) {
                                            if (yb || x < 4 || x + 4 >= m.hactive) row[x] = 0x00ffffffu;
                                            else {
                                                const uint32_t r = (x * 180u) / m.hactive;
                                                const uint32_t b = 120u + (((x >> 5) ^ (y >> 5)) & 1u) * 80u;
                                                row[x] = (r << 16) | (g << 8) | b;
                                            }
                                        }
                                    }
                                    __sync_synchronize();
                                    mp->release();
                                    hubpReady = true;
                                }
                                md->complete();
                            }
                            md->release();
                        }
                    }
                    if (!hubpReady) fail(6);
                }
            }
        }
    }

    if (ok) {
        W2(0x18e6u, R2(0x18e6u) | 1u);
        waitR2(0x18e6u, 2u, 2u, 10);
        W2(0x1adfu, 3u);
        waitR2(0x1adfu, 4u, 4u, 10);
        W2(0x1c05u, 3u);
        if (!waitR2(0x1c05u, 0x100u, 0x100u, 10)) fail(7);
    }

    // Program Pipe 1 DP_DTO1 clock (DPREFCLK = 0x2ab77490 Hz = 716.666 MHz, leaves Pipe 0 PHYPLL0 untouched!).
    if (ok) {
        constexpr uint32_t kDprefclkHz = 0x2ab77490u;
        const uint32_t phase = twoPix ? (m.pclk_khz * 500u) : (m.pclk_khz * 1000u);
        const uint32_t divBits = twoPix ? 0x10u : 0x30u; // OTG1 [5:3]: DIVK2=DIV_BY_2 (2-pix) or DIV_BY_4 (1-pix)
        W1(reg::kOtgPixelRateDiv, (R1(reg::kOtgPixelRateDiv) & ~(0x7u << 3)) | divBits);
        W1(0x0086u, kDprefclkHz); // DP_DTO1_MODULO
        W1(0x0085u, phase);       // DP_DTO1_PHASE
        W1(0x0084u, 0x00001090u); // OTG1_PIXEL_RATE_CNTL: DP_DTO1_ENABLE | OTG1_SRC=DP_DTO1 | SRC=DPREFCLK
    }

    PipeBaseline baseCopy = dcn321Baseline;
    if (baseCopy.dsclLbCtrl == 0) {
        const uint32_t lb0 = R2(reg::kDsclLbMemoryCtrl);
        if (lb0 != 0xffffffffu) baseCopy.dsclLbCtrl = lb0;
    }
    const ComputedRegs r = computeModeRegs(baseCopy, m);

    if (ok) {
        W3(0x0015u, 1u);
        W3(0x0016u, 0xfu);
        W3(0x0017u, 1u);
        W3(0x0018u, 0xffff0422u);
        W3(0x001au, 1u);
        W3(0x001bu, 0x0001f000u);
        W3(0x001cu, 0x0001f000u);
        W3(0x001du, 0x0001f000u);
        W3(0x001fu, 0u); W3(0x0020u, 0u); W3(0x0021u, 0u);
        W3(0x0022u, 0x00000014u);
        W3(0x03dcu, 0x00000101u);
        W3(0x03ddu, 0x00fff000u); W3(0x03deu, 0x00fff000u); W3(0x03dfu, 0x00fff000u);
        W3(0x03feu, 0x00000081u);
        W3(0x03ffu, 0x00002000u); W3(0x0400u, 0u);
        W3(0x0401u, 0x20000000u); W3(0x0402u, 0u);
        W3(0x0403u, 0u);          W3(0x0404u, 0x00002000u);

        W2(0x1899u, 0x00000011u);
        W2(0x189au, 0x00000000u);
        const DeepColorRegs dc8 = computeDeepColorRegs(false, R2(reg::kFmtBitDepthControl[1]), 0u, 0u, 0u, 0u);
        W2(reg::kFmtBitDepthControl[1], dc8.fmtBitDepthControl); // FMT1 8 bpc
        W2(0x189fu, 0x00000001u);
        W2(0x18a1u, 0x00003300u);

        W2(0x18b0u, (static_cast<uint32_t>(m.hactive) << 16) | m.vactive);
        W2(0x18b4u, 0u);
        W2(0x18aeu, hubpReady ? 0u : 0x00661001u);

        if (hubpReady) {
            constexpr uint32_t kHubpOff = 0x0dcu;
            constexpr uint32_t kDppOff = 0x16bu;
            W2(0x05f4u + kHubpOff, 0x00000001u);
            W2(0x05f3u + kHubpOff, 0x004e0011u); // HUBP_VTG_SEL=1 (VTG1), HUBP_BLANK_EN=1
            W2(0x05e5u + kHubpOff, 0x00000008u);
            W2(0x05e6u + kHubpOff, R2(0x05e6u));
            W2(0x05e7u + kHubpOff, 0x00000080u);
            W2(0x05e9u + kHubpOff, 0u); W2(0x05ebu + kHubpOff, 0u);
            W2(0x05edu + kHubpOff, 0u); W2(0x05efu + kHubpOff, 0u);
            W2(0x05eau + kHubpOff, r.viewportDim); W2(0x05ecu + kHubpOff, r.viewportDim);
            W2(0x05eeu + kHubpOff, r.viewportDim); W2(0x05f0u + kHubpOff, r.viewportDim);
            W2(0x05f1u + kHubpOff, R2(0x05f1u));
            W2(0x05f2u + kHubpOff, R2(0x05f2u));
            W2(0x05f6u + kHubpOff, R2(0x05f6u));
            W2(0x0607u + kHubpOff, (pitchPx - 1u));
            W2(0x061au + kHubpOff, 0u);
            W2(0x061bu + kHubpOff, 0x04100100u);
            W2(0x061cu + kHubpOff, 0x00000040u);
            const uint64_t mc = kRNVramMcBase + surfOff;
            W2(0x060bu + kHubpOff, static_cast<uint32_t>(mc >> 32));
            W2(0x060au + kHubpOff, static_cast<uint32_t>(mc));
            W2(0x0628u + kHubpOff, R2(0x0628u));
            W2(0x0647u + kHubpOff, R2(0x0647u));
            W2(0x0648u + kHubpOff, R2(0x0648u));
            W2(0x0649u + kHubpOff, R2(0x0649u));
            W2(0x0651u + kHubpOff, R2(0x0651u));
            W2(0x0655u + kHubpOff, R2(0x0655u));
            W2(0x065bu + kHubpOff, R2(0x065bu));
            W2(0x065du + kHubpOff, R2(0x065du));
            W2(0x066cu + kHubpOff, R2(0x066cu));
            W2(0x062du + kHubpOff, R2(0x062du));
            W2(0x062fu + kHubpOff, R2(0x062fu));
            W2(reg::kHubpreqBlankOffset0 + kHubpOff, r.blankOffset0);
            W2(reg::kHubpreqBlankOffset1 + kHubpOff, r.blankOffset1);
            W2(reg::kHubpreqDstDimensions + kHubpOff, r.dstDimensions);
            W2(reg::kHubpreqDstAfterScaler + kHubpOff, r.dstAfterScaler);
            W2(reg::kHubpreqVblankParams1 + kHubpOff, r.vblank1);
            W2(reg::kHubpreqVblankParams3 + kHubpOff, r.vblank3);
            W2(reg::kHubpreqNomParams1 + kHubpOff, r.nom1);
            W2(reg::kHubpreqNomParams5 + kHubpOff, r.nom5);
            W2(reg::kHubpreqTtuQosWm + kHubpOff, r.ttuQosWm);
            W2(reg::kHubpreqGlobalTtuCntl + kHubpOff, r.globalTtuCntl);
            W2(reg::kHubpreqTtuCntl0 + kHubpOff, r.ttuCntl0);
            W2(reg::kHubpreqTtuCntl1 + kHubpOff, r.ttuCntl1);
            W2(reg::kHubpreqPerLineDelPre + kHubpOff, r.perLineDelPre);
            W2(reg::kHubpreqPerLineDel + kHubpOff, r.perLineDel);
            W2(reg::kHubpreqRefFreqToPix + kHubpOff, r.refFreqToPix);

            static constexpr uint32_t kDppCopyRegs[] = {
                0x0cc5u, 0x0ccfu, 0x0cd0u, 0x0cd4u, 0x0cd5u, 0x0cd6u, 0x0cddu,
                0x0ce0u, 0x0ce1u, 0x0ce2u, 0x0ce3u, 0x0ce4u, 0x0ce5u,
                0x0cfeu, 0x0d19u,
                0x0d22u, 0x0d23u, 0x0d24u, 0x0d25u, 0x0d26u, 0x0d27u,
                0x0d2fu, 0x0d30u, 0x0d31u, 0x0d32u, 0x0d33u, 0x0d34u,
                0x0d40u, 0x0d87u
            };
            for (uint32_t r0 : kDppCopyRegs) W2(r0 + kDppOff, R2(r0));
            W2(0x0cfbu + kDppOff, 0u); // DSCL1_SCL_MODE = bypass
            W2(reg::kDsclRecoutSize + kDppOff, r.viewportDim);
            W2(reg::kDsclMpcSize + kDppOff, r.viewportDim);
            W2(reg::kDsclLbMemoryCtrl + kDppOff, r.dsclLbCtrl);
            W2(reg::kDsclLbMemoryCtrl + kDppOff, r.dsclLbCtrl);
        }

        W2(0x1adau, 0x00001000u);
        W2(0x1adbu, 0xfff10000u);
        W2(0x1adcu, 0u);
        W2(0x1adeu, 0u);
        W2(0x1ae0u, 0u);
        constexpr uint32_t kOtgOff = 0x080u;
        W2(reg::kOtg0HTotal + kOtgOff, r.otgHTotal);
        W2(reg::kOtg0HBlankStartEnd + kOtgOff, r.otgHBlankStartEnd);
        W2(reg::kOtg0HSyncA + kOtgOff, r.otgHSyncA);
        W2(reg::kOtg0HSyncACntl + kOtgOff, r.otgHSyncACntl);
        W2(0x1b2eu + kOtgOff, 0x00030000u);
        W2(reg::kOtg0VTotal + kOtgOff, r.otgVTotal);
        W2(0x1b30u + kOtgOff, r.otgVTotal);
        W2(0x1b31u + kOtgOff, r.otgVTotal);
        W2(0x1b33u + kOtgOff, 0x00020003u);
        W2(reg::kOtg0VBlankStartEnd + kOtgOff, r.otgVBlankStartEnd);
        W2(reg::kOtg0VSyncA + kOtgOff, r.otgVSyncA);
        W2(reg::kOtg0VSyncACntl + kOtgOff, r.otgVSyncACntl);
        W2(reg::kOtg0VStartup + kOtgOff, r.otgVStartup);
        W2(reg::kOtg0VUpdate + kOtgOff, r.otgVUpdate);
        W2(reg::kOtg0VReady + kOtgOff, r.otgVReady);
        W2(0x1bdbu, 0x02000000u);
        W2(0x1c04u, 0u);
        W2(0x1c0au, 0u);
        W2(0x052fu, r.vtgControl | bit::kVtgEnable);
        W2(reg::kOtg0Control + kOtgOff, 0x00000201u);
        if (!waitR2(reg::kOtg0Control + kOtgOff, bit::kOtgCurrentMasterEnState, bit::kOtgCurrentMasterEnState, 200)) fail(9);
    }

    const uint32_t feOff = static_cast<uint32_t>(fe) * reg::kDigStride;
    const uint32_t beOff = static_cast<uint32_t>(dig) * reg::kDigStride;
    const uint32_t beReg = reg::kDig0BeCntl + beOff;
    const uint32_t beEnReg = reg::kDig0BeEnCntl + beOff;
    const uint32_t fifoReg = reg::kDig0FifoCtrl0 + feOff;
    const uint32_t feBit = 1u << (8u + fe);

    if (ok) {
        const uint32_t digBeCntlB = (b2 + beReg) * 4u;
        const uint32_t digBeEnCntlB = (b2 + beEnReg) * 4u;
        const uint32_t dpLinkCntlB = (b2 + rn_navi33::dp_train::kRegDpLinkCntl + beOff) * 4u;
        const uint32_t dpConfigB = (b2 + rn_navi33::dp_train::kRegDpConfig + beOff) * 4u;
        const uint32_t dpDphyCntlB = (b2 + rn_navi33::dp_train::kRegDpDphyCntl + beOff) * 4u;
        const uint32_t dpPatSelB = (b2 + rn_navi33::dp_train::kRegDpDphyTrainingPatternSel + beOff) * 4u;
        const uint32_t dpScramB = (b2 + rn_navi33::dp_train::kRegDpDphyScramCntl + beOff) * 4u;
        auto upd = [&](uint32_t regByte, uint32_t mask, uint32_t val) { wr(regByte, (rd(regByte) & ~mask) | (val & mask)); };
        auto sendDpTx = [&](uint8_t action, uint8_t modeOrLane, uint8_t lanes, uint32_t symclk10k) -> bool {
            uint8_t txCmd[64] {};
            txCmd[0] = 128; txCmd[1] = 1; txCmd[3] = 60;
            txCmd[4 + 0] = phy; txCmd[4 + 1] = action; txCmd[4 + 2] = modeOrLane; txCmd[4 + 3] = lanes;
            memcpy(txCmd + 4 + 4, &symclk10k, 4);
            txCmd[4 + 8] = static_cast<uint8_t>(hpd + 1u);
            txCmd[4 + 9] = static_cast<uint8_t>(1u << fe);
            txCmd[4 + 10] = (action == 1) ? 0 : 19;
            txCmd[4 + 11] = (action == 11) ? 0xf6 : 0xf4;
            return dcn321DmubCmd(txCmd);
        };
        auto auxRd = [&](uint32_t addr, uint8_t *buf, uint32_t len) -> bool {
            for (int t = 0; t < 6; t++) { if (dpcdRead(aux, addr, buf, len)) return true; IODelay(500); }
            return false;
        };
        auto auxWr = [&](uint32_t addr, const uint8_t *buf, uint32_t len) -> bool {
            for (int t = 0; t < 6; t++) { if (dpcdWrite(aux, addr, buf, len)) return true; IODelay(500); }
            return false;
        };

        uint8_t d3 = 2, d0 = 1;
        auxWr(0x600, &d3, 1);
        sendDpTx(7, 0, reqLanes, 0);
        bool phyActive = false;
        uint8_t activeRate = 0, activeLanes = 0;
        auto setPhyLink = [&](uint8_t rate, uint8_t lanes, const uint8_t swing[4], const uint8_t pre[4]) -> bool {
            const uint32_t symclk10k = static_cast<uint32_t>(rate) * 2700u;
            if (!phyActive || rate != activeRate || lanes != activeLanes) {
                if (phyActive) sendDpTx(0, 0, activeLanes, 0);
                if (!sendDpTx(1, 0, lanes, symclk10k)) return false;
                if (!(R1(reg::kSymClkEnable[phy]) & 1u)) return false;
                upd(digBeCntlB, 7u << 28, static_cast<uint32_t>(hpd) << 28);
                upd(digBeCntlB, 0x7Fu << 8, feBit);
                upd(digBeCntlB, 0xFu << 16, 0u); // DIG_MODE = DP
                upd(digBeEnCntlB, 1u, 1u);
                upd(dpConfigB, 3u, static_cast<uint32_t>(lanes - 1u));
                upd(dpScramB, 1u << 4, 1u << 4);
                auxWr(0x600, &d0, 1);
                IOSleep(10);
                phyActive = true; activeRate = rate; activeLanes = lanes;
            }
            for (uint8_t i = 0; i < lanes; i++) {
                sendDpTx(11, rn_navi33::dp_train::encodeLaneDrive(swing[i], pre[i]), lanes, symclk10k);
            }
            return true;
        };
        auto setHwPattern = [&](uint8_t dpcdTps) {
            if (!phyActive) return;
            if (dpcdTps == rn_navi33::dp_train::kTpsDisable) {
                upd(dpLinkCntlB, 1u << 4, 1u << 4);
                return;
            }
            uint32_t hwPat = rn_navi33::dp_train::kHwPatTps1;
            if (dpcdTps == rn_navi33::dp_train::kTps2) hwPat = rn_navi33::dp_train::kHwPatTps2;
            else if (dpcdTps == rn_navi33::dp_train::kTps3) hwPat = rn_navi33::dp_train::kHwPatTps3;
            else if (dpcdTps == rn_navi33::dp_train::kTps4) hwPat = rn_navi33::dp_train::kHwPatTps4;
            upd(dpPatSelB, 3u, hwPat);
            upd(dpLinkCntlB, 1u << 4, 0u);
            upd(dpDphyCntlB, 1u << 16, 0u);
        };
        auto delayUs = [&](uint32_t us) { if (us >= 1000u) IOSleep((us + 999u) / 1000u); else IODelay(us); };
        rn_navi33::dp_train::TrainResult tr = rn_navi33::dp_train::trainLink(
            caps, reqRate, reqLanes, auxRd, auxWr, setPhyLink, setHwPattern, delayUs);
        dpTrainedRate = tr.trainedRate;
        dpTrainedLanes = tr.trainedLanes;
        dmubRp1 = R2(reg::kDmubInbox1Rptr);
        if (!tr.ok) {
            if (phyActive) sendDpTx(0, 0, activeLanes, 0);
            fail(10);
        } else {
            // Configure DP stream encoder on FE (OTG1 -> DIG_FE -> DIG_BE) matching dcn_replay.h.
            W2(reg::kDig0FeCntl + feOff, 0x01000101u); // OTG_SELECT=1 (OTG1), DIG_FE_ENABLE=1
            W2(0x2092u + feOff, 0x21c98000u);         // DIG_FIFO_CTRL1
            W2(reg::kDp0PixelFormat + feOff, bit::kDpComponentDepth8bpc | (twoPix ? bit::kDpPixelPerCycle2 : 0u));
            W2(reg::kDp0MsaColorimetry + feOff, bit::kDpMsaMisc0Bpc8);
            W2(reg::kDp0MsaMisc + feOff, 0u);
            uint32_t msa[4] {};
            dpMsaTiming(m, msa);
            for (uint32_t i = 0; i < 4u; i++) W2(reg::kDp0MsaTiming + feOff + i, msa[i]);
            W2(reg::kDp0VidTiming + feOff, R2(reg::kDp0VidTiming + feOff) & ~bit::kDpMnGenerate);
            W2(reg::kDp0VidN + feOff, kDpVideoN);
            W2(reg::kDp0VidM + feOff, dpVideoM(tr.trainedRate, m.pclk_khz));
            W2(reg::kDp0VidTiming + feOff, bit::kDpMnGenerate | (twoPix ? bit::kDpNMultiply2 : 0u));
            W2(0x2115u + feOff, 0x01000000u); // DP_VID_MSA_VBID
            W2(0x2113u + feOff, 0x10102000u); // DP_LINK_FRAMING_CNTL
            // Reset DIG FIFO + DP_STEER_FIFO, then enable DP video stream.
            const uint32_t fBase = (7u << 2) | (twoPix ? bit::kFifoOutputPixelMode : 0u);
            W2(fifoReg, fBase | 2u);
            waitR2(fifoReg, 1u << 20, 1u << 20, 10);
            W2(fifoReg, fBase);
            waitR2(fifoReg, 1u << 20, 0u, 10);
            W2(fifoReg, fBase | 1u);
            W2(reg::kDp0SteerFifo + feOff, 0x3f000001u);
            IODelay(20);
            W2(reg::kDp0SteerFifo + feOff, 0x3f000040u);
            W2(reg::kDp0SteerFifo + feOff, 0x3f000000u);
            W2(reg::kDp0StreamCntl + feOff, 0x00000001u);
            waitR2(reg::kDp0StreamCntl + feOff, bit::kDpStreamActive, bit::kDpStreamActive, 100);
            IOSleep(10);
            if (hubpReady) {
                W2(0x05f3u + 0x0dcu, 0x004e0010u | (1u << 31)); // HUBP_VTG_SEL=1, unblank
            }
            const uint32_t frameMs = m.pclk_khz ? static_cast<uint32_t>(static_cast<uint64_t>(m.htotal) * m.vtotal / m.pclk_khz) + 1u : 17u;
            IOSleep(2 * frameMs);
            W2(0x1adau, 0x00001000u);
            W2(reg::kDp0SteerFifo + feOff, 0x3f000040u);
            W2(reg::kDp0SteerFifo + feOff, 0x3f000000u);
            IOSleep(3 * frameMs);
            otg1Fc0 = R2(reg::kOtg0FrameCount + 0x080u) & 0x00ffffffu;
            IOSleep(2 * frameMs);
            otg1Fc1 = R2(reg::kOtg0FrameCount + 0x080u) & 0x00ffffffu;
            optc1 = R2(0x1adau);
            fifo1 = R2(fifoReg);
            hubp1 = hubpReady ? R2(0x05f3u + 0x0dcu) : 0u;
            beCntl = R2(beReg);
            beEn = R2(beEnReg);
            dpSteer = R2(reg::kDp0SteerFifo + feOff);
            dpStream = R2(reg::kDp0StreamCntl + feOff);
            optc0After = R2(reg::kOptcInputGlobalControl);
            if (otg1Fc0 == otg1Fc1) fail(12);
            if (optc1 & bit::kOptcUnderflowOccurredCurrent) {
                if (hubpReady) {
                    W2(0x05f3u + 0x0dcu, 0x004e0011u);
                    W2(0x18aeu, 0x00661001u);
                    W2(0x1adau, 0x00001000u);
                    IOSleep(3 * frameMs);
                    optc1 = R2(0x1adau);
                }
                fail(13);
            }
            if (fifo1 & bit::kFifoError) fail(14);
            if (dpSteer & bit::kDpSteerOverflowFlag) fail(15);
        }
    }

    if (ok) {
        dcn321Pipe1Active = true;
        dcn321Pipe1Mode = m;
        dcn321Pipe1Pitch = pitchPx;
        dcn321Pipe1ScanoutOff = surfOff;
        dcn321Pipe1Dig = dig;
        dcn321Pipe1Fe = fe;
        dcn321Pipe1Hpd = hpd;
        dcn321Pipe1Ddc = aux;
        dcn321Pipe1EdidBytes = (rawEdid && rawEdidBytes <= sizeof(dcn321Pipe1Edid)) ? rawEdidBytes : 0u;
        if (dcn321Pipe1EdidBytes) memcpy(dcn321Pipe1Edid, rawEdid, dcn321Pipe1EdidBytes);
    }
    const char *const pn[] = {"ok", "step", "is_dp", "mp_arg", "hubp_ready", "dig", "fe", "hpd",
                              "width", "height", "refresh", "pclk_khz", "two_pix",
                              "rate", "lanes", "dp_steer", "dp_stream",
                              "dom1_before", "dom1_after", "compbuf", "det0", "det1",
                              "otg1_fc0", "otg1_fc1", "optc1", "fifo1", "hubp1",
                              "be_cntl", "be_en", "optc0_after",
                              "dmub_cntl", "dmub_scr0", "dmub_wp0", "dmub_rp0", "dmub_rp1"};
    const uint32_t pv[] = {ok, step, 1u, mpArg, hubpReady ? 1u : 0u, dig, fe, hpd,
                           m.hactive, m.vactive, m.refresh_hz, m.pclk_khz, twoPix ? 1u : 0u,
                           dpTrainedRate, dpTrainedLanes, dpSteer, dpStream,
                           dom1Before, dom1After, compbuf, det0, det1,
                           otg1Fc0, otg1Fc1, optc1, fifo1, hubp1,
                           beCntl, beEn, optc0After,
                           dmubCntl, dmubScr0, dmubWp0, dmubRp0, dmubRp1};
    rnPublish(this, "dcn321-pipe1", pn, pv, sizeof(pv) / sizeof(pv[0]));
    IOLog("RedNavi: DCN 3.2.1 Pipe 1 DP (%ux%u@%u pclk=%u 2pix=%u rate=0x%x/%u, dig=%u fe=%u): ok=%u step=%u fc=%u->%u optc1=0x%x fifo1=0x%x steer=0x%x\n",
          m.hactive, m.vactive, m.refresh_hz, m.pclk_khz, twoPix ? 1u : 0u, dpTrainedRate, dpTrainedLanes, dig, fe, ok, step, otg1Fc0, otg1Fc1, optc1, fifo1, dpSteer);
    return ok != 0u;
}

void RedNaviProbe::dcn321ProbeDp() {
    uint32_t dpArg = 0;
    if (!bootArg("rednavi_dcn321_dp", &dpArg, sizeof(dpArg)) || dpArg == 0u) return;
    uint32_t b1 = 0, b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b1, 1) || !ipBase(kRNHwIdDmu, &b2, 2)) return;
    if (!vbiosCopy) dumpVbios();
    if (!vbiosCopy) {
        setProperty("dcn321-dp-status", "no vbios");
        return;
    }

    rn_navi33::vbios::ConnectorTable tbl {};
    if (!rn_navi33::vbios::parseDisplayObjects(
            static_cast<const uint8_t *>(vbiosCopy->getBytesNoCopy()),
            vbiosCopy->getLength(), &tbl) || !tbl.valid) {
        setProperty("dcn321-dp-status", "vbios connector parse failed");
        return;
    }

    // 1. Enable HPD sense on all VBIOS connectors (GOP only enables the boot port's HPD),
    // read raw DC_GPIO_HPD_Y and HPD0..4_DC_HPD_INT_STATUS, and publish inventory.
    for (uint32_t i = 0; i < tbl.count; i++) {
        const auto &c = tbl.entries[i];
        if (!c.valid || c.hpdSel >= 5u) continue;
        const uint32_t ctlOff = (b2 + rn_navi33::modeset::reg::kHpd0Control + c.hpdSel * rn_navi33::modeset::reg::kHpdStride) * 4u;
        if (ctlOff + 4u <= regs->getLength()) {
            const uint32_t cur = rd(ctlOff);
            if (cur != 0xffffffffu && !(cur & rn_navi33::modeset::bit::kHpdControlEn))
                wr(ctlOff, cur | rn_navi33::modeset::bit::kHpdControlEn);
        }
    }
    IOSleep(5);
    const uint32_t gpioHpdY = ((b2 + rn_navi33::modeset::reg::kDcGpioHpdY) * 4u + 4u <= regs->getLength())
        ? rd((b2 + rn_navi33::modeset::reg::kDcGpioHpdY) * 4u) : 0u;

    uint32_t hpdRaw[5] {};
    uint32_t connectedMask = 0, dpConnMask = 0, hdmiConnMask = 0;
    for (uint32_t i = 0; i < 5u; i++) {
        const uint32_t off = (b2 + rn_navi33::modeset::reg::kHpd0IntStatus + i * rn_navi33::modeset::reg::kHpdStride) * 4u;
        hpdRaw[i] = off + 4u <= regs->getLength() ? rd(off) : 0xffffffffu;
        if (rn_navi33::modeset::hpdSenseConnected(hpdRaw[i])) connectedMask |= (1u << i);
    }

    uint32_t dpCount = 0, hdmiCount = 0;
    int pickIdx = -1, pickSecHdmi = -1;
    for (uint32_t i = 0; i < tbl.count; i++) {
        const auto &c = tbl.entries[i];
        if (!c.valid || c.hpdSel >= 5u) continue;
        const bool conn = (connectedMask & (1u << c.hpdSel)) != 0u;
        if (c.linkType == rn_navi33::modeset::LinkType::DisplayPort) {
            dpCount++;
            if (conn) {
                dpConnMask |= (1u << c.hpdSel);
                if (pickIdx < 0 && !(dcn321Link.valid && dcn321Link.dig == c.dig)) pickIdx = static_cast<int>(i);
            }
        } else if (c.linkType == rn_navi33::modeset::LinkType::Hdmi) {
            hdmiCount++;
            if (conn) {
                hdmiConnMask |= (1u << c.hpdSel);
                if (pickSecHdmi < 0 && !(dcn321Link.valid && dcn321Link.dig == c.dig)) pickSecHdmi = static_cast<int>(i);
            }
        }
    }
    {
        const char *const hn[] = {"hpd0", "hpd1", "hpd2", "hpd3", "hpd4", "gpio_hpd_y", "connected_mask", "dp_connected_mask", "hdmi_connected_mask", "vbios_count", "dp_count", "hdmi_count"};
        const uint32_t hv[] = {hpdRaw[0], hpdRaw[1], hpdRaw[2], hpdRaw[3], hpdRaw[4], gpioHpdY, connectedMask, dpConnMask, hdmiConnMask, tbl.count, dpCount, hdmiCount};
        rnPublish(this, "dcn321-hpd", hn, hv, sizeof(hv) / sizeof(hv[0]));
    }
    // Probe secondary HDMI monitor EDID (if a second monitor is attached on HDMI while DP is active on Pipe 0).
    if (pickSecHdmi >= 0) {
        const auto &hc = tbl.entries[pickSecHdmi];
        if (hc.ddcLine < 5u) {
            uint8_t hEdid[256] {};
            static const uint8_t kHdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
            bool hOk = dcn321I2cReadBlock(b2, hc.ddcLine, 0, 0, hEdid, 128) || dcn321I2cReadBlock(b2, hc.ddcLine, 0, 0, hEdid, 128);
            uint32_t hBytes = 0;
            rn_edid_info hInfo {};
            if (hOk && memcmp(hEdid, kHdr, sizeof(kHdr)) == 0) {
                uint8_t sum = 0;
                for (int i = 0; i < 128; i++) sum = static_cast<uint8_t>(sum + hEdid[i]);
                if (sum == 0) {
                    hBytes = 128;
                    if (hEdid[126] >= 1 && (dcn321I2cReadBlock(b2, hc.ddcLine, 0, 128, hEdid + 128, 128) || dcn321I2cReadBlock(b2, hc.ddcLine, 0, 128, hEdid + 128, 128))) {
                        uint8_t es = 0;
                        for (int i = 128; i < 256; i++) es = static_cast<uint8_t>(es + hEdid[i]);
                        if (es == 0) hBytes = 256;
                    }
                    hOk = rn_edid_parse(hEdid, hBytes, &hInfo) == 0;
                } else {
                    hOk = false;
                }
            } else {
                hOk = false;
            }
            const uint32_t sw = (hOk && hInfo.mode_count > 0) ? hInfo.modes[0].hactive : 0u;
            const uint32_t sh = (hOk && hInfo.mode_count > 0) ? hInfo.modes[0].vactive : 0u;
            const uint32_t shz = (hOk && hInfo.mode_count > 0) ? hInfo.modes[0].refresh_hz : 0u;
            const char *const sn[] = {"dig", "phy", "hpd", "ddc", "edid_ok", "edid_bytes", "modes", "native_w", "native_h", "native_hz"};
            const uint32_t sv[] = {hc.dig, hc.phyId, hc.hpdSel, hc.ddcLine, hOk ? 1u : 0u, hBytes, hOk ? hInfo.mode_count : 0u, sw, sh, shz};
            rnPublish(this, "dcn321-secondary-hdmi", sn, sv, sizeof(sv) / sizeof(sv[0]));
            if (hBytes > 0) {
                if (OSData *ed = OSData::withBytes(hEdid, hBytes)) { setProperty("dcn321-secondary-edid", ed); ed->release(); }
            }
            IOLog("RedNavi: DCN 3.2.1 secondary HDMI: dig=%u hpd=%u ddc=%u edidOk=%d (%ux%u@%u, %u modes)\n",
                  hc.dig, hc.hpdSel, hc.ddcLine, hOk ? 1 : 0, sw, sh, shz, hOk ? hInfo.mode_count : 0u);
            uint32_t b3 = 0;
            if (hOk && hInfo.mode_count > 0 && ipBase(kRNHwIdDmu, &b1, 1) && ipBase(kRNHwIdDmu, &b3, 3)) {
                dcn321BringUpSecondaryHdmi(b1, b2, b3, hc.dig, hc.phyId, hc.hpdSel, hc.ddcLine, hInfo, hEdid, hBytes);
            }
        }
    }
    if (pickIdx < 0) {
        setProperty("dcn321-dp-status", dpConnMask ? "DP already active on Pipe 0" : "no secondary DP monitor detected on HPD");
        return;
    }

    const auto &conn = tbl.entries[pickIdx];
    const uint32_t aux = conn.ddcLine;
    if (aux >= 5u || conn.dig >= 5u || conn.phyId >= 5u) {
        setProperty("dcn321-dp-status", "invalid DP connector indices");
        return;
    }

    // 2. Configure ONLY this DP connector's AUX pad (DC_GPIO_DDCn_MASK, DC_GPIO_AUX_CTRL_5, DP_AUXn_AUX_CONTROL).
    const uint32_t maskReg = (b2 + 0x28d0u + aux * 4u) * 4u;
    const uint32_t ctrlReg = (b2 + 0x291du) * 4u;
    const uint32_t cntlReg = (b2 + rn_navi33::modeset::reg::kAux0Control + aux * rn_navi33::modeset::reg::kAuxStride) * 4u;
    const uint32_t rxReg = cntlReg + 0x0bu * 4u;
    const uint32_t padMaskBefore = rd(maskReg), padCtrlBefore = rd(ctrlReg), auxCntlBefore = rd(cntlReg);
    wr(maskReg, (padMaskBefore & ~((1u << 0) | (1u << 8))) | (1u << 4) | (1u << 12) | (1u << 16));
    wr(ctrlReg, padCtrlBefore & ~(1u << (12u + aux)));
    wr(rxReg, rd(rxReg) | (1u << 16));
    const uint32_t cntl = (auxCntlBefore & ~(7u << 20)) | (static_cast<uint32_t>(conn.hpdSel) << 20);
    wr(cntlReg, cntl | (1u << 0) | (1u << 4));
    for (int i = 0; i < 100 && !(rd(cntlReg) & (1u << 5)); i++) IODelay(10);
    wr(cntlReg, (rd(cntlReg) | (1u << 0)) & ~(1u << 4));
    for (int i = 0; i < 100 && (rd(cntlReg) & (1u << 5)); i++) IODelay(10);

    // 3. Read DPCD 0x0000..0x000E via AUX.
    uint8_t dpcd[16] {};
    uint32_t auxStatus = 0, auxReply = 0;
    bool auxOk = false;
    for (int i = 0; i < 5 && !auxOk; i++) {
        auxOk = auxTransfer(aux, 0x90, 0, dpcd, 16, &auxStatus, &auxReply);
        if (!auxOk) IOSleep(2);
    }
    rn_navi33::dp_train::SinkCaps caps {};
    const bool capsOk = auxOk && rn_navi33::dp_train::parseSinkCaps(dpcd, &caps);

    // 4. Read 128/256-byte EDID over I2C-over-AUX (I2C addr 0x50).
    uint8_t edidRaw[256] {};
    uint32_t edidBytes = 0;
    bool edidOk = false;
    rn_edid_info dpEdid {};
    if (auxOk) {
        auto auxI2cBlock = [&](uint8_t offset, uint8_t *dst, uint32_t len) -> bool {
            uint32_t st = 0, rep = 0;
            uint8_t offByte = offset;
            if (!auxTransfer(aux, 0x40, 0x50, &offByte, 1, &st, &rep)) return false;
            for (uint32_t pos = 0; pos < len; pos += 16) {
                const uint32_t chunk = (len - pos) < 16 ? (len - pos) : 16;
                const uint32_t act = (pos + chunk < len) ? 0x50u : 0x10u;
                bool chunkOk = false;
                for (int r = 0; r < 6 && !chunkOk; r++) {
                    chunkOk = auxTransfer(aux, act, 0x50, dst + pos, chunk, &st, &rep);
                    if (!chunkOk) IODelay(400);
                }
                if (!chunkOk) return false;
            }
            return true;
        };
        static const uint8_t kHdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
        if (auxI2cBlock(0, edidRaw, 128) && memcmp(edidRaw, kHdr, sizeof(kHdr)) == 0) {
            uint8_t sum = 0;
            for (int i = 0; i < 128; i++) sum = static_cast<uint8_t>(sum + edidRaw[i]);
            if (sum == 0) {
                edidBytes = 128;
                if (edidRaw[126] >= 1 && auxI2cBlock(128, edidRaw + 128, 128)) {
                    uint8_t extSum = 0;
                    for (int i = 128; i < 256; i++) extSum = static_cast<uint8_t>(extSum + edidRaw[i]);
                    if (extSum == 0) edidBytes = 256;
                }
                edidOk = rn_edid_parse(edidRaw, edidBytes, &dpEdid) == 0;
            }
        }
    }

    const uint32_t natW = (edidOk && dpEdid.mode_count > 0) ? dpEdid.modes[0].hactive : 0u;
    const uint32_t natH = (edidOk && dpEdid.mode_count > 0) ? dpEdid.modes[0].vactive : 0u;
    const uint32_t natHz = (edidOk && dpEdid.mode_count > 0) ? dpEdid.modes[0].refresh_hz : 0u;
    {
        const char *const pn[] = {"conn_idx", "phy", "dig", "hpd", "aux", "aux_ok", "caps_ok",
                                  "dpcd_rev", "max_rate", "max_lanes", "enhanced", "tps3", "tps4",
                                  "aux_status", "aux_reply", "edid_ok", "edid_bytes", "edid_modes",
                                  "native_w", "native_h", "native_hz"};
        const uint32_t pv[] = {static_cast<uint32_t>(pickIdx), conn.phyId, conn.dig, conn.hpdSel, aux,
                               auxOk ? 1u : 0u, capsOk ? 1u : 0u, caps.rev, caps.maxLinkRate, caps.maxLaneCount,
                               caps.enhancedFraming ? 1u : 0u, caps.tps3Supported ? 1u : 0u, caps.tps4Supported ? 1u : 0u,
                               auxStatus, auxReply, edidOk ? 1u : 0u, edidBytes, edidOk ? dpEdid.mode_count : 0u,
                               natW, natH, natHz};
        rnPublish(this, "dcn321-dp-probe", pn, pv, sizeof(pv) / sizeof(pv[0]));
    }
    if (edidBytes > 0) {
        if (OSData *ed = OSData::withBytes(edidRaw, edidBytes)) { setProperty("dcn321-dp-edid", ed); ed->release(); }
    }
    IOLog("RedNavi: DCN 3.2.1 DP probe: port[%d] phy=%u dig=%u hpd=%u aux=%u auxOk=%d dpcd=%02x/%02x/%ux edidOk=%d (%ux%u@%u, %u modes)\n",
          pickIdx, conn.phyId, conn.dig, conn.hpdSel, aux, auxOk ? 1 : 0, caps.rev, caps.maxLinkRate, caps.maxLaneCount,
          edidOk ? 1 : 0, natW, natH, natHz, edidOk ? dpEdid.mode_count : 0u);

    // 5. Optional Step 2 (rednavi_dcn321_dp=2): test DMUB transmitter + DP 1.4 SST link training, then power DP PHY back off.
    {
        uint32_t mpArg = 0;
        uint32_t b3 = 0;
        if (capsOk && edidOk && dpEdid.mode_count > 0 && !dcn321Pipe1Active &&
            bootArg("rednavi_multipipe", &mpArg, sizeof(mpArg)) && mpArg > 0u &&
            ipBase(kRNHwIdDmu, &b3, 3)) {
            if (dcn321BringUpSecondaryDp(b1, b2, b3, conn.dig, conn.phyId, static_cast<uint8_t>(conn.hpdSel), static_cast<uint8_t>(aux), caps, dpEdid, edidRaw, edidBytes)) {
                setProperty("dcn321-dp-status", "secondary DP active on Pipe 1");
                return;
            }
        }
    }
    if (dpArg < 2u || !capsOk) {
        setProperty("dcn321-dp-status", auxOk ? "probe ok (set rednavi_dcn321_dp=2 to test link training)" : "aux failed");
        return;
    }
    if (!dcn321DmubUp && !dcn321AttachDmub(b2)) {
        setProperty("dcn321-dp-status", "dmub unavailable for DP training");
        return;
    }

    const uint32_t symclkBefore = rd((b1 + rn_navi33::modeset::reg::kSymClkEnable[conn.phyId]) * 4u);
    auto sendDpTx = [&](uint8_t action, uint8_t modeOrLane, uint8_t lanes, uint32_t symclk10k) -> bool {
        uint8_t cmd[64] {};
        cmd[0] = 128; cmd[1] = 1; cmd[3] = 60;
        cmd[4 + 0] = conn.phyId;
        cmd[4 + 1] = action;
        cmd[4 + 2] = modeOrLane;
        cmd[4 + 3] = lanes;
        memcpy(cmd + 4 + 4, &symclk10k, 4);
        cmd[4 + 8] = static_cast<uint8_t>(conn.hpdSel + 1u);
        cmd[4 + 9] = 0;
        cmd[4 + 10] = (action == 1) ? 0 : 19;   // CONNECTOR_OBJECT_ID_DISPLAYPORT
        cmd[4 + 11] = (action == 11) ? 0xf6 : 0xf4;
        return dcn321DmubCmd(cmd);
    };

    const uint32_t dig = conn.dig;
    const uint32_t digBeCntl = (b2 + rn_navi33::modeset::reg::kDig0BeCntl + dig * rn_navi33::modeset::reg::kDigStride) * 4u;
    const uint32_t dpLinkCntl = (b2 + rn_navi33::dp_train::kRegDpLinkCntl + dig * rn_navi33::modeset::reg::kDigStride) * 4u;
    const uint32_t dpConfig = (b2 + rn_navi33::dp_train::kRegDpConfig + dig * rn_navi33::modeset::reg::kDigStride) * 4u;
    const uint32_t dpDphyCntl = (b2 + rn_navi33::dp_train::kRegDpDphyCntl + dig * rn_navi33::modeset::reg::kDigStride) * 4u;
    const uint32_t dpPatSel = (b2 + rn_navi33::dp_train::kRegDpDphyTrainingPatternSel + dig * rn_navi33::modeset::reg::kDigStride) * 4u;
    const uint32_t dpScram = (b2 + rn_navi33::dp_train::kRegDpDphyScramCntl + dig * rn_navi33::modeset::reg::kDigStride) * 4u;
    auto upd = [&](uint32_t regByte, uint32_t mask, uint32_t val) { wr(regByte, (rd(regByte) & ~mask) | (val & mask)); };

    uint8_t startRate = caps.maxLinkRate;
    uint8_t startLanes = caps.maxLaneCount;
    if (edidOk && dpEdid.mode_count > 0) {
        rn_navi33::dp_train::selectConfigForMode(caps, dpEdid.modes[0].pclk_khz, 24u, &startRate, &startLanes);
    }

    uint8_t d3 = 2, d0 = 1;
    dpcdWrite(aux, 0x600, &d3, 1);
    bool initOk = sendDpTx(7, 0, startLanes, 0);
    bool phyActive = false;
    uint8_t activeRate = 0, activeLanes = 0;
    uint32_t symclkAfter = 0;

    auto setPhyLink = [&](uint8_t rate, uint8_t lanes, const uint8_t swing[4], const uint8_t pre[4]) -> bool {
        const uint32_t symclk10k = static_cast<uint32_t>(rate) * 2700u;
        if (!phyActive || rate != activeRate || lanes != activeLanes) {
            if (phyActive) sendDpTx(0, 0, activeLanes, 0);
            if (!sendDpTx(1, 0, lanes, symclk10k)) return false;
            symclkAfter = rd((b1 + rn_navi33::modeset::reg::kSymClkEnable[conn.phyId]) * 4u);
            if (!(symclkAfter & 1u)) return false;   // NEVER touch DIG registers while PHY symbol clock is off
            upd(digBeCntl, 7u << 28, static_cast<uint32_t>(conn.hpdSel) << 28);
            upd(digBeCntl, 0xFu << 16, 0);           // DIG_MODE = DP
            upd(dpConfig, 3u, static_cast<uint32_t>(lanes - 1u));
            upd(dpScram, 1u << 4, 1u << 4);
            for (int r = 0; r < 5; r++) { if (dpcdWrite(aux, 0x600, &d0, 1)) break; IOSleep(2); }
            IOSleep(10);
            phyActive = true;
            activeRate = rate;
            activeLanes = lanes;
        }
        for (uint8_t i = 0; i < lanes; i++) {
            const uint8_t drive = rn_navi33::dp_train::encodeLaneDrive(swing[i], pre[i]);
            sendDpTx(11, drive, lanes, symclk10k);
        }
        return true;
    };

    auto setHwPattern = [&](uint8_t dpcdTps) {
        if (!phyActive) return;
        if (dpcdTps == rn_navi33::dp_train::kTpsDisable) {
            upd(dpLinkCntl, 1u << 4, 1u << 4);       // DP_LINK_TRAINING_COMPLETE
            return;
        }
        uint32_t hwPat = rn_navi33::dp_train::kHwPatTps1;
        if (dpcdTps == rn_navi33::dp_train::kTps2) hwPat = rn_navi33::dp_train::kHwPatTps2;
        else if (dpcdTps == rn_navi33::dp_train::kTps3) hwPat = rn_navi33::dp_train::kHwPatTps3;
        else if (dpcdTps == rn_navi33::dp_train::kTps4) hwPat = rn_navi33::dp_train::kHwPatTps4;
        upd(dpPatSel, 3u, hwPat);
        upd(dpLinkCntl, 1u << 4, 0);
        upd(dpDphyCntl, 1u << 16, 0);
    };

    auto auxRd = [&](uint32_t addr, uint8_t *buf, uint32_t len) -> bool { return dpcdRead(aux, addr, buf, len); };
    auto auxWr = [&](uint32_t addr, const uint8_t *buf, uint32_t len) -> bool { return dpcdWrite(aux, addr, buf, len); };
    auto delayUs = [&](uint32_t us) { if (us >= 1000u) IOSleep((us + 999u) / 1000u); else IODelay(us); };

    rn_navi33::dp_train::TrainResult tr = rn_navi33::dp_train::trainLink(
        caps, startRate, startLanes, auxRd, auxWr, setPhyLink, setHwPattern, delayUs);

    uint8_t laneSt[3] {};
    dpcdRead(aux, 0x202, laneSt, 3);
    if (phyActive) sendDpTx(0, 0, activeLanes, 0);   // leave DP transmitter cleanly off after test

    {
        const char *const tn[] = {"init_ok", "ok", "rate", "lanes", "cr_attempts", "eq_attempts", "fallbacks",
                                  "lane01", "lane23", "align", "symclk_before", "symclk_after"};
        const uint32_t tv[] = {initOk ? 1u : 0u, tr.ok ? 1u : 0u, tr.trainedRate, tr.trainedLanes,
                               tr.crAttempts, tr.eqAttempts, tr.fallbackCount,
                               laneSt[0], laneSt[1], laneSt[2], symclkBefore, symclkAfter};
        rnPublish(this, "dcn321-dp-train", tn, tv, sizeof(tv) / sizeof(tv[0]));
    }
    setProperty("dcn321-dp-status", tr.ok ? "DP link training PASSED" : "DP link training failed");
    IOLog("RedNavi: DCN 3.2.1 DP train: ok=%d rate=0x%02x lanes=%u cr=%u eq=%u fb=%u st=%02x,%02x,%02x symclk 0x%x->0x%x\n",
          tr.ok ? 1 : 0, tr.trainedRate, tr.trainedLanes, tr.crAttempts, tr.eqAttempts, tr.fallbackCount,
          laneSt[0], laneSt[1], laneSt[2], symclkBefore, symclkAfter);
}

void RedNaviProbe::dcnReplay() {
    uint32_t maxGroup = 0;
    if (!bootArg("rednavi_dcn_replay", &maxGroup, sizeof(maxGroup)) || maxGroup == 0) return;
    if (maxGroup > 14) maxGroup = 14;
    if (!board || !board->replay) { IOLog("RedNavi: replay: no register table for this board\n"); return; }
    const RNReplayReg *const replay = board->replay;
    const uint32_t replayCount = board->replay_count;
    uint32_t base[4] = {};
    for (uint32_t i = 0; i < 4; i++) if (!ipBase(kRNHwIdDmu, &base[i], i)) { IOLog("RedNavi: replay: no DMU base %u\n", i); return; }
    uint32_t regLen = static_cast<uint32_t>(regs->getLength());
    // State found before we touch anything (the VBIOS may have lit the pipe already), then quiesce it:
    // DC assumes the display is disabled before it programs the timing.
    {
        const uint32_t pre[16][2] = {{2, 0x1b41}, {2, 0x1b2a}, {2, 0x1b2f}, {2, RN_DIG(0x250c)}, {2, RN_DIG(0x248b)}, {2, RN_DIG(0x24b1)}, {2, RN_DIG(0x24b2)}, {2, RN_DIG(0x2511)}, {2, RN_DIG(0x2512)}, {1, 0x81}, {1, 0x64}, {1, 0x99}, {1, 0xb6}, {2, 0x475}, {2, 0x476}, {2, 0x46f}};
        const char *pn[16] = {"otg_control", "h_total", "v_total", "vid_stream_cntl", "fe_cntl", "be_cntl", "be_en", "vid_n", "vid_m", "dp_dto0_phase", "dentist_dispclk", "dppclk0_dto", "dppclk_dto_ctrl", "vm_fb_base", "vm_fb_top", "sdpif_cfg0"};
        uint32_t pv[16];
        for (int i = 0; i < 16; i++) pv[i] = rd((base[pre[i][0]] + pre[i][1]) * 4);
        RN_STEP("RedNavi: replay before: OTG_CONTROL=0x%08x H_TOTAL=0x%x V_TOTAL=0x%x VID_STREAM=0x%08x FE=0x%08x BE=0x%08x BE_EN=0x%08x VID_N=0x%x VID_M=0x%x DTO0=0x%08x\n", pv[0], pv[1], pv[2], pv[3], pv[4], pv[5], pv[6], pv[7], pv[8], pv[9]);
        rnPublish(this, "dcn-replay-pre", pn, pv, 16);
        uint32_t vidReg = (base[2] + RN_DIG(0x250c)) * 4, otgReg = (base[2] + 0x1b41) * 4;
        if (maxGroup >= 3) {
            if (rd(vidReg) & 1) {                                           // stop the DP video stream first
                wr(vidReg, rd(vidReg) & ~1u);
                settle("replay: video off", vidReg, 1u << 16, 0, 200);
                RN_STEP("RedNavi: replay: DP video stream stopped, VID_STREAM=0x%08x\n", rd(vidReg));
            }
            if (rd(otgReg) & 1) {                                           // optc1_disable_crtc
                wr(otgReg, rd(otgReg) & ~1u);
                settle("replay: OTG off", otgReg, 1u << 16, 0, 400);
                RN_STEP("RedNavi: replay: OTG disabled, OTG_CONTROL=0x%08x\n", rd(otgReg));
            }
        }
    }
    static const char *const names[15] = {"", "clocks", "optc clocks", "otg timing", "opp", "mpc", "dig/dp stream", "otg enable", "test pattern", "dp stream enable", "hubbub", "dpp and clocks", "mpc tree", "hubp surface", "pattern off"};
    uint32_t mismatches = 0;
    OSDictionary *mm = OSDictionary::withCapacity(16);
    const rn_mode_ctx modeCtx = {&selMode, selPitch, 4};
    const rn_mode *baseMode = rn_base_mode();
    const bool baseState = selMode.pclk_khz == baseMode->pclk_khz && selMode.hactive == baseMode->hactive &&
                           selMode.vactive == baseMode->vactive && selMode.htotal == baseMode->htotal && selMode.vtotal == baseMode->vtotal;
    // The value to write for a table entry: the captured one, or the one computed for the selected mode.
    auto valueFor = [&](const RNReplayReg &r) {
        uint32_t v = r.value;
        if (!baseState) rn_mode_register(r.name, r.value, &modeCtx, &v);
        return v;
    };
    if (!baseState && maxGroup >= 1) {                                       // DISPCLK high enough for the pixel clock?
        uint32_t dentOff = (base[1] + 0x64) * 4, cur = rd(dentOff);
        int changed = 0;
        uint32_t nv = rn_dispclk_register(cur, &selMode, &changed);
        if (changed) {
            wr(dentOff, nv);
            IOSleep(5);
            RN_STEP("RedNavi: replay: DENTIST_DISPCLK_CNTL 0x%08x -> 0x%08x (read back 0x%08x) for %u kHz\n", cur, nv, rd(dentOff), selMode.pclk_khz);
        } else {
            RN_STEP("RedNavi: replay: DENTIST_DISPCLK_CNTL 0x%08x is enough for %u kHz\n", cur, selMode.pclk_khz);
        }
        setProperty("dentist-dispclk-cntl", static_cast<uint64_t>(rd(dentOff)), 32);
    }
    for (uint32_t g = 1; g <= maxGroup; g++) {
        RN_STEP("RedNavi: replay group %u: %s\n", g, names[g]);
        { char t[40]; snprintf(t, sizeof(t), "%s: replay group %u", liveSwitch ? "live" : "start", g); trace(t); }
        if (g == 13 && !liveSwitch) { RN_STEP("RedNavi: replay: writing the scanout image to VRAM\n"); fillScanout(); RN_STEP("RedNavi: replay: scanout image written\n"); }
        for (uint32_t ri = 0; ri < replayCount; ri++) {
            const RNReplayReg &r = replay[ri];
            if (r.group != g) continue;
            uint32_t off = (base[r.baseIdx] + r.dword) * 4;
            if (off + 4 > regLen) { IOLog("RedNavi: replay: %s outside the BAR\n", r.name); continue; }
            wr(off, valueFor(r));
        }
        if (g == 7) {                                                       // wait for the OTG to report enabled
            uint32_t ctl = (base[2] + 0x1b41) * 4, ms = 0;
            for (; ms < 200; ms++) { if (rd(ctl) & (1u << 16)) break; IOSleep(1); }
            RN_STEP("RedNavi: replay: OTG_CONTROL = 0x%08x after %u ms\n", rd(ctl), ms);
        }
        for (uint32_t ri = 0; ri < replayCount; ri++) {
            const RNReplayReg &r = replay[ri];                            // read back, ignoring status bits
            if (r.group != g) continue;
            uint32_t v = rd((base[r.baseIdx] + r.dword) * 4), want = valueFor(r);
            if (v != want) {
                mismatches++;
                if (mismatches <= 24) IOLog("RedNavi: replay: %s wrote 0x%08x read 0x%08x\n", r.name, want, v);
                if (mm && mismatches <= 16) {
                    char txt[40];
                    snprintf(txt, sizeof(txt), "wrote 0x%08x read 0x%08x", want, v);
                    OSString *str = OSString::withCString(txt);
                    if (str) { mm->setObject(r.name, str); str->release(); }
                }
            }
        }
        IOSleep(40);
    }
    // Second pass: a few registers (line buffer partitions) do not take a write made early in the sequence. Write the
    // ones that read back wrong once more, now that the pipe runs.
    uint32_t fixed = 0;
    for (uint32_t ri = 0; ri < replayCount; ri++) {
        const RNReplayReg &r = replay[ri];
        if (r.group > maxGroup) continue;
        uint32_t want = valueFor(r), off = (base[r.baseIdx] + r.dword) * 4;
        if (off + 4 > regLen || rd(off) == want) continue;
        wr(off, want);
        if (rd(off) == want) { fixed++; IOLog("RedNavi: replay: %s took the second write\n", r.name); }
    }
    if (fixed) mismatches -= fixed < mismatches ? fixed : mismatches;
    // Status after the replay: is the OTG counting, is the stream flowing?
    uint32_t pos0 = rd((base[2] + 0x1b4a) * 4);
    IOSleep(2);
    uint32_t pos1 = rd((base[2] + 0x1b4a) * 4);
    uint32_t otgCtl = rd((base[2] + 0x1b41) * 4), otgStatus = rd((base[2] + 0x1b49) * 4);
    uint32_t vid = rd((base[2] + RN_DIG(0x250c)) * 4), dpg = rd((base[2] + 0x185b) * 4), link = rd((base[2] + RN_DIG(0x2508)) * 4);
    uint32_t beEn = rd((base[2] + RN_DIG(0x24b2)) * 4), fe = rd((base[2] + RN_DIG(0x248b)) * 4);
    IOLog("RedNavi: replay done: %u mismatches; OTG_CONTROL=0x%08x STATUS=0x%08x POS 0x%08x -> 0x%08x; DP_VID_STREAM_CNTL=0x%08x DPG_STATUS=0x%08x DP_LINK_CNTL=0x%08x BE_EN=0x%08x FE=0x%08x\n",
          mismatches, otgCtl, otgStatus, pos0, pos1, vid, dpg, link, beEn, fe);
    const char *n[12] = {"groups", "mismatches", "otg_control", "otg_status", "pos0", "pos1", "vid_stream_cntl", "dpg_status", "dp_link_cntl", "be_en", "fe_cntl", "otg_moving"};
    uint32_t v[12] = {maxGroup, mismatches, otgCtl, otgStatus, pos0, pos1, vid, dpg, link, beEn, fe, pos0 != pos1};
    rnPublish(this, "dcn-replay", n, v, 12);
    if (maxGroup >= 13 && pos0 != pos1) pipeReady = true;
    if (mm) { setProperty("dcn-replay-mismatch", mm); mm->release(); }
}

void RedNaviProbe::dcnDump() {
    uint32_t arg = 0;
    if (!bootArg("rednavi_dcn_dump_unsafe", &arg, sizeof(arg)) || arg != 1) return;
    uint32_t dmu = 0;
    if (!ipBase(kRNHwIdDmu, &dmu, 2)) return;
    uint32_t regLen = static_cast<uint32_t>(regs->getLength());
    OSData *blob = OSData::withCapacity(kRNDcnRegCount * 4);
    if (!blob) return;
    // DCN 3.2.1 (Navi 33) does not define 17 registers of the list: they are not read there (the blob keeps its layout, the value stays 0xDEADBEEF).
    const bool dcn321 = asic && asic->dcn.major == 3 && asic->dcn.minor == 2 && asic->dcn.rev == 1;
    uint32_t nextAbsent = 0;
    for (uint32_t i = 0; i < kRNDcnRegCount; i++) {
        uint32_t off = (dmu + kRNDcnRegs[i]) * 4, v = 0xDEADBEEF;
        bool skip = false;
        if (dcn321 && nextAbsent < kRNDcnRegAbsent321Count && kRNDcnRegAbsent321[nextAbsent] == i) { skip = true; nextAbsent++; }
        if (!skip && off + 4 <= regLen) v = rd(off);
        blob->appendBytes(&v, 4);
    }
    setProperty("dcn-dump", blob);
    blob->release();
    IOLog("RedNavi: DCN dump of %u registers published\n", kRNDcnRegCount);
}

void RedNaviProbe::probeAux() {
    uint32_t arg = 0;
    if (!bootArg("rednavi_edid", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: AUX/EDID read not requested (boot-arg rednavi_edid=1)\n");
        return;
    }
    OSDictionary *out = OSDictionary::withCapacity(20);
    if (!out) return;
    int found = -1;
    uint8_t dpcd[16] = {};
    for (uint32_t eng = 0; eng < 5; eng++) {
        uint8_t buf[16] = {};
        uint32_t st = 0, rep = 0;
        bool ok = auxTransfer(eng, 0x90, 0x000, buf, 16, &st, &rep);
        IOLog("RedNavi: AUX%u DPCD read: %s, SW_STATUS=0x%08x, reply=0x%x, first bytes %02x %02x %02x %02x\n", eng, ok ? "ACK" : "no", st, rep, buf[0], buf[1], buf[2], buf[3]);
        char name[24];
        snprintf(name, sizeof(name), "aux%u_status", eng);
        OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(st), 64);
        if (n) { out->setObject(name, n); n->release(); }
        snprintf(name, sizeof(name), "aux%u_reply", eng);
        n = OSNumber::withNumber(static_cast<uint64_t>(rep), 64);
        if (n) { out->setObject(name, n); n->release(); }
        if (ok && found < 0) { found = static_cast<int>(eng); memcpy(dpcd, buf, 16); }
    }
    OSNumber *fn = OSNumber::withNumber(static_cast<uint64_t>(found < 0 ? 0xFF : found), 64);
    if (fn) { out->setObject("engine", fn); fn->release(); }
    setProperty("aux-probe", out);
    out->release();
    if (found < 0) { IOLog("RedNavi: no AUX engine answered\n"); return; }
    OSData *d = OSData::withBytes(dpcd, 16);
    if (d) { setProperty("dpcd", d); d->release(); }

    static uint8_t edid[512];
    uint32_t got = 0;
    if (readEdidAux(static_cast<uint32_t>(found), edid, sizeof(edid), &got)) {
        IOLog("RedNavi: EDID: %u bytes read from AUX%d\n", got, found);
        OSData *e = OSData::withBytes(edid, got);
        if (e) { setProperty("edid", e); e->release(); }
        publishModes(edid, got);
    } else IOLog("RedNavi: EDID: no valid base block from AUX%d\n", found);
}

// The EDID of a DisplayPort monitor (I2C over AUX), as many blocks as the monitor has and maxLen holds. Two blocks at a time: the
// segment (E-DDC, I2C address 0x30; not sent for the first pair, old monitors do not have it), the offset set to 0 (both I2C
// writes with MOT), then 16-byte chunks. A monitor that stops answering after the base block gives what was read. The second
// pair is unverified: the monitors here have two blocks.
bool RedNaviProbe::readEdidAux(uint32_t eng, uint8_t *out, uint32_t maxLen, uint32_t *outLen) {
    if (maxLen < 128) return false;
    uint32_t st = 0, rep = 0, total = 128, got = 0;
    while (got < total) {
        if (got % 256 == 0) {
            uint8_t segment = static_cast<uint8_t>(got / 256), zero = 0;
            if (segment && !auxTransfer(eng, 0x40, 0x30, &segment, 1, &st, &rep)) break;
            if (!auxTransfer(eng, 0x40, 0x50, &zero, 1, &st, &rep)) break;
        }
        const bool last = got + 16 >= total || (got + 16) % 256 == 0;
        if (!auxTransfer(eng, last ? 0x10 : 0x50, 0x50, out + got, 16, &st, &rep)) break;
        got += 16;
        if (got == 128) {
            total = (out[126] + 1u) * 128u;
            if (total > maxLen) total = maxLen & ~127u;
        }
    }
    if (got < 128 || !edidBaseValid(out)) return false;
    *outLen = got & ~127u;
    return true;
}

// Pick the mode to light: boot-arg rednavi_mode=WxH@R if the monitor lists it, else the preferred mode of the EDID, else the
// 1080p60 the replay table was captured at. Modes the link cannot carry (above HBR2 x4) are skipped.
void RedNaviProbe::selectMode() {
    selMode = *rn_base_mode();
    uint32_t w = 0, h = 0, r = 0;
    char arg[32] = {};
    if (bootArg("rednavi_mode", arg, sizeof(arg))) {
        const char *p = arg;
        auto num = [&](uint32_t *out) { *out = 0; while (*p >= '0' && *p <= '9') *out = *out * 10 + static_cast<uint32_t>(*p++ - '0'); };
        num(&w); if (*p == 'x') { p++; num(&h); } if (*p == '@') { p++; num(&r); }
    }
    const rn_mode *pick = nullptr;
    for (unsigned i = 0; i < edidInfo.mode_count && !pick; i++) {
        const rn_mode &m = edidInfo.modes[i];
        int rate = rn_min_dp_link_rate(&m, 4);
        if (rate < 0 || rate > 0x14) continue;
        if (w) { if (m.hactive == w && m.vactive == h && (!r || m.refresh_hz == r)) pick = &m; }
        else if (m.preferred) pick = &m;
    }
    if (w && !pick) IOLog("RedNavi: mode %ux%u@%u is not usable on this monitor, falling back\n", w, h, r);
    if (!pick) {
        for (unsigned i = 0; i < edidInfo.mode_count && !pick; i++) {            // preferred mode, then the first one the link carries
            int rate = rn_min_dp_link_rate(&edidInfo.modes[i], 4);
            if (rate >= 0 && rate <= 0x14 && (edidInfo.modes[i].preferred || !w)) pick = &edidInfo.modes[i];
        }
    }
    if (pick) {
        selIndex = static_cast<int>(pick - edidInfo.modes);
        applyMode(*pick);
    } else {
        applyMode(*rn_base_mode());
    }
}

// Make m the mode the pipe will be programmed for: link rate, pitch, and the properties describing it.
void RedNaviProbe::applyMode(const rn_mode &m) {
    selMode = m;
    int rate = rn_min_dp_link_rate(&selMode, 4);
    const rn_mode *base = rn_base_mode();
    bool isBase = selMode.pclk_khz == base->pclk_khz && selMode.hactive == base->hactive && selMode.vactive == base->vactive && selMode.htotal == base->htotal;
    selRate = isBase ? 0x06 : static_cast<uint32_t>(rate < 0x06 ? 0x06 : rate);    // the base state was captured at RBR
    selPitch = rn_pitch_pixels(selMode.hactive);
    rn_stage::drop(stage);
    stage.heads[0].front = stage.heads[0].prev = 0;                           // the replay points the plane at surface 0; the second head was stopped before
    gpuDirect = 0;                              // the display pipe copies surfaces until the plug-in has put a frame of this size into the new scanout
    IOLog("RedNavi: mode %ux%u@%u pclk %u kHz, link rate 0x%02x, pitch %u pixels\n", selMode.hactive, selMode.vactive, selMode.refresh_hz, selMode.pclk_khz, selRate, selPitch);
    uint32_t vals[6] = {selMode.hactive, selMode.vactive, selMode.refresh_hz, selMode.pclk_khz, selRate, selPitch};
    const char *names[6] = {"width", "height", "refresh", "pclk_khz", "link_rate", "pitch_pixels"};
    rnPublish(this, "selected-mode", names, vals, 6);
}

// Breadcrumbs for hangs during a live mode change: the last step reached is kept in the NVRAM variable rednavi-trace, which
// survives a power cycle (read it with `nvram rednavi-trace` after the reboot). Only used on the live path.
void RedNaviProbe::trace(const char *what) { traceKey("rednavi-trace", what); }

// The same into another NVRAM variable: rednavi-trace-dmcub (the result of the DMCUB load) and rednavi-trace-modeset (the last mode set,
// who asked for it and the step that failed) are not overwritten by the steps that follow, and start() keeps the previous boot's as *-prev.
void RedNaviProbe::traceKey(const char *key, const char *what) {
    IORegistryEntry *opt = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opt) return;
    OSString *str = OSString::withCString(what);
    if (str) { opt->setProperty(key, str); str->release(); }
    opt->release();
    progressAdd(what);
}


void RedNaviProbe::bootMark(const char *what) {
    if (!bootMarkLock) return;
    IOLockLock(bootMarkLock);
    const size_t at = strlen(bootMarks);
    if (at + strlen(what) + 14 < sizeof(bootMarks)) {
        snprintf(bootMarks + at, sizeof(bootMarks) - at, "%u:%s; ", rnUptimeMs(), what);
        traceKey("rednavi-trace-gpu", bootMarks);
    }
    IOLockUnlock(bootMarkLock);
}

void RedNaviProbe::bootBeat() {
    char t[96];
    snprintf(t, sizeof(t), "%u ms flips %d clients %d resets %u/%u", rnUptimeMs(), static_cast<int>(progressFlips), static_cast<int>(progressClients), queueResets, gfxQueueResets);
    if (IORegistryEntry *opt = IORegistryEntry::fromPath("/options", gIODTPlane)) {      // not traceKey: the beat is not a step for the screen
        if (OSString *str = OSString::withCString(t)) { opt->setProperty("rednavi-trace-beat", str); str->release(); }
        opt->release();
    }
    if (++bootBeats >= 36) return;
    uint64_t deadline;
    clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
    thread_call_enter_delayed(bootBeatCall, deadline);
}

// A step for the screen. The steps before the pipe is taken over are kept and drawn when it is.
void RedNaviProbe::progressAdd(const char *what) {
    if (keepConsole) IOLog("RedNavi: step: %s\n", what);
    if (!progressLock) return;
    IOLockLock(progressLock);
    const uint32_t cap = sizeof(progressLog) / sizeof(progressLog[0]);
    if (progressCount == cap) { memmove(&progressLog[0], &progressLog[1], sizeof(progressLog[0]) * (cap - 1)); progressCount--; }
    progressLog[progressCount].ms = rnUptimeMs();
    strlcpy(progressLog[progressCount].text, what, sizeof(progressLog[0].text));
    progressCount++;
    progressDraw(true);
    IOLockUnlock(progressLock);
}

// Called with progressLock held: the counters, and with `all` the steps. Nothing once macOS shows frames: the surface is the desktop's then.
void RedNaviProbe::progressDraw(bool all) {
    if (!progressMap || !selPitch || progressFlips) return;
    rn_progress_view v = {reinterpret_cast<volatile uint32_t *>(progressMap->getVirtualAddress()), selPitch, selMode.hactive, selMode.vactive,
                          static_cast<uint32_t>(progressMap->getLength() / (static_cast<uint64_t>(selPitch) * 4))};
    char line[kRNProgressCols + 1];
    if (all) {
        const uint32_t fit = rn_progress_steps(&v), count = progressCount < fit ? progressCount : fit;
        for (uint32_t i = 0; i < count; i++) {
            const ProgressLine &l = progressLog[progressCount - count + i];
            snprintf(line, sizeof(line), "%3u.%u  %s", l.ms / 1000, l.ms / 100 % 10, l.text);
            rn_progress_step(&v, i, count, line);
        }
    }
    const uint32_t ms = rnUptimeMs();
    snprintf(line, sizeof(line), "%u.%u  alive %u  clients %d  calls %d", ms / 1000, ms / 100 % 10, progressBeats, static_cast<int>(progressClients), static_cast<int>(progressCalls));
    rn_progress_status(&v, progressBeats, progressAccel, line);
    __asm__ volatile("sfence" ::: "memory");
    (void)v.fb[0];                                     // a read back, so that the text is on the card before the step it names runs
}

void RedNaviProbe::progressBeat() {
    char accel[sizeof(progressAccel)] = "";
    if (IORegistryEntry *opt = IORegistryEntry::fromPath("/options", gIODTPlane)) {
        OSObject *o = opt->copyProperty("rednavi-trace-accel");
        if (OSString *str = OSDynamicCast(OSString, o)) strlcpy(accel, str->getCStringNoCopy(), sizeof(accel));
        else if (OSData *d = OSDynamicCast(OSData, o)) {
            const uint32_t n = d->getLength() < sizeof(accel) - 1 ? d->getLength() : static_cast<uint32_t>(sizeof(accel)) - 1;
            memcpy(accel, d->getBytesNoCopy(), n);
            accel[n] = 0;
        }
        OSSafeReleaseNULL(o);
        opt->release();
    }
    IOLockLock(progressLock);
    progressBeats++;
    strlcpy(progressAccel, accel, sizeof(progressAccel));
    progressDraw(false);
    IOLockUnlock(progressLock);
    if (progressStop || progressFlips || progressBeats > 1200) return;           // the desktop is up, or ten minutes have passed: the text is left alone
    uint64_t deadline;
    clock_interval_to_deadline(500, NSEC_PER_MSEC, &deadline);
    thread_call_enter_delayed(progressCall, deadline);
}

// Once the pipe scans surface 0 (hdmiInherit).
void RedNaviProbe::progressStart() {
    if (!progressLock || progressMap || !hdmiPipe) return;
    IODeviceMemory *bar0 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
    const uint64_t want = (static_cast<uint64_t>(selPitch) * 4 * selMode.vactive + 4095) & ~4095ull;
    if (!bar0 || kRNScanoutVramOff + want > bar0->getLength()) return;
    progressMd = IODeviceMemory::withSubRange(bar0, kRNScanoutVramOff, want);
    IOMemoryMap *map = progressMd ? progressMd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    progressCall = map ? thread_call_allocate([](thread_call_param_t self, thread_call_param_t) { static_cast<RedNaviProbe *>(self)->progressBeat(); }, this) : nullptr;
    if (!progressCall) { if (map) map->release(); return; }
    IOLockLock(progressLock);
    progressMap = map;
    progressDraw(true);
    IOLockUnlock(progressLock);
    thread_call_enter(progressCall);
}

// Stop the DP video stream and the OTG so the link can be retrained and the timing reprogrammed (optc1_disable_crtc).
void RedNaviProbe::quiescePipe() {
    uint32_t b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return;
    uint32_t vidReg = (b2 + RN_DIG(0x250c)) * 4, otgReg = (b2 + 0x1b41) * 4;
    if (rd(vidReg) & 1) {
        wr(vidReg, rd(vidReg) & ~1u);
        settle("quiesce: video off", vidReg, 1u << 16, 0, 200);
    }
    if (rd(otgReg) & 1) {
        wr(otgReg, rd(otgReg) & ~1u);
        settle("quiesce: OTG off", otgReg, 1u << 16, 0, 400);
    }
    wr((b2 + RN_DIG(0x248b)) * 4, 0);                   // DIG4_DIG_FE_CNTL: the VBIOS state the replay starts from has the front end off
    IOSleep(5);
}

// Reprogram the pipe for m on the running link and report whether the DP video stream came up (VID_STREAM_STATUS).
bool RedNaviProbe::programLive(const rn_mode &m) {
    char t[64];
    snprintf(t, sizeof(t), "live %ux%u@%u: start", m.hactive, m.vactive, m.refresh_hz);
    trace(t);
    applyMode(m);
    liveSwitch = true;
    quiescePipe();
    trace("live: pipe quiesced");
    dpTrain();
    trace("live: link trained");
    dcnReplay();
    trace("live: replay done");
    liveSwitch = false;
    uint32_t b2 = 0;
    if (!ipBase(kRNHwIdDmu, &b2, 2)) return false;
    for (int i = 0; i < 100; i++) {
        if (rd((b2 + RN_DIG(0x250c)) * 4) & (1u << 16)) return true;
        IOSleep(2);
    }
    return false;
}

// A memory clock change has to fit in the vertical blank. In the Linux captures MIN_TTU_VBLANK is above the UCLK P-state watermark at 1280x720@60 and 1920x1080@60 and below it
// at 1920x1080@144, and with the clock free the screen flickered at 144 Hz and not at 60 Hz (seen on the monitor). The display mode math that would decide it for other modes is
// not here, so only modes of up to 60 Hz and up to the 1080p60 pixel clock let the clock change.
static bool rnUclkMayChange(const rn_mode &m) {
    return m.pclk_khz <= 150000 && static_cast<uint64_t>(m.pclk_khz) * 1000 <= 61ull * m.htotal * m.vtotal;
}

bool RedNaviProbe::uclkMustLock(const rn_mode &m) const {
    return hdmiPipe || dcn321Pipe1Active || !rnUclkMayChange(m);
}

int RedNaviProbe::uclkReassertLocked(const char *why) {
    if (!uclkLocked || uclkTopMhz < 96u) return 0;
    uint32_t result = 0, resp = 0;
    const int rc = rn_smu13_send(&gpu, PPSMC_MSG_SetSoftMinByFreq, (2u << 16) | uclkTopMhz, &result, &resp, 100000);
    uclkReasserts++;
    if (uclkReasserts <= 8u || (uclkReasserts % 60u) == 0u) {
        IOLog("RedNavi: SMU uclk floor re-assert %u MHz (%s, #%u): rc %d, response 0x%x\n",
              uclkTopMhz, why ? why : "?", uclkReasserts, rc, resp);
    }
    return rc;
}

void RedNaviProbe::uclkApply(bool lock) {
    if (!uclkAuto || !smuLock || lock == uclkLocked) return;
    IOLockLock(smuLock);
    uint32_t result = 0, resp = 0;
    const uint32_t mhz = lock ? uclkTopMhz : uclkLowMhz;
    const int rc = rn_smu13_send(&gpu, PPSMC_MSG_SetSoftMinByFreq, (2u << 16) | mhz, &result, &resp, 1000000);
    if (rc == 0) uclkLocked = lock;
    IOLockUnlock(smuLock);
    IOLog("RedNavi: SMU uclk soft min %u MHz: rc %d, response 0x%x\n", mhz, rc, resp);
    setProperty("uclk-locked", uclkLocked ? 1ull : 0ull, 32);
}

// Whether the link the pipe is on carries the mode: on a DisplayPort connector the link keeps the rate and the lanes it was
// trained at, on HDMI the limit is TMDS. Pixel clocks above 325 MHz have not been run on hardware.
bool RedNaviProbe::linkCarries(const rn_mode &m) const {
    return dpActive ? rn_hdmi::timingSupported(m) && rn_dp_link_carries(&m, selRate, dpLanes) : rn_hdmi::modeSupported(m);
}

// The mode for a link that has just changed: the one in use, or when the new link is too slow for it the fastest one of the same
// size, so that the surface WindowServer draws into stays as it is. With none, the one in use again (no picture).
rn_mode RedNaviProbe::modeForLink() {
    if (linkCarries(selMode)) return selMode;
    int best = -1;
    for (unsigned i = 0; i < edidInfo.mode_count; i++) {
        const rn_mode &m = edidInfo.modes[i];
        if (m.hactive != selMode.hactive || m.vactive != selMode.vactive || !linkCarries(m)) continue;
        if (best < 0 || m.refresh_hz > edidInfo.modes[best].refresh_hz) best = static_cast<int>(i);
    }
    if (best < 0) return selMode;
    selIndex = best;
    const rn_mode m = edidInfo.modes[best];
    setProperty("fb-refresh", m.refresh_hz, 32);
    { OSData *t = OSData::withBytes(&m, sizeof(m)); if (t) { setProperty("fb-timing", t); t->release(); } }
    setProperty("fb-current-mode", static_cast<uint64_t>(selIndex), 32);
    return m;
}

// Live mode change for RedNaviFB (platform function "rednavi-set-mode", argument: index into the EDID mode list).
IOReturn RedNaviProbe::setModeLive(uint32_t index) {
    if (rn_dcn_is_321(asic) && dcn321ModesetReady) return dcn321SetModeLive(index);
    if (inheritPipe) return kIOReturnUnsupported;      // the GOP's timing is the only one: the pipe is not programmed
    if (!pipeReady || !modeLock) return kIOReturnNotReady;
    if (index >= rn_dual::first_tag) {                       // from the list of an HDMI monitor, see hdmiFirstMonitor()
        const uint32_t hz = index - rn_dual::first_tag;
        if (dpActive && !dpFirst) return hz == selMode.refresh_hz ? kIOReturnSuccess : kIOReturnUnsupportedMode;
        return dpFirstRateLive(hz);
    }
    if (index >= edidInfo.mode_count) return kIOReturnBadArgument;
    if (hdmiFirst()) return dpFirstRateLive(edidInfo.modes[index].refresh_hz);      // from the list before this monitor's: its own timing of that rate, or refused
    if (hdmiPipe && static_cast<int>(index) == selIndex) {
        if (dpFirst) { IOLockLock(modeLock); rateHold.hz = 0; IOLockUnlock(modeLock); }      // back to what runs: a rate held back is off the table
        return kIOReturnSuccess;
    }
    if (dpFirst) {                                           // DP-1's list, also while HDMI has its pipe: that monitor runs 60 Hz only
        const uint32_t hz = edidInfo.modes[index].refresh_hz;
        if (!dpActive && hz != 60) return kIOReturnUnsupportedMode;
        if (dpActive) for (uint32_t menu : rn_dual::menu_hz) if (static_cast<int>(index) == dpModeIndex(menu)) return dpFirstRateLive(hz);
    }
    if (!dpActive && hdmiRelink) return kIOReturnNotReady;     // between two connectors: nothing drives the pipe
    const rn_mode m = edidInfo.modes[index];
    int rate = rn_min_dp_link_rate(&m, 4);
    if (dpActive) {                                          // the link is trained again at the rate the mode needs
        rn_dp::Try ways[3];
        if (!hdmiModeset || !dpTries(m, ways)) return kIOReturnUnsupportedMode;
    } else if (hdmiPipe ? !hdmiModeset || !linkCarries(m) : rate < 0 || rate > 0x14) return kIOReturnUnsupportedMode;
    IOLockLock(modeLock);
    IOReturn rc = kIOReturnSuccess;
    if (stage.heads[1].on || headStarting) {                 // programming HDMI takes the second desktop down, and its pictures lie where a larger one of HDMI would go
        IOLog("RedNavi: live mode change to %ux%u@%u refused: the second desktop is on\n", m.hactive, m.vactive, m.refresh_hz);
        IOLockUnlock(modeLock);
        return kIOReturnUnsupportedMode;
    }
    if (dpActive && static_cast<int>(index) != selIndex && !dispclkFloor(m)) {
        IOLog("RedNavi: live mode change to %ux%u@%u refused: no display clock\n", m.hactive, m.vactive, m.refresh_hz);
        IOLockUnlock(modeLock);
        return kIOReturnUnsupportedMode;
    }
    if (static_cast<int>(index) != selIndex) {
        const int prevIndex = selIndex;
        const rn_mode prevMode = selMode;
        IOLog("RedNavi: live mode change to %ux%u@%u\n", m.hactive, m.vactive, m.refresh_hz);
        selIndex = static_cast<int>(index);
        uclkApply(true);                                                // at the top before the timing changes
        const auto program = [&](const rn_mode &x) {
            if (!hdmiPipe) return programLive(x);
            // A stream FIFO error after a mode set has been cleared by setting the mode once more.
            hdmiCaller = "ws";
            if (!dpActive) return hdmiProgram(x) || hdmiProgram(x);
            return dpProgram(x);
        };
        bool ok = program(m);
        if (!ok) {                                                      // the stream did not come up: go back to the working mode
            IOLog("RedNavi: live mode change failed, restoring %ux%u@%u\n", prevMode.hactive, prevMode.vactive, prevMode.refresh_hz);
            selIndex = prevIndex;
            program(prevMode);
            rc = kIOReturnIOError;
        }
        setProperty("fb-width", selMode.hactive, 32);
        setProperty("fb-height", selMode.vactive, 32);
        setProperty("fb-pitch", selPitch * 4, 32);
        setProperty("fb-refresh", selMode.refresh_hz, 32);
        { OSData *t = OSData::withBytes(&selMode, sizeof(selMode)); if (t) { setProperty("fb-timing", t); t->release(); } }
        setProperty("fb-current-mode", static_cast<uint64_t>(selIndex < 0 ? 0 : selIndex), 32);
        if (cursor[0].have) cursorProgram(0, true);                                // the pipe was reprogrammed: the cursor plane again, with the new clock ratio
        uclkApply(uclkMustLock(selMode));
    }
    IOLockUnlock(modeLock);
    return rc;
}

// Registers of the cursor plane (base index 2):
//   Pipe 0: HUBP0 CURSOR0_0_* 0x678..0x67f, HUBPREQ0_CURSOR_SETTINGS 0x65b; DPP0 CNVC_CUR0_CURSOR0_CONTROL 0xcf1, FP_SCALE_BIAS 0xcf4.
//   Pipe 1: HUBP1 (+0x0dc: 0x754..0x75b, 0x737); DPP1 (+0x16b: 0xe5c, 0xe5f).
// attributes: also the image address, size, format and pitch (after a new image or a mode change); otherwise only the position and the enable bits.
// Whether the pipe of a head runs. Off, or between two rates, its registers are not touched: the second pipe's blocks have no power then.
bool RedNaviProbe::cursorActive(uint32_t head) const {
    if (!head) return pipeReady || fbReady;
    return head == 1u && (inheritPipe ? dcn321Pipe1Active : pipeReady && stage.heads[1].on && !headDark(1));
}

static constexpr uint32_t kRNHubpStep = 0xdc;        // dwords from a register of HUBP0/HUBPREQ0 to the same one of HUBP1
static constexpr uint32_t kRNDppStep = 0x16b;        // and from DPP0 to DPP1

void RedNaviProbe::cursorProgram(uint32_t head, bool attributes) {
    if (head >= 2u) return;
    CursorPlane &c = cursor[head];
    uint32_t b2 = 0;
    if (!c.map || !cursorActive(head) || !ipBase(kRNHwIdDmu, &b2, 2)) return;
    const uint32_t hubpOff = head * kRNHubpStep, dppOff = head * kRNDppStep;
    const rn_mode &mode = !head ? selMode : inheritPipe ? dcn321Pipe1Mode : head2Mode;
    const uint32_t ctlOff = (b2 + 0x678u + hubpOff) * 4u, cnvcOff = (b2 + 0xcf1u + dppOff) * 4u;
    if (attributes) {
        const uint64_t mc = kRNVramMcBase + cursorOff(head);
        wr((b2 + 0x67au + hubpOff) * 4u, static_cast<uint32_t>(mc >> 32));
        wr((b2 + 0x679u + hubpOff) * 4u, static_cast<uint32_t>(mc));
        wr((b2 + 0x67bu + hubpOff) * 4u, (64u << 16) | 64u);                                     // CURSOR_SIZE: width 31:16, height 15:0 (padded to 64x64)
        uint32_t ctl = rd(ctlOff) & ~(0x00000700u | 0x00030000u | 0x1F000000u);
        ctl |= (2u << 8)                                                                          // CURSOR_MODE: color, pre-multiplied alpha
             | (0u << 16)                                                                         // CURSOR_PITCH: 64 pixels
             | (3u << 24);                                                                        // CURSOR_LINES_PER_CHUNK: 8 (33 to 64 pixels wide)
        wr(ctlOff, ctl);
        wr((b2 + 0x65bu + hubpOff) * 4u, 0x00000300u);                                            // HUBPREQ*_CURSOR_SETTINGS: DST_Y_OFFSET 0, CHUNK_HDL_ADJUST 3
        const uint32_t biasOff = (b2 + 0xcf4u + dppOff) * 4u;
        if (rd(biasOff) == 0u) wr(biasOff, 0x00003c00u);                                          // CNVC_CUR*_CURSOR0_FP_SCALE_BIAS = FP16 1.0 (Pipe 1 resets to 0)
        uint32_t cn = rd(cnvcOff) & ~(0x00000070u | 0x00000002u | 0x00000008u);                   // CUR0_MODE, CUR0_EXPANSION_MODE 0, CUR0_ROM_EN 0
        wr(cnvcOff, cn | (2u << 4));
        c.attrsDone = true;
    }
    // As amdgpu_dm and hubp1_cursor_set_position do: the position is not negative, a cursor partly off the left or top edge moves its hot spot instead.
    const int32_t w = static_cast<int32_t>(c.w), h = static_cast<int32_t>(c.h);
    bool en = c.visible && c.have;
    if (c.x >= static_cast<int32_t>(mode.hactive) || c.x + w <= 0 || c.y >= static_cast<int32_t>(mode.vactive) || c.y + h <= 0) en = false;
    const uint32_t posX = c.x < 0 ? 0u : static_cast<uint32_t>(c.x), posY = c.y < 0 ? 0u : static_cast<uint32_t>(c.y);
    const uint32_t hotX = c.x < 0 ? static_cast<uint32_t>(-c.x) : 0u, hotY = c.y < 0 ? static_cast<uint32_t>(-c.y) : 0u;
    // CURSOR_DST_X_OFFSET: visible x scaled from pixel clocks to 50 MHz DCHUB refclk.
    const uint32_t dstX = mode.pclk_khz ? static_cast<uint32_t>(static_cast<uint64_t>(posX) * 50000u / mode.pclk_khz) : 0u;
    if (en) {
        wr((b2 + 0x67cu + hubpOff) * 4u, (posX << 16) | posY);
        wr((b2 + 0x67du + hubpOff) * 4u, (hotX << 16) | hotY);
        wr((b2 + 0x67fu + hubpOff) * 4u, dstX);
    }
    wr(ctlOff, (rd(ctlOff) & ~1u) | (en ? 1u : 0u));
    wr(cnvcOff, (rd(cnvcOff) & ~1u) | (en ? 1u : 0u));
}

void RedNaviProbe::cursorSnapshot(uint32_t head, uint32_t vals[13]) {
    uint32_t b2 = 0;
    memset(vals, 0, 13 * sizeof(uint32_t));
    if (head >= 2u || !ipBase(kRNHwIdDmu, &b2, 2)) return;
    const CursorPlane &c = cursor[head];
    const uint32_t hubpOff = head * kRNHubpStep;
    const uint32_t dppOff = head * kRNDppStep;
    vals[0] = c.images; vals[1] = c.moves; vals[2] = static_cast<uint32_t>(c.x); vals[3] = static_cast<uint32_t>(c.y);
    vals[4] = c.visible; vals[5] = c.w; vals[6] = c.h;
    if (!cursorActive(head)) return;
    vals[7] = rd((b2 + 0x678u + hubpOff) * 4u); vals[8] = rd((b2 + 0x679u + hubpOff) * 4u);
    vals[9] = rd((b2 + 0x67au + hubpOff) * 4u); vals[10] = rd((b2 + 0x67cu + hubpOff) * 4u);
    vals[11] = rd((b2 + 0xcf1u + dppOff) * 4u); vals[12] = rd((b2 + 0x65bu + hubpOff) * 4u);
}

void RedNaviProbe::cursorPublish(uint32_t head, const uint32_t vals[13]) {
    static const char *const names[13] = {"images", "moves", "x", "y", "visible", "width", "height", "hubp_cursor_control", "hubp_cursor_addr", "hubp_cursor_addr_hi", "hubp_cursor_pos", "dpp_cursor_control", "settings"};
    rnPublish(this, head == 1u ? "cursor-diag-pipe1" : "cursor-diag", names, vals, 13);
}

// A new cursor image: argb holds w x h pixels with a pitch of 64 (RedNaviFB converts into that layout), copied into the cursor surface, then the plane is told about it.
IOReturn RedNaviProbe::cursorImage(uint32_t head, const uint32_t *argb, uint32_t w, uint32_t h) {
    if (head >= 2u || !cursor[head].map || !modeLock) return kIOReturnNotReady;
    if (!argb || w == 0 || h == 0 || w > 64 || h > 64) return kIOReturnBadArgument;
    uint32_t snap[13]; bool pub = false;
    IOLockLock(modeLock);
    CursorPlane &c = cursor[head];
    volatile uint32_t *dst = reinterpret_cast<volatile uint32_t *>(c.map->getVirtualAddress());
    const bool wasOn = c.visible && c.have;
    if (wasOn) { c.visible = false; cursorProgram(head, false); c.visible = true; }               // hide while the image changes
    for (uint32_t i = 0; i < 64 * 64; i++) dst[i] = argb[i];
    __asm__ volatile("sfence" ::: "memory");
    c.w = w; c.h = h; c.have = true;
    c.images++;
    cursorProgram(head, true);
    if (c.images <= 4 || (c.images & 63) == 0) { cursorSnapshot(head, snap); pub = true; }
    IOLockUnlock(modeLock);
    if (pub) cursorPublish(head, snap);
    return kIOReturnSuccess;
}

IOReturn RedNaviProbe::cursorState(uint32_t head, int32_t x, int32_t y, bool visible) {
    if (head >= 2u || !cursor[head].map || !modeLock) return kIOReturnNotReady;
    uint32_t snap[13]; bool pub = false;
    IOLockLock(modeLock);
    CursorPlane &c = cursor[head];
    c.x = x; c.y = y; c.visible = visible;
    c.moves++;
    cursorProgram(head, !c.attrsDone && c.have);
    if (c.moves == 1 || (c.moves & 1023) == 0) { cursorSnapshot(head, snap); pub = true; }
    IOLockUnlock(modeLock);
    if (pub) cursorPublish(head, snap);
    return kIOReturnSuccess;
}

struct StageLock { IOLock *l; explicit StageLock(IOLock *lock) : l(lock) { IOLockLock(l); } ~StageLock() { IOLockUnlock(l); } };

// A display surface for the next frame of IOSurface `id` (rn_stage::lease). The surface the engine reads now is never given. With non-waiting flips that is not always the previous one: two
// flips inside one frame leave the engine on the surface before both, and a lease of it had the next frame written while it was on the screen (flicker and black bands, 2026-11-22).
IOReturn RedNaviProbe::leaseStaged(uint32_t id, uint32_t head, uint32_t *surface) {
    if (!modeLock || !fbReady || liveSwitch || !id) return kIOReturnNotReady;
    if (scanoutPool() < (head + 1) * rn_stage::one_head || stagedQuarantine) return kIOReturnUnsupported;
    StageLock guard(modeLock);
    const int scanned[] = {scannedSurface(), stage.heads[1].on ? scannedSurface(1) : -1};
    const int best = rn_stage::lease(stage, id, head, scanned, [&](uint32_t other) { return isKnownSurfHead(other, head); });
    if (best < 0) return kIOReturnNoResources;
    *surface = static_cast<uint32_t>(best);
    return kIOReturnSuccess;
}

IOReturn RedNaviProbe::commitStaged(uint32_t surface, uint32_t id) {
    if (progressLock) OSIncrementAtomic(&progressFlips);
    if (!modeLock || surface >= rn_stage::surface_max) return kIOReturnBadArgument;
    StageLock guard(modeLock);
    const rn_stage::Result r = rn_stage::commit(stage, surface, id, [&](uint32_t head, uint32_t to) { return present(to, false, head) >= 0; });
    return r == rn_stage::done ? kIOReturnSuccess : r == rn_stage::not_staged ? kIOReturnNotFound : kIOReturnIOError;
}

void RedNaviProbe::publishStagedStats() {
    static const char *const names[] = {"tx-flipped", "tx-pending", "tx-nothing", "commit-pending-flip", "commit-rest-flip", "tx-wait-timeout"};
    uint32_t v[6];
    IOLockLock(modeLock);
    memcpy(v, stage.stats, sizeof(v));
    IOLockUnlock(modeLock);
    rnPublish(this, "staged-stats", names, v, 6);
}

bool RedNaviProbe::flipLatched(uint32_t surface, uint32_t head) {
    uint32_t b2 = 0;
    if (!fbReady || liveSwitch || headDark(head) || surface >= scanoutPool() || !ipBase(kRNHwIdDmu, &b2, 2)) return true;
    b2 += head * kRNHubpStep;
    const uint64_t mc = kRNVramMcBase + scanoutOff(surface);
    return !(rd((b2 + 0x61b) * 4) & (1u << 8)) && rd((b2 + 0x624) * 4) == static_cast<uint32_t>(mc) && (rd((b2 + 0x625) * 4) & 0xffffu) == static_cast<uint32_t>((mc >> 32) & 0xffffu);
}

// WindowServer shows IOSurface `id` (the accelerator's display transaction): flip to its committed frame. Nothing committed: the frame on the display is already it.
// Before the flip, the transaction waits for the previous flip to latch, for at most one refresh period and a quarter: that holds WindowServer to the refresh rate. Without
// it the transaction was complete at once, WindowServer composed about 160 frames a second for a 60 Hz panel while dragging a window, and the desktop lagged badly. Waiting
// after the flip instead (for its own latch) gave 30 transactions a second: WindowServer could not compose the next frame while the flip waited for the blank, and missed
// every other one (2026-11-22). The shape is the reference driver's (NullMoth nvrm-accel.cpp, via the INTERMEDIARY session): a new transaction waits for the previous flip,
// bounded to 1.25 refresh periods, re-checked in short sleeps. Unverified that the bound is right for modes other than 60 Hz.
void RedNaviProbe::recordSurfHead(uint32_t id, uint32_t head) {
    if (!id || head >= 4u || !modeLock) return;
    // Fast path: most frames hit an already-recorded ring IOSurfaceID without taking modeLock.
    for (uint32_t i = 0; i < kSurfHeadCap; i++) {
        if (__atomic_load_n(&surfHeadIds[i], __ATOMIC_ACQUIRE) == id &&
            __atomic_load_n(&surfHeadVals[i], __ATOMIC_RELAXED) == static_cast<uint8_t>(head))
            return;
    }
    IOLockLock(modeLock);
    for (uint32_t i = 0; i < kSurfHeadCap; i++) {
        if (surfHeadIds[i] == id) {
            __atomic_store_n(&surfHeadVals[i], static_cast<uint8_t>(head), __ATOMIC_RELEASE);
            IOLockUnlock(modeLock);
            return;
        }
    }
    const uint32_t slot = surfHeadNext++ % kSurfHeadCap;
    __atomic_store_n(&surfHeadVals[slot], static_cast<uint8_t>(head), __ATOMIC_RELAXED);
    __atomic_store_n(&surfHeadIds[slot], id, __ATOMIC_RELEASE);
    IOLockUnlock(modeLock);
}

bool RedNaviProbe::lookupSurfHead(uint32_t id, uint32_t *headOut) {
    if (!id || !headOut || !modeLock) return false;
    IOLockLock(modeLock);
    bool found = false;
    for (uint32_t i = 0; i < kSurfHeadCap; i++) {
        if (surfHeadIds[i] == id) {
            *headOut = surfHeadVals[i];
            found = true;
            break;
        }
    }
    IOLockUnlock(modeLock);
    return found;
}

bool RedNaviProbe::isKnownSurfHead(uint32_t id, uint32_t head) const {
    if (!id || head >= 4u) return false;
    for (uint32_t i = 0; i < kSurfHeadCap; i++) {
        if (__atomic_load_n(&surfHeadIds[i], __ATOMIC_ACQUIRE) == id &&
            __atomic_load_n(&surfHeadVals[i], __ATOMIC_RELAXED) == static_cast<uint8_t>(head))
            return true;
    }
    return false;
}

IOReturn RedNaviProbe::presentStaged(uint32_t id, uint32_t head) {
    if (!modeLock || !fbReady || liveSwitch || !id || head >= rn_stage::head_max || !stage.heads[head].on) return kIOReturnNotReady;
    recordSurfHead(id, head);
    if (inheritPipe && !dcn321FlipEnabled) return kIOReturnSuccess;
    rn_stage::Head &h = stage.heads[head];
    {
        StageLock guard(modeLock);
        if (stagedQuarantine) return kIOReturnSuccess;
    }
    const uint32_t own = head ? head2Mode.refresh_hz : selMode.refresh_hz, hz = own ? own : 60;
    const uint64_t budgetNs = (1250000000ull + hz - 1) / hz;   // 1.25 refresh periods (~8.68 ms at 144 Hz, ~20.8 ms at 60 Hz)
    const uint64_t startNs = rn_now_ns();
    const uint64_t deadline = startNs + budgetNs;
    bool timedOut = true;
    for (;;) {
        IOLockLock(modeLock);
        const uint32_t prev = h.front;
        IOLockUnlock(modeLock);
        if (flipLatched(prev, head)) { timedOut = false; break; }
        const uint64_t now = rn_now_ns();
        if (now >= deadline) break;
        const uint64_t rem = deadline - now;
        // Two-stage wait: fine 150 us polls for the first 1.5 ms and final 2 ms so XNU IOSleep(1) timer
        // jitter (~1-2.5 ms) never overshoots a 6.94 ms 144 Hz VBlank; yield with IOSleep(1) in between.
        if (now - startNs >= 1500000ull && rem > 2000000ull) IOSleep(1);
        else IODelay(rem > 150000ull ? 150u : static_cast<uint32_t>(rem / 1000u + 1u));
    }
    // Stall detection (suggested by the author of a Navi 33 driver, who uses it): an expiry now and then is harmless, the next flip supersedes the pending one. Eight in a row
    // mean the display may not be taking flips at all, while every transaction reports success: one long wait, and if the flip still has not latched, staged frames are turned
    // off (the plug-in then copies into surface 0, which is shown again). Unverified on hardware: no expiry has happened yet.
    if (timedOut && ++h.expiries >= 30) {
        h.expiries = 0;
        bool latched = false;
        for (int i = 0; i < 100 && !latched; i++) { IOLockLock(modeLock); const uint32_t prev = h.front; IOLockUnlock(modeLock); latched = flipLatched(prev, head); if (!latched) IOSleep(1); }
        if (!latched) {
            StageLock guard(modeLock);
            if (stage.heads[1].on) dualStop();       // without staged frames there is one picture, and it is the first head's
            if (head) return kIOReturnSuccess;
            stagedQuarantine = true;
            rn_stage::drop(stage);
            present(0, false);
            IOLog("RedNavi: staged frames: the display did not take a flip in 100 ms after 8 expired waits; staged frames off, surface 0 shown\n");
            setProperty("staged-quarantine", true);
            return kIOReturnSuccess;
        }
    } else if (!timedOut) h.expiries = 0;
    uint32_t total = 0;
    {
        StageLock guard(modeLock);
        if (stagedQuarantine) return kIOReturnSuccess;
        if (!h.on) return kIOReturnNotReady;         // stopped during the wait
        if (timedOut) stage.stats[rn_stage::tx_timeout]++;
        total = stage.stats[rn_stage::tx_flipped] + stage.stats[rn_stage::tx_pending] + stage.stats[rn_stage::tx_nothing] + 1;
        if (rn_stage::show(stage, head, id, [&](uint32_t to, uint32_t surface) { return present(surface, false, to) >= 0; }) != rn_stage::done) return kIOReturnIOError;
    }
    if ((total & 511) == 0) publishStagedStats();
    return kIOReturnSuccess;
}

// Pipe 1 (HUBP1, +0x0dc from HUBP0) triple-buffered hardware VSync flip: completely independent of Pipe 0.
int RedNaviProbe::presentPipe1(uint32_t slot, bool wait) {
    uint32_t b2 = 0;
    if (!dcn321Pipe1Active || !dcn321Pipe1FlipEnabled || slot >= 3u || !ipBase(kRNHwIdDmu, &b2, 2)) return -EINVAL;
    constexpr uint32_t kHubpOff = 0x0dcu;
    const uint64_t mc = kRNVramMcBase + pipe1SurfaceOff(slot);
    const uint32_t flipCtl = (b2 + 0x61bu + kHubpOff) * 4u;
    const uint32_t addr = (b2 + 0x60au + kHubpOff) * 4u, addrHi = (b2 + 0x60bu + kHubpOff) * 4u;
    const uint32_t earliest = (b2 + 0x624u + kHubpOff) * 4u, earliestHi = (b2 + 0x625u + kHubpOff) * 4u;
    wr(flipCtl, rd(flipCtl) & ~(1u << 1));
    wr(addrHi, static_cast<uint32_t>(mc >> 32));
    wr(addr, static_cast<uint32_t>(mc));
    if (slot != p1FrontSurface) p1PrevFront = p1FrontSurface;
    p1FrontSurface = slot;
    const uint32_t fc = ++pipe1FlipCount;
    if (fc == 1u || !(fc & 63u)) setProperty("pipe1-flip-count", fc, 32);
    if (!wait) return 0;
    for (int i = 0; i < 5000; i++) {
        if (!(rd(flipCtl) & (1u << 8)) && rd(earliest) == static_cast<uint32_t>(mc) && (rd(earliestHi) & 0xffffu) == static_cast<uint32_t>((mc >> 32) & 0xffffu)) return 0;
        IODelay(10);
    }
    return 1;
}

int RedNaviProbe::scannedSurfacePipe1() {
    uint32_t b2 = 0;
    if (!dcn321Pipe1Active || !dcn321Pipe1FlipEnabled || !ipBase(kRNHwIdDmu, &b2, 2)) return -1;
    constexpr uint32_t kHubpOff = 0x0dcu;
    const uint64_t inUse = (static_cast<uint64_t>(rd((b2 + 0x625u + kHubpOff) * 4u) & 0xffffu) << 32) | rd((b2 + 0x624u + kHubpOff) * 4u);
    for (uint32_t i = 0; i < 3u; i++) if (inUse == kRNVramMcBase + pipe1SurfaceOff(i)) return static_cast<int>(i);
    return -1;
}

bool RedNaviProbe::flipLatchedPipe1(uint32_t slot) {
    uint32_t b2 = 0;
    if (!dcn321Pipe1Active || !dcn321Pipe1FlipEnabled || slot >= 3u || !ipBase(kRNHwIdDmu, &b2, 2)) return true;
    constexpr uint32_t kHubpOff = 0x0dcu;
    const uint64_t mc = kRNVramMcBase + pipe1SurfaceOff(slot);
    return !(rd((b2 + 0x61bu + kHubpOff) * 4u) & (1u << 8)) &&
           rd((b2 + 0x624u + kHubpOff) * 4u) == static_cast<uint32_t>(mc) &&
           (rd((b2 + 0x625u + kHubpOff) * 4u) & 0xffffu) == static_cast<uint32_t>((mc >> 32) & 0xffffu);
}

void RedNaviProbe::publishPipe1StagedStats() {
    static const char *const names[] = {"tx-flipped", "tx-pending", "tx-nothing", "commit-pending-flip", "commit-rest-flip", "tx-wait-timeout"};
    uint32_t v[6];
    IOLockLock(modeLock);
    memcpy(v, p1StagedStats, sizeof(v));
    IOLockUnlock(modeLock);
    rnPublish(this, "pipe1-staged-stats", names, v, 6);
}

IOReturn RedNaviProbe::leaseStagedPipe1(uint32_t id, uint32_t *slotOut) {
    if (!modeLock || !dcn321Pipe1Active || !id) return kIOReturnNotReady;
    if (!dcn321Pipe1FlipEnabled || p1StagedQuarantine) return kIOReturnUnsupported;
    StageLock guard(modeLock);
    const int scanned = scannedSurfacePipe1();
    int best = -1;
    for (uint32_t i = 0; i < 3u; i++) {
        if (i == p1FrontSurface || static_cast<int>(i) == scanned || (scanned < 0 && i == p1PrevFront)) continue;
        if (p1Staged[i].id == id) { best = static_cast<int>(i); break; }
        if (best < 0) { best = static_cast<int>(i); continue; }
        if (p1Staged[i].id == 0 && p1Staged[best].id != 0) { best = static_cast<int>(i); continue; }
        if (p1Staged[i].id != 0 && p1Staged[best].id != 0) {
            const bool ki = isKnownSurfHead(p1Staged[i].id, 1u), kb = isKnownSurfHead(p1Staged[best].id, 1u);
            if ((!ki && kb) || (ki == kb && p1Staged[i].stamp < p1Staged[best].stamp)) best = static_cast<int>(i);
        }
    }
    if (best < 0) return kIOReturnNoResources;
    for (uint32_t i = 0; i < 3u; i++) if (i != static_cast<uint32_t>(best) && p1Staged[i].id == id) p1Staged[i] = {};
    p1Staged[best] = {id, 0, ++p1StagedClock};
    *slotOut = static_cast<uint32_t>(best);
    return kIOReturnSuccess;
}

IOReturn RedNaviProbe::commitStagedPipe1(uint32_t slot, uint32_t id) {
    if (!modeLock || slot >= 3u) return kIOReturnBadArgument;
    StageLock guard(modeLock);
    if (p1Staged[slot].id != id) return kIOReturnNotFound;
    p1Staged[slot].committed = 1;
    p1Staged[slot].stamp = ++p1StagedClock;
    const bool pending = p1ShowPending == id, rest = !pending && p1FrontId == id;
    if (pending || rest) {
        p1ShowPending = 0;
        if (slot != p1FrontSurface && presentPipe1(slot, false) < 0) return kIOReturnIOError;
        p1Staged[slot] = {};
        p1FrontId = id;
        p1StagedStats[pending ? 3 : 4]++;
    }
    return kIOReturnSuccess;
}

IOReturn RedNaviProbe::presentStagedPipe1(uint32_t id) {
    if (!modeLock || !dcn321Pipe1Active || !id) return kIOReturnNotReady;
    recordSurfHead(id, 1u);
    if (!dcn321Pipe1FlipEnabled) return kIOReturnSuccess;
    {
        StageLock guard(modeLock);
        if (p1StagedQuarantine) return kIOReturnSuccess;
    }
    const uint32_t hz = dcn321Pipe1Mode.refresh_hz ? dcn321Pipe1Mode.refresh_hz : 60u;
    const uint64_t budgetNs = (1250000000ull + hz - 1) / hz;
    const uint64_t startNs = rn_now_ns();
    const uint64_t deadline = startNs + budgetNs;
    bool timedOut = true;
    for (;;) {
        IOLockLock(modeLock);
        const uint32_t prev = p1FrontSurface;
        IOLockUnlock(modeLock);
        if (flipLatchedPipe1(prev)) { timedOut = false; break; }
        const uint64_t now = rn_now_ns();
        if (now >= deadline) break;
        const uint64_t rem = deadline - now;
        if (now - startNs >= 1500000ull && rem > 2000000ull) IOSleep(1);
        else IODelay(rem > 150000ull ? 150u : static_cast<uint32_t>(rem / 1000u + 1u));
    }
    if (timedOut && ++p1StagedExpiries >= 30) {
        p1StagedExpiries = 0;
        bool latched = false;
        for (int i = 0; i < 100 && !latched; i++) { IOLockLock(modeLock); const uint32_t prev = p1FrontSurface; IOLockUnlock(modeLock); latched = flipLatchedPipe1(prev); if (!latched) IOSleep(1); }
        if (!latched) {
            StageLock guard(modeLock);
            p1StagedQuarantine = true;
            for (auto &f : p1Staged) f = {};
            p1ShowPending = 0; p1FrontId = 0;
            presentPipe1(0, false);
            IOLog("RedNavi: pipe1 staged frames: HUBP1 did not latch in 100 ms; staged frames off, surface 3 shown\n");
            setProperty("pipe1-staged-quarantine", true);
            return kIOReturnSuccess;
        }
    } else if (!timedOut) p1StagedExpiries = 0;
    uint32_t total = 0;
    {
        StageLock guard(modeLock);
        if (p1StagedQuarantine) return kIOReturnSuccess;
        if (timedOut) p1StagedStats[5]++;
        total = p1StagedStats[0] + p1StagedStats[1] + p1StagedStats[2] + 1;
        int best = -1;
        for (uint32_t i = 0; i < 3u; i++) if (p1Staged[i].id == id && p1Staged[i].committed && (best < 0 || p1Staged[i].stamp > p1Staged[best].stamp)) best = static_cast<int>(i);
        if (best < 0) {
            bool leased = false;
            for (uint32_t i = 0; i < 3u; i++) if (p1Staged[i].id == id) leased = true;
            p1ShowPending = leased ? id : 0;
            if (!leased) p1FrontId = id;
            p1StagedStats[leased ? 1 : 2]++;
        } else {
            p1ShowPending = 0;
            if (static_cast<uint32_t>(best) != p1FrontSurface && presentPipe1(static_cast<uint32_t>(best), false) < 0) return kIOReturnIOError;
            p1Staged[best] = {};
            p1FrontId = id;
            p1StagedStats[0]++;
        }
    }
    if ((total & 511) == 0) publishPipe1StagedStats();
    return kIOReturnSuccess;
}

IOReturn RedNaviProbe::callPlatformFunction(const OSSymbol *name, bool waitForFunction, void *p1, void *p2, void *p3, void *p4) {
    if (progressLock && name && strncmp(name->getCStringNoCopy(), "rednavi-", 8) == 0) OSIncrementAtomic(name->isEqualTo("rednavi-gpu-present") ? &progressFlips : &progressCalls);
    if (name && name->isEqualTo("rednavi-cursor-image")) return cursorImage(0u, static_cast<const uint32_t *>(p1), static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p2)) >> 16, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p2)) & 0xFFFF);
    if (name && name->isEqualTo("rednavi-cursor-state")) return cursorState(0u, static_cast<int32_t>(reinterpret_cast<intptr_t>(p1)), static_cast<int32_t>(reinterpret_cast<intptr_t>(p2)), p3 != nullptr);
    if (name && name->isEqualTo("rednavi-set-mode")) return setModeLive(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p1)));
    if (name && name->isEqualTo("rednavi-record-surface")) {
        // RedNaviProbe is always Head 0 (regardless of IOKit FB probe order / Accel2 pipeIdx)
        recordSurfHead(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p1)), 0u);
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("rednavi-gpu-present")) return presentStaged(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p1)));
    if (name && name->isEqualTo("rednavi-gpu-frames")) { if (p1) *static_cast<uint32_t *>(p1) = gpuDirect; return kIOReturnSuccess; }
    if (name && name->isEqualTo("rednavi-head-publish")) { headPublish(); return kIOReturnSuccess; }
    if (name && name->isEqualTo("rednavi-vblank-time")) return p1 ? nextVblank(static_cast<uint64_t *>(p1)) : kIOReturnBadArgument;
    return IOService::callPlatformFunction(name, waitForFunction, p1, p2, p3, p4);
}

// The uptime in ns of OTG0's next vertical blank, from the line it is scanning. The framebuffer's blank clock follows it. Never waits: during a flip or a mode change there is no answer.
IOReturn RedNaviProbe::nextVblank(uint64_t *ns) {
    uint32_t b2 = 0;
    if (!modeLock || !fbReady || !selMode.refresh_hz || !ipBase(kRNHwIdDmu, &b2, 2) || !IOLockTryLock(modeLock)) return kIOReturnNotReady;
    uint64_t delay = 0, now = 0;
    if (!liveSwitch && (rd((b2 + 0x1b41) * 4) & 1u)) {
        const uint32_t hTotal = (rd((b2 + 0x1b2a) * 4) & 0x7fffu) + 1, vTotal = (rd((b2 + 0x1b2f) * 4) & 0x7fffu) + 1, start = rd((b2 + 0x1b36) * 4) & 0x7fffu;
        now = rn_now_ns();
        delay = rn_navi33::dcn321::vblankDelayNs(rd((b2 + rn_navi33::dcn321::kOtg0Position) * 4), hTotal, vTotal, start, 1000000000ull / selMode.refresh_hz);
    }
    IOLockUnlock(modeLock);
    if (!delay) return kIOReturnNotReady;
    *ns = now + delay;
    return kIOReturnSuccess;
}

// The provider of the second framebuffer. It has the properties RedNaviFB and the accelerator read from the probe, for DP-1, and answers for head 1 only: no call goes on to the probe's own
// head. It stays for good (a framebuffer cannot be taken away); "fb-connected" says whether there is a screen.
// It is a RedNaviDisplayHead, the class by which RedNaviFB, the accelerator and the Vulkan driver know the second head.
class RedNaviHead : public RedNaviDisplayHead {
    OSDeclareDefaultStructors(RedNaviHead)
public:
    RedNaviProbe *probe {nullptr};                                          // not the provider, see headPublish()
    IOReturn callPlatformFunction(const OSSymbol *name, bool waitForFunction, void *p1, void *p2, void *p3, void *p4) override {
        if (!name || !probe) return kIOReturnNotReady;
        const uint32_t v1 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p1)), v2 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p2));
        if (name->isEqualTo("rednavi-record-surface")) { probe->recordSurfHead(v1, 1); return kIOReturnSuccess; }
        if (name->isEqualTo("rednavi-gpu-present")) return probe->presentStaged(v1, 1);
        // Without the head, or before the plug-in has drawn, nothing is copied either: the memory is not this head's then.
        if (name->isEqualTo("rednavi-gpu-frames")) { if (p1) *static_cast<uint32_t *>(p1) = 1; return kIOReturnSuccess; }
        if (name->isEqualTo("rednavi-cursor-image")) return probe->cursorImage(1, static_cast<const uint32_t *>(p1), v2 >> 16, v2 & 0xFFFF);
        if (name->isEqualTo("rednavi-cursor-state")) return probe->cursorState(1, static_cast<int32_t>(v1), static_cast<int32_t>(v2), p3 != nullptr);
        if (name->isEqualTo("rednavi-set-mode")) return probe->headSetHz(v1);
        if (!strncmp(name->getCStringNoCopy(), "rednavi-", 8)) return kIOReturnUnsupported;
        return IOService::callPlatformFunction(name, waitForFunction, p1, p2, p3, p4);
    }
};
OSDefineMetaClassAndStructors(RedNaviHead, RedNaviDisplayHead)

// The EDID index of the DisplayPort monitor's 1080p mode at hz (60 or 144), or -1.
int RedNaviProbe::dpModeIndex(uint32_t hz) const {
    const rn_dual::Rate *const r = rn_dual::rate(hz);
    for (unsigned i = 0; i < edidInfo.mode_count; i++)
        if (r ? rn_dual::same_timing(edidInfo.modes[i], r->mode) : rn_dual::mode_ok(edidInfo.modes[i])) return static_cast<int>(i);
    return -1;
}

// modeLock held, DisplayPort on the first pipe and no second pipe: DP-1 to hz. What runs stays when that cannot be done.
bool RedNaviProbe::dpFirstSetRate(uint32_t hz) {
    const int i = dpModeIndex(hz);
    if (i < 0) return false;
    const rn_mode m = edidInfo.modes[i], prevMode = selMode;
    if (rn_dual::same_timing(m, prevMode)) { selIndex = i; return true; }
    rn_dp::Try ways[3];
    if (!dpTries(m, ways) || !dispclkFloor(m)) return false;
    const int prevIndex = selIndex;
    uclkApply(true);                                                // at the top before the timing changes
    selIndex = i;
    if (dpProgram(m)) return true;
    selIndex = prevIndex;
    dpProgram(prevMode);
    return false;
}

void RedNaviProbe::dpFirstPublish() {
    setProperty("fb-refresh", selMode.refresh_hz, 32);
    { OSData *t = OSData::withBytes(&selMode, sizeof(selMode)); if (t) { setProperty("fb-timing", t); t->release(); } }
    setProperty("fb-current-mode", static_cast<uint64_t>(hdmiFirst() ? rn_dual::first_tag | selMode.refresh_hz : selIndex < 0 ? 0 : static_cast<uint32_t>(selIndex)), 32);
}

// modeLock held, rednavi_dp_first=1: the machine started on HDMI, and DisplayPort has the first pipe now. From here on as after a start with it: its own monitor data, rates and list, and HDMI
// as the second desktop. Only for a monitor with 1080p60 and with the list of rates on, as at the start; five tries.
bool RedNaviProbe::dpFirstAdopt() {
    static uint8_t edid[512];                                               // too large for the stack
    static rn_edid_info info;
    uint32_t len = 0;
    if (dpFirst || !dpActive || !rateList || !headObj || !hdmiModeset || &dpNow() != &head2Dp() || headStarting || head2 != rn_dual::head2_off || dpAdoptTries >= 5) return false;
    dpAdoptTries++;
    if (!readEdidAux(dpNow().aux, edid, sizeof(edid), &len) || rn_edid_parse(edid, len, &info)) return false;
    bool fits = false;
    for (unsigned i = 0; i < info.mode_count; i++) fits |= rn_dual::mode_ok(info.modes[i]);
    if (!fits) { dpAdoptTries = 5; return false; }
    publishModes(edid, len);
    dpFirst = true;
    dpFirstHz = 60;
    rn_dp::Try ways[3];
    for (const uint32_t hz : rn_dual::menu_hz)
        if (const int i = dpModeIndex(hz); i >= 0 && hz <= dpFirstWant && hz > dpFirstHz && dpTries(edidInfo.modes[i], ways)) dpFirstHz = hz;
    headMenu = false;                                                       // as in dualBoot()
    headBootHz = 60;
    pairMode = false;
    head2Use(rn_dual::mode_60, nullptr, false);
    OSSafeReleaseNULL(dpList);                                              // dpFirstArrived() makes it
    mark(dpSay("DP-1 is the first screen from now on", "DP-2 is the first screen from now on"), dpFirstHz);
    dpFirstArrived();
    return true;
}

// modeLock held: DP-1 has just taken the first pipe again. Its rate, and its monitor data, so that its name is its own.
void RedNaviProbe::dpFirstArrived() {
    static uint8_t edid[512];                                               // too large for the stack
    uint32_t len = 0;
    dpFirstSetRate(dpFirstHz);
    if (!rn_dual::first_rate(selMode)) if (const int i = dpModeIndex(60); i >= 0 && dpProgram(edidInfo.modes[i])) selIndex = i;      // the pipe had a rate of the HDMI monitor
    const bool made = !dpList && rateList;
    if (made) {
        static rn_dual::ListMode list[RN_EDID_MAX_MODES + 1];               // large for the stack
        const unsigned n = firstModes(list);
        dpList = OSData::withBytes(list, n * static_cast<uint32_t>(sizeof(list[0])));
    }
    if (hdmiRates[0].count || made) {
        hdmiRates[0].count = 0;
        otherHold = {};
        if (dpList) setProperty("fb-modes", dpList);
    }
    dpFirstPublish();
    if (readEdidAux(dpNow().aux, edid, sizeof(edid), &len))
        if (OSData *e = OSData::withBytes(edid, len)) { setProperty("edid", e); e->release(); }
    if (cursor[0].have) cursorProgram(0, true);
    uclkApply(uclkMustLock(selMode));
    headAuto.arrived = true;                                                // HDMI comes back as the second desktop by itself
    headAuto.tries = 0;
    headAuto.soon = stepsShort;                                             // its cable did not move
    rn_dual::hold_open(rateHold, rnUptimeMs(), rn_dual::hold_plug_ms);
    mark(dpSay("DP-1 is the first screen", "DP-2 is the first screen"), selMode.refresh_hz);
}

// modeLock held: DP-1 is back while HDMI has the first pipe. It takes the pipe again, so that a replug ends as the start did.
void RedNaviProbe::dpFirstRestore(const struct rn_dp_path *seen) {
    const rn_mode hdmiMode = selMode;
    const int hdmiIndex = selIndex;
    dpPath = seen;
    mark(dpSay("DP-1 takes the first pipe", "DP-2 takes the first pipe"));
    dualStop();
    setProperty("dp-phy", static_cast<uint64_t>(seen->phy_id), 32);
    dpArriveIndex = stepsShort ? dpModeIndex(dpFirstHz) : -1;
    dpProbe();
    dpArriveIndex = -1;
    bool lit = dpActive && (dpSinkSync || dpProgram(selMode));              // a stream the monitor does not see counts as failed
    if (dpActive && !lit && !rn_dual::same_timing(selMode, hdmiMode)) { selIndex = hdmiIndex; lit = dpProgram(hdmiMode); }      // the rate the pipe had
    if (lit) { dpFirstArrived(); return; }
    if (dpActive) dpLeave();
    if (!rn_dual::same_timing(selMode, hdmiMode)) { applyMode(hdmiMode); selIndex = hdmiIndex; }
    mark(dpSay("DP-1 not taken, HDMI built again", "DP-2 not taken, HDMI built again"));
    // No picture on DP-1: HDMI is built again, and from here on DP-1 comes as the second desktop, as without rednavi_dp_first.
    const rn_hdmi::Link same = hdmiLink;
    hdmiCaller = "hpd";
    if (!hdmiProgram(selMode, &same)) hdmiLost = true;
    else { hdmiProgram(selMode); hdmiRelink = false; }
    dpFirstGaveUp = true;
    setProperty("dp-first-lost", static_cast<uint64_t>(1), 32);
}

// A rate chosen for DP-1 while it is the first screen. A running HDMI pipe goes and comes back around it; its desktop stays.
IOReturn RedNaviProbe::dpFirstRateLive(uint32_t hz) {
    using namespace rn_dual;
    IOLockLock(modeLock);
    const bool second = stage.heads[1].on, hdmi = hdmiFirst();
    RateHold &hold = hdmi ? otherHold : rateHold;
    if (hdmi && hz == selMode.refresh_hz) { hold.hz = 0; IOLockUnlock(modeLock); return kIOReturnSuccess; }
    if (hdmi ? !hdmiRates[0].find(hz) : dpActive && dpModeIndex(hz) < 0) { IOLockUnlock(modeLock); return kIOReturnUnsupportedMode; }
    if ((dpActive || hdmi) && hold_ask(hold, rnUptimeMs(), selMode.refresh_hz, hz)) { mark("rate held back", hz); IOLockUnlock(modeLock); return kIOReturnSuccess; }
    if ((!dpActive && (!hdmi || hdmiLost || hdmiRelink)) || headStarting || (second && (head2 != head2_plane || !head2Tmds))) { IOLockUnlock(modeLock); return kIOReturnNotReady; }
    mark(hdmi ? "first HDMI rate asked" : dpSay("DP-1 rate asked", "DP-2 rate asked"), hz);
    if (second) { headStarting = true; dualStop(true); }
    const bool ok = hdmi ? hdmiFirstSetRate(hz) : dpFirstSetRate(hz);
    if (ok && !hdmi) dpFirstHz = hz;
    dpFirstPublish();
    if (cursor[0].have) cursorProgram(0, true);
    uclkApply(uclkMustLock(selMode));
    IOLockUnlock(modeLock);
    if (second) headRelight();
    IOLog("RedNavi: %s to %u Hz: %s\n", hdmi ? "first HDMI screen" : dpSay("DP-1", "DP-2"), hz, ok ? "done" : "failed");
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}

// The second desktop's picture after dualStop(true), with headStarting set and modeLock free: macOS kept the screen.
bool RedNaviProbe::headRelight() {
    using namespace rn_dual;
    const bool lit = dualPicture(2, true) == kIOReturnSuccess;              // "dual-picture" says why not
    IOLockLock(modeLock);
    if (lit && stage.heads[1].on && head2 == head2_plane) {
        if (cursor[1].have) cursorProgram(1, true);
        headShowMode(headObj);
    } else {
        dualStop();                                                         // the automatic start tries again
        headAuto.arrived = true;
    }
    headStarting = false;
    mark(lit ? "HDMI on again" : "HDMI not on again");
    IOLockUnlock(modeLock);
    return lit;
}

// modeLock held, HDMI on the first pipe and no second pipe: that monitor to hz. What runs is set again when that cannot be done.
bool RedNaviProbe::hdmiFirstSetRate(uint32_t hz) {
    const rn_mode *const to = hdmiRates[0].find(hz);
    if (!to || !dispclkFloor(*to)) return false;
    const rn_mode prevMode = selMode;
    uclkApply(true);                                                // at the top before the timing changes
    hdmiCaller = "ws";
    hdmiKeep = true;
    const bool ok = hdmiProgram(*to) || hdmiProgram(*to);           // a stream FIFO error after a mode set has been cleared by setting the mode once more
    if (!ok) hdmiProgram(prevMode);
    hdmiKeep = false;
    return ok;
}

// The second head's mode, with it off. Over HDMI a rate above 60 Hz gets the values that go with its timing.
void RedNaviProbe::head2Use(const rn_mode &m, const rn_dual::Capture *c, bool tmds) {
    head2Mode = m;
    head2Capture = c;
    if (!tmds || rn_dual::mode_ok(m)) return;
    if (rn_dual::hdmi_values(m, hdmiValues)) head2Capture = &hdmiValues.capture;
    else { head2Mode = rn_dual::mode_60; head2Capture = nullptr; }
}

void RedNaviProbe::listPublish(IOService *to, const void *list, uint32_t bytes) {
    if (OSData *d = bytes ? OSData::withBytes(list, bytes) : nullptr) { to->setProperty("fb-modes", d); d->release(); }
}

// The monitor of the HDMI connector on the first pipe, with its own list of rates (RedNaviFB reads the list again when it changes). modeLock held once macOS runs. The list before the monitor data.
void RedNaviProbe::hdmiFirstMonitor(const uint8_t *edid, uint32_t len, const rn_edid_info &info) {
    static rn_dual::ListMode list[rn_dual::hdmi_list_max];                  // large for the stack
    if (hdmiFast && rateList) {
        rn_dual::hdmi_rates(info, true, hdmiRates[0]);
        listPublish(this, list, rn_dual::hdmi_list(hdmiRates[0], rn_dual::first_tag, list) * static_cast<uint32_t>(sizeof(list[0])));
        dpFirstPublish();
    }
    if (OSData *e = edid ? OSData::withBytes(edid, len) : nullptr) { setProperty("edid", e); e->release(); }
}

// RedNaviFB passes both on to macOS within a second. One of the two screens is always there: HDMI's counts as back before DP-1's goes.
void RedNaviProbe::headConnected(bool yes) {
    if (!headObj) return;
    if (!yes) primaryConnected(true);
    headObj->setProperty("fb-connected", yes);
}

void RedNaviProbe::primaryConnected(bool yes) {
    if (primaryTold == yes) return;
    primaryTold = yes;
    setProperty("fb-connected", yes);
}

// Called by RedNaviFB when the framebuffer of HDMI is registered. The second one has to come right after it: before macOS opens the first (that is when it links the framebuffers of a card), but
// not before HDMI's is there, which must be number 0. It hangs on the PCI device, next to this probe: the accelerator family looks for framebuffers among the children of the device and their
// children only. One level deeper it got no display pipe (2026-12-25).
void RedNaviProbe::headPublish() {
    headMake();
    if (!headObj || headOut) return;
    headOut = true;
    headObj->setProperty("rednavi-fb-ready", true);
    headObj->registerService();
    IOLog("RedNavi: second framebuffer published, %s\n", stage.heads[1].on ? "connected" : "not connected");
}

void RedNaviProbe::headMake() {
    uint32_t want = 0, b2 = 0;
    if (headObj || !fbReady || !bootArg("rednavi_dual_fb", &want, sizeof(want)) || want != 1 || !dualBoard(&b2)) return;
    const rn_mode &m = head2Mode;
    IODeviceMemory *bar0 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
    if (!rn_dual::mode_ok(*rn_base_mode()) || !bar0 || kRNHighVramOff + kRNScanoutHighBytes > bar0->getLength()) return;
    RedNaviHead *h = OSTypeAlloc(RedNaviHead);
    if (!h || !h->initWithOwner(this, 1) || !h->attach(pci)) { OSSafeReleaseNULL(h); return; }
    const uint32_t pitch = rn_pitch_pixels(m.hactive) * 4;
    headBootHz = m.refresh_hz;
    headList(h);
    headShowMode(h);
    h->setProperty("fb-width", m.hactive, 32);
    h->setProperty("fb-height", m.vactive, 32);
    h->setProperty("fb-pitch", pitch, 32);
    h->setProperty("fb-scanout-phys", static_cast<uint64_t>(bar0->getPhysicalAddress()) + rn_scanout_offset(rn_stage::home(1), rn_scanout_stride(pitch / 4, m.vactive)), 64);
    h->setProperty("head-index", 1ull, 32);
    h->setProperty("controller-registry-id", getRegistryEntryID(), 64);
    h->setProperty("fb-connected", false);
    h->setProperty(kRNBootSetKey, static_cast<uint64_t>(bootDefaults), 32);
    h->setProperty(kRNDefaultsKey, getProperty(kRNDefaultsKey) == kOSBooleanTrue);
    if (cursor[1].map) h->setProperty("cursor-hw", true);
    h->probe = this;
    headCall = thread_call_allocate([](thread_call_param_t self, thread_call_param_t) { static_cast<RedNaviProbe *>(self)->headWork(); }, this);
    headAuto.want = true;
    headObj = h;                                                            // kept for good
}

// What dualAuto() found to do, on a thread of its own because it takes seconds.
void RedNaviProbe::headWork() {
    IOLockLock(modeLock);
    const bool start = headGo, again = headAgain;
    headGo = headAgain = false;
    const uint32_t hz = headStarting ? 0 : rn_dual::hold_take(rateHold, rnUptimeMs());
    const bool first = dpFirst && dpActive;
    const uint32_t otherHz = headStarting || !(first || hdmiFirst()) ? 0 : rn_dual::hold_take(otherHold, rnUptimeMs());
    IOLockUnlock(modeLock);
    if (hz) { if (first) dpFirstRateLive(hz); else headSetHz(hz); }
    if (otherHz) { if (first) headSetHz(otherHz); else dpFirstRateLive(otherHz); }
    if (again) dualAgain();
    if (start) dualDesktopStart();
}

// The monitor of the second HDMI screen let go for a moment: its picture is built again, macOS keeps the screen. Twice within half a minute at most, then the normal way (dualAuto).
void RedNaviProbe::dualAgain() {
    using namespace rn_dual;
    IOLockLock(modeLock);
    if (headStarting || !stage.heads[1].on || head2 != head2_plane || !head2Pair() || !headAuto.want) { IOLockUnlock(modeLock); return; }
    const uint32_t now = rnUptimeMs();
    if (now - headAgainMs > 30000) headAgains = 0;
    headAgainMs = now;
    if (++headAgains > 2) { dualStop(); headAuto.arrived = true; IOLockUnlock(modeLock); return; }
    mark("second HDMI again", headAgains);
    headStarting = true;
    dualStop(true);
    IOLockUnlock(modeLock);
    const bool lit = dualPicture(2, true) == kIOReturnSuccess;              // "dual-picture" says why not
    IOLockLock(modeLock);
    if (lit && stage.heads[1].on && head2 == head2_plane) {
        if (cursor[1].have) cursorProgram(1, true);
        headShowMode(headObj);
    } else {
        dualStop();
        headAuto.arrived = true;                                            // the automatic start tries again
    }
    headStarting = false;
    mark(lit ? "HDMI on again" : "HDMI not on again");
    IOLockUnlock(modeLock);
}

// The modes of the second desktop. The rate stands for the mode. The one at boot comes first: RedNaviFB calls the first one the default.
// Before a monitor is known, and without hdmiFast for good, every rate is in the list and headSetHz() refuses what the monitor has not.
void RedNaviProbe::headList(IOService *h) {
    using namespace rn_dual;
    ListMode list[hdmi_list_max > menu_count ? hdmi_list_max : menu_count];
    uint32_t count = 0;
    if (hdmiFast && head2Tmds) count = hdmi_list(hdmiRates[1], 0, list);
    else {
        const auto has = [&](uint32_t hz) { return hz == headBootHz || !hdmiFast || !headRates || has_rate(headRates, hz); };
        list[count++] = {image_width, image_height, headBootHz, headBootHz};
        if (headMenu) for (uint32_t hz : menu_hz) if (hz != headBootHz && has(hz)) list[count++] = {image_width, image_height, hz, hz};
    }
    listPublish(h, list, count * static_cast<uint32_t>(sizeof(list[0])));
}

void RedNaviProbe::headShowMode(IOService *h) {
    if (OSData *d = OSData::withBytes(&head2Mode, sizeof(head2Mode))) { h->setProperty("fb-timing", d); d->release(); }
    h->setProperty("fb-current-mode", static_cast<uint64_t>(head2Mode.refresh_hz), 32);
    h->setProperty("fb-refresh", static_cast<uint64_t>(head2Mode.refresh_hz), 32);
}

// macOS wants another refresh rate for the second desktop. The picture goes, link included, and starts anew at that rate; the desktop and its frames stay. If it does not come, the desktop
// is taken away and dualAuto() starts it at the old rate. RedNaviFB waits meanwhile, and with it HDMI's desktop: they share a work loop.
IOReturn RedNaviProbe::headSetHz(uint32_t hz) {
    using namespace rn_dual;
    const Rate *const r = rate(hz);
    const uint32_t start = rnUptimeMs();
    IOLockLock(modeLock);
    const rn_mode oldMode = head2Mode;
    const Capture *const oldCapture = head2Capture;
    const bool tmds = head2Tmds;
    const rn_mode *const hdmi = tmds ? hdmiRates[1].find(hz) : nullptr;
    const rn_mode next = hdmi ? *hdmi : r ? r->mode : mode_60;
    IOReturn rc = kIOReturnSuccess;
    if (hz == oldMode.refresh_hz) { secondHold().hz = 0; IOLockUnlock(modeLock); return rc; }
    const bool menu = tmds ? hdmiFast : headMenu;
    if (menu && stage.heads[1].on && hold_ask(secondHold(), start, oldMode.refresh_hz, hz)) { mark("rate held back", hz); IOLockUnlock(modeLock); return rc; }
    if (!menu || !(tmds ? hdmi != nullptr : has_rate(headRates, hz)) || headFails >= auto_tries) rc = kIOReturnUnsupportedMode;
    else if (!stage.heads[1].on || head2 != head2_plane || headStarting || !headAuto.want) rc = kIOReturnNotReady;
    else if (!mode_ok(next) && !dispclkFloor(next)) rc = kIOReturnNotResponding;      // the SMU is silent: leave what runs
    if (rc != kIOReturnSuccess) { IOLockUnlock(modeLock); return rc; }
    headStarting = true;
    dualStop(true);
    head2Use(next, r && !tmds ? &r->capture : nullptr, tmds);
    IOLockUnlock(modeLock);
    const bool lit = dualPicture(2, true) == kIOReturnSuccess;              // "dual-picture" says why not
    IOLockLock(modeLock);
    if (lit && stage.heads[1].on && head2 == head2_plane && head2Mode.refresh_hz == hz) {
        if (cursor[1].have) cursorProgram(1, true);
        headShowMode(headObj);
    } else {
        dualStop();
        head2Use(oldMode, oldCapture, tmds);
        headFails++;
        headAuto.arrived = true;
        rc = kIOReturnIOError;
    }
    headStarting = false;
    const char *const n[] = {"hz", "from", "ok", "fails", "ms"};
    const uint32_t v[] = {hz, oldMode.refresh_hz, rc == kIOReturnSuccess, headFails, rnUptimeMs() - start};
    IOLockUnlock(modeLock);
    rnPublish(this, "dual-rate", n, v, sizeof(v) / sizeof(v[0]));
    IOLog("RedNavi: second desktop from %u to %u Hz: %s\n", oldMode.refresh_hz, hz, rc == kIOReturnSuccess ? "done" : "failed");
    return rc;
}

// The accelerator checks that the display pipe of the second screen is active, and turns it on if the family has not.
void RedNaviProbe::headTellAccelerator() {
    OSIterator *it = getProvider() ? getProvider()->getClientIterator() : nullptr;
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        IOService *accel = OSDynamicCast(IOService, o);
        if (accel && !strcmp(accel->getMetaClass()->getClassName(), "RedNaviAccel2")) accel->callPlatformFunction("rednavi-head-on", true, reinterpret_cast<void *>(1), nullptr, nullptr, nullptr);
    }
    OSSafeReleaseNULL(it);
}

// Property dual-desktop-ask (root): 0 takes the second desktop away until 1 is asked for or the next boot; 1 starts it now, and lets it come back by itself again.
IOReturn RedNaviProbe::dualDesktop(bool on) {
    uint32_t b2 = 0;
    if (!headObj || !dualBoard(&b2)) return kIOReturnUnsupported;
    IOLockLock(modeLock);
    headAuto.want = on;
    headAuto.arrived |= on;
    if (on) headAuto.tries = 0;
    else dualStop();
    IOLockUnlock(modeLock);
    return on ? dualDesktopStart() : kIOReturnSuccess;
}

// Lights DP-1 in black, reads its EDID and tells macOS that a second screen is there.
// boot: before macOS and the plug-in run. The screen stays black until the plug-in draws; if it never does, dualAuto() takes the desktop away again.
IOReturn RedNaviProbe::dualDesktopStart(bool boot) {
    using namespace rn_dual;
    Desktop result = desktop_ok;
    IOLockLock(modeLock);
    if (headStarting || !headAuto.want) { IOLockUnlock(modeLock); return kIOReturnBusy; }
    const bool there = stage.heads[1].on;
    headStarting = !there;
    rn_stage::sweep(stage);
    if (stagedQuarantine || scanoutPool() < rn_stage::surface_max || (!boot && !gpuDirect)) result = desktop_no_plugin;
    else if (head2 != head2_off) result = desktop_busy;                      // the test image or pattern is on
    const bool tell = there && headEarly == 2;
    if (tell) headEarly = 0;
    IOLockUnlock(modeLock);
    if (tell) headTellAccelerator();
    if (there) return kIOReturnSuccess;
    IOLockLock(modeLock);
    mark("second screen starts");
    IOLockUnlock(modeLock);
    if (result == desktop_ok) {
        if (dualPicture(2, true) != kIOReturnSuccess) result = desktop_no_picture;      // "dual-picture" says why
        static uint8_t edid[512];                                           // only one start runs at a time (headStarting); too large for the stack
        static rn_edid_info info;
        uint32_t len = 0;
        bool got = false, fits = false;
        for (int i = 0; result == desktop_ok && i < 3 && !got; i++) {        // HDMI's frames and pointer wait for the lock: free in between
            IOLockLock(modeLock);
            if (head2 == head2_plane) got = head2Tmds ? readEdidI2c(head2Link.hpd, edid, sizeof(edid), &len) : readEdidAux(head2Dp().aux, edid, sizeof(edid), &len);
            IOLockUnlock(modeLock);
            const uint32_t all = (edid[126] + 1u) * 128u;
            if (got && i < 2 && len < all && len < sizeof(edid)) got = false;      // cut short: macOS would take it for another monitor
        }
        IOLockLock(modeLock);
        if (got && !rn_edid_parse(edid, len, &info)) {
            fits = has_rate(headRates = monitor_rates(info) & (head2Tmds ? 1u : ~0u), head2Mode.refresh_hz);
            if (head2Tmds) hdmi_rates(info, hdmiFast, hdmiRates[1]);
        }
        if (result != desktop_ok) {}
        else if (head2 != head2_plane || !headAuto.want) result = desktop_gone;      // or taken back meanwhile
        else if (!got) result = desktop_no_edid;
        else if (!fits) result = desktop_no_mode;
        else if (!rn_stage::head_on(stage, scannedSurface())) result = desktop_busy;
        else {
            headShowMode(headObj);                                          // before the list: RedNaviFB looks this rate up in it. The screen before may have had another
            if (hdmiFast) headList(headObj);
            if (OSData *e = OSData::withBytes(edid, len)) { headObj->setProperty("edid", e); e->release(); }
            headObj->setProperty("monitor-width-mm", info.width_mm, 32);
            headObj->setProperty("monitor-height-mm", info.height_mm, 32);
            headConnected(true);
            headEarly = boot;
            headEarlyPolls = 0;
        }
        if (result != desktop_ok) dualStop();
        IOLockUnlock(modeLock);
    }
    IOLockLock(modeLock);
    headStarting = false;
    if (result == desktop_ok && !stage.heads[1].on) result = desktop_gone;
    if (result == desktop_ok) {
        RateHold *const holds[] = {&rateHold, &otherHold};
        for (RateHold *h : holds) { if (boot) hold_boot(*h); else hold_open(*h, rnUptimeMs(), hold_plug_ms); }
    }
    const uint32_t tries = headAuto.tries;                                  // 0: root asked for this one
    mark(result == desktop_ok ? "second screen on" : "second screen failed", result);
    IOLockUnlock(modeLock);
    const char *const n[] = {"result", "surfaces", "at_ms", "auto_try"};
    const uint32_t v[] = {result, scanoutPool(), rnUptimeMs(), tries};
    rnPublish(this, "dual-desktop", n, v, sizeof(v) / sizeof(v[0]));
    if (result != desktop_ok) return kIOReturnError;
    headTellAccelerator();
    return kIOReturnSuccess;
}

// Interpret the EDID and publish the modes as "modes" (strings like "1920x1080@60 148500 kHz"), plus the monitor name.
void RedNaviProbe::publishModes(const uint8_t *edid, size_t len) {
    if (rn_edid_parse(edid, len, &edidInfo) != 0) { IOLog("RedNavi: EDID: header or checksum wrong, no modes\n"); return; }
    OSArray *list = OSArray::withCapacity(edidInfo.mode_count);
    if (!list) return;
    for (unsigned i = 0; i < edidInfo.mode_count; i++) {
        const rn_mode &m = edidInfo.modes[i];
        char line[64];
        snprintf(line, sizeof(line), "%ux%u@%u %u kHz%s%s", m.hactive, m.vactive, m.refresh_hz, m.pclk_khz,
                 m.preferred ? " preferred" : "", m.vic ? " (CTA)" : "");
        OSString *str = OSString::withCString(line);
        if (str) { list->setObject(str); str->release(); }
        IOLog("RedNavi: EDID mode %u: %s\n", i, line);
    }
    setProperty("modes", list);
    list->release();
    OSString *name = OSString::withCString(edidInfo.name);
    if (name) { setProperty("monitor-name", name); name->release(); }
    setProperty("monitor-width-mm", edidInfo.width_mm, 32);         // RedNaviFB: the physical size of each mode
    setProperty("monitor-height-mm", edidInfo.height_mm, 32);
}

bool RedNaviProbe::loadComponent(uint32_t mp0, const char *name, uint32_t cmd, const uint8_t *data, uint32_t len, uint32_t version) {
    uint32_t r35 = (mp0 + kRNMp0C2pmsg35) * 4, r36 = (mp0 + kRNMp0C2pmsg36) * 4, r58 = (mp0 + kRNMp0C2pmsg58) * 4, r81 = (mp0 + kRNMp0C2pmsg81) * 4;

    uint32_t st = 0;
    for (int i = 0; i < 2000; i++) { st = rd(r35); if (st == kRNPspBlReady) break; IOSleep(1); }
    if (st != kRNPspBlReady) { IOLog("RedNavi: PSP %s: bootloader not ready (C2PMSG_35 = 0x%08x)\n", name, st); return false; }

    // psp_copy_fw: zero the whole 1 MB buffer, then copy the image.
    if (len > kRNPspBufSize) { IOLog("RedNavi: PSP %s: image larger than the staging buffer\n", name); return false; }
    for (uint32_t off = 0; off < kRNPspBufSize; off += 4) vramWrite(kRNPspBufVramOffset + off, 0);
    uint32_t bad = 0;
    for (uint32_t off = 0; off < len; off += 4) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < 4 && off + k < len; k++) v |= static_cast<uint32_t>(data[off + k]) << (8 * k);
        vramWrite(kRNPspBufVramOffset + off, v);
        if (vramRead(kRNPspBufVramOffset + off) != v) bad++;
    }
    IOLog("RedNavi: PSP %s: %u bytes (version 0x%x) in VRAM +0x%llx, %u mismatching dwords\n", name, len, version, kRNPspBufVramOffset, bad);
    if (bad) return false;

    uint32_t before81 = rd(r81);
    wr(r36, static_cast<uint32_t>((kRNVramMcBase + kRNPspBufVramOffset) >> 20));
    wr(r35, cmd);

    if (cmd == kRNPspBlLoadSos) {
        // amdgpu waits 20 ms, then for C2PMSG_81 (sOS sign of life) to change.
        IOSleep(20);
        for (int i = 0; i < 2000; i++) { if (rd(r81) != before81) break; IOSleep(1); }
        IOLog("RedNavi: PSP %s: C2PMSG_81 = 0x%08x (was 0x%08x), C2PMSG_58 (sOS version) = 0x%08x, C2PMSG_35 = 0x%08x\n", name, rd(r81), before81, rd(r58), rd(r35));
        return rd(r81) != before81;
    }

    IOSleep(5);
    for (int i = 0; i < 2000; i++) { st = rd(r35); if (st == kRNPspBlReady) break; IOSleep(1); }
    IOLog("RedNavi: PSP %s: after command C2PMSG_35 = 0x%08x, C2PMSG_36 = 0x%08x, C2PMSG_81 = 0x%08x\n", name, st, rd(r36), rd(r81));
    return st == kRNPspBlReady;
}

void RedNaviProbe::loadPspChain() {
    if (!fw->psp) { IOLog("RedNavi: built without psp_fw.h of this die, PSP load not available\n"); return; }
    uint32_t arg = 0;
    if (!bootArg("rednavi_psp_load", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: PSP load not requested (boot-arg rednavi_psp_load=1)\n");
        return;
    }
    uint32_t mp0 = 0;
    if (!ipBase(kRNHwIdMp0, &mp0)) { IOLog("RedNavi: PSP: no MP0 base\n"); return; }
    if (((mp0 + kRNMp0C2pmsg81) * 4) + 4 > regs->getLength()) { IOLog("RedNavi: PSP: registers outside BAR\n"); return; }
    if (rd((mp0 + kRNMp0C2pmsg81) * 4) != 0) { IOLog("RedNavi: PSP: sOS already alive, nothing to do\n"); return; }

    uint32_t done = 0;
    for (uint32_t i = 0; i < fw->psp_count; i++) {
        const struct rn_psp_part &c = fw->psp[i];
        if (!loadComponent(mp0, c.name, c.cmd, c.data, c.size, c.version)) { IOLog("RedNavi: PSP chain stopped at %s\n", c.name); break; }
        done++;
    }
    IOLog("RedNavi: PSP chain: %u of %u components accepted\n", done, fw->psp_count);
    OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(done), 64);
    if (n) { setProperty("psp-chain-done", n); n->release(); }
    OSNumber *s81 = OSNumber::withNumber(static_cast<uint64_t>(rd((mp0 + kRNMp0C2pmsg81) * 4)), 64);
    if (s81) { setProperty("psp-c2pmsg81-after", s81); s81->release(); }
}

bool RedNaviProbe::createPspRing() {
    uint32_t arg = 0;
    if (!bootArg("rednavi_psp_ring", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: PSP ring not requested (boot-arg rednavi_psp_ring=1)\n");
        return false;
    }
    uint32_t mp0 = 0;
    if (!ipBase(kRNHwIdMp0, &mp0)) { IOLog("RedNavi: PSP ring: no MP0 base\n"); return false; }
    uint32_t r64 = (mp0 + kRNMp0C2pmsg64) * 4, r69 = (mp0 + kRNMp0C2pmsg69) * 4, r70 = (mp0 + kRNMp0C2pmsg70) * 4, r71 = (mp0 + kRNMp0C2pmsg71) * 4;
    uint32_t r81 = (mp0 + kRNMp0C2pmsg81) * 4;
    if (r81 + 4 > regs->getLength()) { IOLog("RedNavi: PSP ring: registers outside BAR\n"); return false; }
    if (rd(r81) == 0) { IOLog("RedNavi: PSP ring: sOS not alive (C2PMSG_81 = 0), skipping\n"); return false; }

    // Wait for the sOS to be ready for ring creation.
    uint32_t st = 0;
    for (int i = 0; i < 2000; i++) { st = rd(r64); if ((st & kRNPspMboxMask) == 0x80000000u) break; IOSleep(1); }
    IOLog("RedNavi: PSP ring: C2PMSG_64 before = 0x%08x\n", st);
    if ((st & kRNPspMboxMask) != 0x80000000u) { IOLog("RedNavi: PSP ring: sOS not ready for ring creation\n"); return false; }

    for (uint32_t off = 0; off < kRNPspRingSize; off += 4) vramWrite(kRNPspRingVramOffset + off, 0);
    uint64_t mc = kRNVramMcBase + kRNPspRingVramOffset;
    wr(r69, static_cast<uint32_t>(mc));
    wr(r70, static_cast<uint32_t>(mc >> 32));
    wr(r71, kRNPspRingSize);
    wr(r64, kRNPspRingTypeKm << 16);
    IOSleep(20);
    for (int i = 0; i < 2000; i++) { st = rd(r64); if ((st & kRNPspMboxMask) == 0x80000000u) break; IOSleep(1); }
    IOLog("RedNavi: PSP ring: C2PMSG_64 after = 0x%08x (0x80000000 = created), ring at MC 0x%llx\n", st, mc);
    OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(st), 64);
    if (n) { setProperty("psp-ring-status", n); n->release(); }
    return (st & kRNPspMboxMask) == 0x80000000u;
}

// Submit one command through the kernel ring and wait for its fence (psp_ring_cmd_submit and
// psp_cmd_submit_buf in amdgpu_psp.c). args go to psp_gfx_cmd_resp.cmd (+28); nresp dwords of
// psp_gfx_cmd_resp.resp (+864) are returned.
bool RedNaviProbe::pspSubmit(uint32_t cmdId, const uint32_t *args, uint32_t nargs, uint32_t *resp, uint32_t nresp) {
    uint32_t mp0 = 0;
    if (!ipBase(kRNHwIdMp0, &mp0)) return false;
    uint32_t r67 = (mp0 + kRNMp0C2pmsg67) * 4;

    for (uint32_t off = 0; off < 0x1000; off += 4) {
        vramWrite(kRNPspCmdVramOffset + off, 0);
        vramWrite(kRNPspFenceVramOffset + off, 0);
    }
    vramWrite(kRNPspCmdVramOffset + 8, cmdId);               // psp_gfx_cmd_resp.cmd_id
    for (uint32_t i = 0; i < nargs; i++) vramWrite(kRNPspCmdVramOffset + 28 + i * 4, args[i]);

    uint32_t wptr = rd(r67);                                  // in dwords; a frame is 16 dwords
    uint32_t ringDw = kRNPspRingSize / 4;
    if (wptr % 16 != 0 || wptr >= ringDw) { IOLog("RedNavi: PSP cmd: odd write pointer 0x%x, not sending\n", wptr); return false; }
    uint64_t frame = kRNPspRingVramOffset + static_cast<uint64_t>(wptr) * 4;
    uint64_t cmdMc = kRNVramMcBase + kRNPspCmdVramOffset, fenceMc = kRNVramMcBase + kRNPspFenceVramOffset;
    uint32_t index = ++pspFence;
    for (uint32_t off = 0; off < 64; off += 4) vramWrite(frame + off, 0);
    vramWrite(frame + 0, static_cast<uint32_t>(cmdMc));
    vramWrite(frame + 4, static_cast<uint32_t>(cmdMc >> 32));
    vramWrite(frame + 12, static_cast<uint32_t>(fenceMc));
    vramWrite(frame + 16, static_cast<uint32_t>(fenceMc >> 32));
    vramWrite(frame + 20, index);
    wr(r67, (wptr + 16) % ringDw);

    uint32_t fence = 0;
    for (int i = 0; i < 2000; i++) { fence = vramRead(kRNPspFenceVramOffset); if (fence == index) break; IOSleep(1); }
    for (uint32_t i = 0; i < nresp; i++) resp[i] = vramRead(kRNPspCmdVramOffset + 864 + i * 4);
    if (fence != index) IOLog("RedNavi: PSP cmd 0x%x: fence %u, expected %u\n", cmdId, fence, index);
    return fence == index;
}

void RedNaviProbe::sendPspBootCfgGet() {
    uint32_t arg = 0;
    if (!bootArg("rednavi_psp_cmd", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: PSP command not requested (boot-arg rednavi_psp_cmd=1)\n");
        return;
    }
    // cmd.boot_cfg: timestamp, sub_cmd, boot_config, boot_config_valid
    uint32_t args[4] = {0, kRNPspBootCfgGet, 0, 0};
    uint32_t resp[17] = {};                                   // resp.status ... uresp.boot_cfg at dword 16
    bool ok = pspSubmit(kRNPspCmdBootCfg, args, 4, resp, 17);
    IOLog("RedNavi: PSP cmd BOOT_CFG_GET: fence %s, status = 0x%08x, boot_cfg = 0x%08x\n", ok ? "ok" : "missing", resp[0], resp[16]);
    const char *names[3] = {"fence_ok", "status", "boot_cfg"};
    uint32_t vals[3] = {ok, resp[0], resp[16]};
    rnPublish(this, "psp-cmd-boot-cfg", names, vals, 3);
}

void RedNaviProbe::sendPspSetupTmr() {
    uint32_t arg = 0;
    if (!bootArg("rednavi_psp_tmr", &arg, sizeof(arg)) || (arg != 1 && arg != 2)) {
        IOLog("RedNavi: PSP SETUP_TMR not requested (boot-arg rednavi_psp_tmr=1, or 2 for the top of VRAM as Linux does)\n");
        return;
    }
    if (!pspTmrSize) { IOLog("RedNavi: PSP SETUP_TMR: no TMR size from LOAD_TOC\n"); return; }
    IODeviceMemory *bar0 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
    if (!bar0) { IOLog("RedNavi: PSP SETUP_TMR: no BAR0\n"); return; }
    uint64_t tmrOff = kRNPspTmrVramOffset;
    if (arg == 2) {
        // 2: where the Linux run of the same board put it ("reserve ... from 0x8..." in dmesg, minus the VRAM MC base), kept in the
        // board's row (psp_tmr_mb). A board without it (or a 7700 XT, which matches the 7800 XT row with less VRAM) needs the offset
        // from its own Linux log in rednavi_psp_tmr_off_mb.
        uint32_t offMb = 0;
        if (bootArg("rednavi_psp_tmr_off_mb", &offMb, sizeof(offMb)) && offMb) tmrOff = static_cast<uint64_t>(offMb) << 20;
        else if (board && board->psp_tmr_mb && vramMbytes + 64 >= board->vram_mb && vramMbytes <= board->vram_mb + 64) tmrOff = static_cast<uint64_t>(board->psp_tmr_mb) << 20;
        else { IOLog("RedNavi: PSP SETUP_TMR: %u MB of VRAM, offset unknown: set rednavi_psp_tmr_off_mb from the Linux log\n", vramMbytes); return; }
        if (tmrOff + pspTmrSize > (static_cast<uint64_t>(vramMbytes) << 20)) { IOLog("RedNavi: PSP SETUP_TMR: TMR 0x%llx + 0x%x is past the end of VRAM, not sent\n", tmrOff, pspTmrSize); return; }
    }
    uint64_t mc = kRNVramMcBase + tmrOff;                                      // GPU address
    uint64_t pa = static_cast<uint64_t>(bar0->getPhysicalAddress()) + tmrOff;  // CPU physical address of the same bytes (amdgpu_gmc_vram_pa)
    // cmd.cmd_setup_tmr: buf_phy_addr_lo/hi, buf_size, flags (bit 1 = virt_phy_addr), system_phy_addr_lo/hi
    uint32_t args[6] = {static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32), pspTmrSize, 2u,
                        static_cast<uint32_t>(pa), static_cast<uint32_t>(pa >> 32)};
    uint32_t resp[1] = {};
    bool ok = pspSubmit(kRNPspCmdSetupTmr, args, 6, resp, 1);
    IOLog("RedNavi: PSP cmd SETUP_TMR (0x%x bytes at MC 0x%llx, PA 0x%llx): fence %s, status = 0x%08x\n", pspTmrSize, mc, pa, ok ? "ok" : "missing", resp[0]);
    const char *names[3] = {"fence_ok", "status", "pa_lo"};
    uint32_t vals[3] = {ok, resp[0], static_cast<uint32_t>(pa)};
    rnPublish(this, "psp-cmd-setup-tmr", names, vals, 3);
}

void RedNaviProbe::sendPspLoadToc() {
    if (!fw->toc) { IOLog("RedNavi: built without psp_fw.h of this die, LOAD_TOC not available\n"); return; }
    uint32_t arg = 0;
    if (!bootArg("rednavi_psp_toc", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: PSP LOAD_TOC not requested (boot-arg rednavi_psp_toc=1)\n");
        return;
    }
    // psp_copy_fw: zero the staging buffer, copy the TOC, then point the command at it.
    uint32_t len = fw->toc_size;
    for (uint32_t off = 0; off < kRNPspBufSize; off += 4) vramWrite(kRNPspBufVramOffset + off, 0);
    for (uint32_t off = 0; off < len; off += 4) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < 4 && off + k < len; k++) v |= static_cast<uint32_t>(fw->toc[off + k]) << (8 * k);
        vramWrite(kRNPspBufVramOffset + off, v);
    }
    uint64_t mc = kRNVramMcBase + kRNPspBufVramOffset;
    // cmd.cmd_load_toc: toc_phy_addr_lo, toc_phy_addr_hi, toc_size
    uint32_t args[3] = {static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32), len};
    uint32_t resp[5] = {};                                    // status, session_id, fw_addr_lo, fw_addr_hi, tmr_size
    bool ok = pspSubmit(kRNPspCmdLoadToc, args, 3, resp, 5);
    IOLog("RedNavi: PSP cmd LOAD_TOC (%u bytes): fence %s, status = 0x%08x, tmr_size = 0x%08x\n", len, ok ? "ok" : "missing", resp[0], resp[4]);
    const char *names[3] = {"fence_ok", "status", "tmr_size"};
    uint32_t vals[3] = {ok, resp[0], resp[4]};
    rnPublish(this, "psp-cmd-load-toc", names, vals, 3);
    if (ok && resp[0] == 0) pspTmrSize = resp[4];
}

// Dump the DMCUB window, security and control registers into one property (all at DMU base index 2).
void RedNaviProbe::dmcubSnapshot(const char *property) {
    uint32_t dmu = 0;
    if (!ipBase(kRNHwIdDmu, &dmu, 2)) return;
    if ((dmu + 0x21a) * 4 + 4 > regs->getLength()) return;
    OSDictionary *out = OSDictionary::withCapacity(64);
    if (!out) return;
    auto put = [&](const char *name, uint32_t dword) {
        OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(rd((dmu + dword) * 4)), 64);
        if (n) { out->setObject(name, n); n->release(); }
    };
    static const char *const base[8] = {"CW0_BASE", "CW1_BASE", "CW2_BASE", "CW3_BASE", "CW4_BASE", "CW5_BASE", "CW6_BASE", "CW7_BASE"};
    static const char *const top[8] = {"CW0_TOP", "CW1_TOP", "CW2_TOP", "CW3_TOP", "CW4_TOP", "CW5_TOP", "CW6_TOP", "CW7_TOP"};
    static const char *const off[8] = {"CW0_OFFSET", "CW1_OFFSET", "CW2_OFFSET", "CW3_OFFSET", "CW4_OFFSET", "CW5_OFFSET", "CW6_OFFSET", "CW7_OFFSET"};
    static const char *const offHi[8] = {"CW0_OFFSET_HI", "CW1_OFFSET_HI", "CW2_OFFSET_HI", "CW3_OFFSET_HI", "CW4_OFFSET_HI", "CW5_OFFSET_HI", "CW6_OFFSET_HI", "CW7_OFFSET_HI"};
    for (uint32_t n = 0; n < 8; n++) {
        put(base[n], 0x1a5 + n);
        put(top[n], 0x1ad + n);
        put(off[n], 0x1b5 + 2 * n);
        put(offHi[n], 0x1b6 + 2 * n);
    }
    put("REGION5_OFFSET", 0x198); put("REGION5_OFFSET_HI", 0x199); put("REGION5_TOP", 0x1a2);
    put("TMR_AXI_SPACE", 0x21a); put("SEC_CNTL", 0x1ce); put("MEM_CNTL", 0x1cf);
    put("CNTL", 0x1f6); put("CNTL2", 0x200); put("SCRATCH0", 0x1e3); put("SCRATCH1", 0x1e4);
    put("FAULT_ADDR", 0x1fa); put("TIMER", 0x1fd);
    setProperty(property, out);
    out->release();
}

// psp_load_smu_fw (first thing psp_load_non_psp_fw does when autoload is supported): hand the SMU firmware to the sOS. Opt-in,
// boot-arg rednavi_smu_load=1, needs RedNavi/smu_fw.h (tools/gen_smu_fw_header.py). Linux does this after SETUP_TMR and
// before the other firmware; its SMU only answers messages afterwards.
void RedNaviProbe::loadSmuFw() {
    if (!fw->smu) { IOLog("RedNavi: built without smu_fw.h of this die, SMU firmware load unavailable\n"); return; }
    uint32_t arg = 0;
    if (!bootArg("rednavi_smu_load", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: SMU firmware load not requested (boot-arg rednavi_smu_load=1)\n");
        return;
    }
    if (fw->smu_size > kRNPspBufSize) { IOLog("RedNavi: SMU firmware does not fit the staging buffer\n"); return; }
    for (uint32_t off = 0; off < kRNPspBufSize; off += 4) vramWrite(kRNPspBufVramOffset + off, 0);
    for (uint32_t off = 0; off < fw->smu_size; off += 4) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < 4 && off + k < fw->smu_size; k++) v |= static_cast<uint32_t>(fw->smu[off + k]) << (8 * k);
        vramWrite(kRNPspBufVramOffset + off, v);
    }
    uint64_t mc = kRNVramMcBase + kRNPspBufVramOffset;
    uint32_t args[4] = {static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32), fw->smu_size, kRNPspFwTypeSmu};
    uint32_t resp[4] = {};
    bool ok = pspSubmit(kRNPspCmdLoadIpFw, args, 4, resp, 4);
    IOLog("RedNavi: PSP LOAD_IP_FW SMU (%u bytes, version 0x%x): fence %s, status = 0x%08x, fw_addr = 0x%08x%08x\n", fw->smu_size, fw->smu_version, ok ? "ok" : "missing", resp[0], resp[3], resp[2]);
    const char *pn[5] = {"fence_ok", "status", "fw_addr_lo", "fw_addr_hi", "fw_version"};
    uint32_t pv[5] = {ok, resp[0], resp[2], resp[3], fw->smu_version};
    rnPublish(this, "psp-load-smu", pn, pv, 5);
    IOSleep(100);                                                           // let the SMU firmware come up
}

// psp_load_non_psp_fw for the graphics block: every GC, SDMA, MES, IMU and RLC image goes to the sOS with LOAD_IP_FW in the order of
// Linux's AMDGPU_UCODE_ID enum, and once RLC_G is in, GFX_CMD_ID_AUTOLOAD_RLC starts the RLC autoload. Then gfx_v11_0_wait_for_rlc_
// autoload_complete: CP_STAT must read 0 and RLC_RLCS_BOOTLOAD_STATUS.BOOTLOAD_COMPLETE (bit 31) must be set. Opt-in, boot-arg
// rednavi_gc_load=1, needs RedNavi/gc_fw.h (tools/gen_gc_fw_header.py).
// gfx_v11_0_wait_for_rlc_autoload_complete: CP_STAT == 0 and RLC_RLCS_BOOTLOAD_STATUS.BOOTLOAD_COMPLETE. Publishes the values with `prefix`.
void RedNaviProbe::gcStatus(OSDictionary *out, const char *prefix, uint32_t timeoutMs) {
    uint32_t gc0 = 0, gc1 = 0;
    if (!ipBase(kRNHwIdGc, &gc0, 0) || !ipBase(kRNHwIdGc, &gc1, 1)) return;
    uint32_t cpStat = 0xFFFFFFFFu, boot = 0, ms = 0;
    for (; ms < timeoutMs; ms++) {
        cpStat = rd((gc0 + 0xf40) * 4);                             // regCP_STAT
        boot = rd((gc1 + 0x4e82) * 4);                              // regRLC_RLCS_BOOTLOAD_STATUS
        if (cpStat == 0 && (boot & 0x80000000u)) break;
        IOSleep(1);
    }
    // Each read is followed by a look at SDMA0_VERSION (0x600 while the block is up): one of these reads may be what turns it off.
    auto alive = [&](const char *name) {
        char key[48];
        snprintf(key, sizeof(key), "%safter_%s_sdma", prefix, name);
        rnPublishOne(out, key, rd(0x1295 * 4));
    };
    struct { const char *name; uint32_t reg; } regs[] = {
        {"grbm_status", (gc0 + 0xda4) * 4}, {"rlc_gpm_stat", (gc1 + 0x4e6b) * 4}, {"rlc_cntl", (gc1 + 0x4c00) * 4},
        {"imu_scratch0", (gc1 + 0x4068) * 4},
    };
    char key[40];
    snprintf(key, sizeof(key), "%swait_ms", prefix); rnPublishOne(out, key, ms);
    snprintf(key, sizeof(key), "%scp_stat", prefix); rnPublishOne(out, key, cpStat);
    snprintf(key, sizeof(key), "%sbootload_status", prefix); rnPublishOne(out, key, boot);
    alive("cp_boot");
    for (auto &r : regs) {
        snprintf(key, sizeof(key), "%s%s", prefix, r.name);
        rnPublishOne(out, key, rd(r.reg));
        alive(r.name);
    }
    IOLog("RedNavi: GC status%s: CP_STAT=0x%08x BOOTLOAD_STATUS=0x%08x after %u ms\n", prefix, cpStat, boot, ms);
}

void RedNaviProbe::loadGcFw() {
    if (!fw->gc) { IOLog("RedNavi: built without gc_fw.h of this die, GC firmware load unavailable\n"); return; }
    uint32_t arg = 0;
    if (!bootArg("rednavi_gc_load", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: GC firmware load not requested (boot-arg rednavi_gc_load=1)\n");
        return;
    }
    uint32_t okCount = 0, failIndex = 0xFFFFFFFFu, failStatus = 0, autoload = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < fw->gc_count; i++) {
        const struct rn_gc_part &f = fw->gc[i];
        if (f.size > kRNPspBufSize) { IOLog("RedNavi: GC firmware %s does not fit the staging buffer\n", f.name); failIndex = i; break; }
        for (uint32_t off = 0; off < f.size; off += 4) {
            uint32_t v = 0;
            for (uint32_t k = 0; k < 4 && off + k < f.size; k++) v |= static_cast<uint32_t>(fw->gc_blob[f.offset + off + k]) << (8 * k);
            vramWrite(kRNPspBufVramOffset + off, v);
        }
        uint64_t mc = kRNVramMcBase + kRNPspBufVramOffset;
        uint32_t args[4] = {static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32), f.size, f.type};
        uint32_t resp[4] = {};
        bool ok = pspSubmit(kRNPspCmdLoadIpFw, args, 4, resp, 4);
        IOLog("RedNavi: GC firmware %s (type %u, %u bytes): fence %s, status 0x%08x\n", f.name, f.type, f.size, ok ? "ok" : "missing", resp[0]);
        if (!ok || resp[0] != 0) { failIndex = i; failStatus = resp[0]; break; }
        okCount++;
        if (f.type == 8) {                                                  // GFX_FW_TYPE_RLC_G: all graphics firmware is in
            uint32_t r[1] = {};
            bool a = pspSubmit(kRNPspCmdAutoloadRlc, nullptr, 0, r, 1);
            autoload = a ? r[0] : 0xFFFFFFFEu;
            IOLog("RedNavi: AUTOLOAD_RLC: fence %s, status 0x%08x\n", a ? "ok" : "missing", r[0]);
            if (!a || r[0] != 0) break;
        }
    }
    OSDictionary *out = OSDictionary::withCapacity(16);
    if (!out) return;
    rnPublishOne(out, "images", fw->gc_count);
    rnPublishOne(out, "loaded", okCount);
    rnPublishOne(out, "fail_index", failIndex);
    rnPublishOne(out, "fail_status", failStatus);
    rnPublishOne(out, "autoload_status", autoload);
    if (autoload == 0) gcStatus(out, "", 2000);                              // only touch GC registers once the autoload was accepted
    setProperty("gc-load", out);
    out->release();
}

// VCN 4.0 bring-up, stage 1 (docs/VCN_BRINGUP.md). rednavi_vcn=3 (the default where the defaults hold) is the mode that works; needs RedNavi/vcn_fw.h (tools/gen_vcn_fw_header.py) and the SMU features enabled
// (rednavi_smu_enable=1). Follows Linux's vcn_v4_0.c for one instance without dynamic power gating (DPG): the firmware goes to the PSP (LOAD_IP_FW, GFX_FW_TYPE_VCN), the SMU
// powers the block up (PowerUpVcn), vcn_v4_0_start programs the cache windows and the unified ring, and the ring test of amdgpu_vcn_enc_ring_test_ring writes one END command
// and waits for the read pointer to move. Linux runs this card in DPG mode; the plain mode is a Linux path too (pg_flags without VCN_DPG) but has not run on this card.
// The ring is driven through UVD_RB_WPTR, without a doorbell. Everything read is published in the vcn-init property.
void RedNaviProbe::vcnInit() {
    if (!fw->vcn) { setProperty("vcn-skip", "built without vcn_fw.h of this die"); return; }
    uint32_t arg = 0;
    if (!bootArg("rednavi_vcn", &arg, sizeof(arg)) || arg == 0) return;
    if (!smuEnabled) { setProperty("vcn-skip", "the SMU features are not enabled (rednavi_smu_enable=1)"); return; }
    uint32_t vb = 0;
    if (!ipBase(kRNHwIdVcn, &vb, 1)) { setProperty("vcn-skip", "no VCN base in the discovery table"); return; }
    // rednavi_vcn_inst=1 runs everything on the second instance (VCN 4.0.1, segment-1 base 0x12000 in this card's discovery table,
    // tools/decode_discovery.py on docs/logs/ioreg-rednavi-747e.txt); ipBase reads only the first instance of a block.
    // Navi 33 (VCN 4.0.4) has one instance: no second power-up, no VCN1 firmware, rednavi_vcn_inst ignored (from insideee's RX 7600 branch).
    const bool hasSecondVcn = asic != &kRNAsicNavi33;
    uint32_t vinst = 0; bootArg("rednavi_vcn_inst", &vinst, sizeof(vinst));
    if (vinst && !hasSecondVcn) vinst = 0;
    if (vinst) vb = 0x12000;
    OSDictionary *out = OSDictionary::withCapacity(48);
    if (!out) return;
    auto R = [&](uint32_t o) { return rd((vb + o) * 4); };
    auto W = [&](uint32_t o, uint32_t v) { wr((vb + o) * 4, v); };
    auto P = [&](uint32_t o, uint32_t v, uint32_t keep) { W(o, (R(o) & keep) | (v & ~keep)); };   // WREG32_P: the bits in keep stay, the others come from v
    auto waitFor = [&](uint32_t o, uint32_t want, uint32_t mask, uint32_t ms) { for (uint32_t i = 0; i < ms * 10; i++) { if ((R(o) & mask) == want) return true; IODelay(100); } return false; };
    // registers of vcn_4_0_0_offset.h (base index 1)
    enum : uint32_t { PGFSM_CONFIG = 0x0000, PGFSM_STATUS = 0x0001, POWER_STATUS = 0x0002, GFX10_ADDR_CONFIG = 0x0042, RB_ENABLE = 0x0085, RB_RPTR = 0x00ac, RB_WPTR = 0x00ad,
                      MASTINT_EN = 0x00e1, RB_BASE_LO = 0x00ea, RB_BASE_HI = 0x00eb, RB_SIZE = 0x00ec, RB_ARB_CTRL = 0x0106, STATUS = 0x0143, SOFT_RESET = 0x0147,
                      CACHE_OFFSET0 = 0x0180, CACHE_SIZE0 = 0x0181, CACHE_OFFSET1 = 0x0182, CACHE_SIZE1 = 0x0183, CACHE_OFFSET2 = 0x0184, CACHE_SIZE2 = 0x0185,
                      NONCACHE_OFFSET0 = 0x0192, NONCACHE_SIZE0 = 0x0193, VCPU_CNTL = 0x0196, MPC_CNTL = 0x01d4, MPC_SET_MUXA0 = 0x01d6, MPC_SET_MUXB0 = 0x01d8, MPC_SET_MUX = 0x01da,
                      NC0_BAR_LOW = 0x0240, NC0_BAR_HIGH = 0x0241, CACHE_BAR_LOW = 0x0244, CACHE_BAR_HIGH = 0x0245, CACHE1_BAR_LOW = 0x0270, CACHE1_BAR_HIGH = 0x0271,
                      CACHE2_BAR_LOW = 0x0274, CACHE2_BAR_HIGH = 0x0275, LMI_CTRL2 = 0x02ae, LMI_CTRL = 0x02b0 };
    rnPublishOne(out, "base", vb);
    rnPublishOne(out, "instance", vinst);
    rnPublishOne(out, "status_before", R(STATUS));
    rnPublishOne(out, "power_status_before", R(POWER_STATUS));
    rnPublishOne(out, "pgfsm_status_before", R(PGFSM_STATUS));

    // 1. Power first: the SMU's PowerUpVcn (smu_v13_0_set_vcn_enable, instance in the upper half of the argument), before the PSP loads the
    // firmware, in the order of Darren's RX 7600 driver (with the load first the ring ran but no IB ever finished, 2026-12-07).
    {
        uint32_t result = 0, smuResp = 0;
        trace("vcn: power up");
        const int rc = rn_smu13_send(&gpu, 0x2A, 0, &result, &smuResp, 1000000);     // PPSMC_MSG_PowerUpVcn
        if (hasSecondVcn) {
            uint32_t r1 = 0, s1 = 0;   // the second instance too: Navi 32 has two and Linux powers both (smu_v13_0_set_vcn_enable loops over them)
            rnPublishOne(out, "smu_powerup1_rc", static_cast<uint32_t>(rn_smu13_send(&gpu, 0x2A, 1u << 16, &r1, &s1, 1000000)));
        }
        rnPublishOne(out, "smu_powerup_rc", static_cast<uint32_t>(rc));
        rnPublishOne(out, "smu_powerup_resp", smuResp);
        if (rc) { setProperty("vcn-init", out); out->release(); return; }
    }
    // 2. The firmware to the PSP. Its answer holds the address the PSP put it at (the TMR), which cache window 0 points at.
    trace("vcn: firmware");
    if (fw->vcn_size > kRNPspBufSize) { setProperty("vcn-skip", "the firmware does not fit the PSP staging buffer"); out->release(); return; }
    for (uint32_t off = 0; off < fw->vcn_size; off += 4) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < 4 && off + k < fw->vcn_size; k++) v |= static_cast<uint32_t>(fw->vcn[off + k]) << (8 * k);
        vramWrite(kRNPspBufVramOffset + off, v);
    }
    const uint64_t stage = kRNVramMcBase + kRNPspBufVramOffset;
    uint32_t args[4] = {static_cast<uint32_t>(stage), static_cast<uint32_t>(stage >> 32), fw->vcn_size, 13u};      // GFX_FW_TYPE_VCN
    uint32_t resp[4] = {};
    const bool fenced = pspSubmit(kRNPspCmdLoadIpFw, args, 4, resp, 4);
    rnPublishOne(out, "psp_fence", fenced);
    rnPublishOne(out, "psp_status", resp[0]);
    rnPublishOne(out, "tmr_lo", resp[2]);
    rnPublishOne(out, "tmr_hi", resp[3]);
    IOLog("RedNavi: VCN firmware to the PSP: fence %d, status 0x%x, at 0x%08x%08x\n", fenced, resp[0], resp[3], resp[2]);
    if (!fenced || resp[0] != 0) { setProperty("vcn-init", out); out->release(); return; }
    if (hasSecondVcn) {   // the same image for instance 1 (GFX_FW_TYPE_VCN1, 58), as Linux loads AMDGPU_UCODE_ID_VCN1 for a second instance
        uint32_t a1[4] = {static_cast<uint32_t>(stage), static_cast<uint32_t>(stage >> 32), fw->vcn_size, 58u}, r1[4] = {};
        const bool f1 = pspSubmit(kRNPspCmdLoadIpFw, a1, 4, r1, 4);
        rnPublishOne(out, "psp1_fence", f1);
        rnPublishOne(out, "psp1_status", r1[0]);
    }

    rnPublishOne(out, "pgfsm_status_powered", R(PGFSM_STATUS));

    // 3. Memory in VRAM: stack (128 KB) and context (512 KB) for cache windows 1 and 2, the shared page of the firmware (non-cache window) and the ring.
    const uint32_t gbAddrCfg = gbAddrConfig();                                 // GFX10_ADDR_CONFIG below: the GC's value, 0x444 on Navi 32, 0x343 on Navi 33
    rnPublishOne(out, "gfx10_addr_config", gbAddrCfg);
    const uint64_t memOff = 0x58000000ull, sharedOff = memOff + 0xA0000, ringOff = memOff + 0xA1000;
    // The VCN's own memory (stack, context, shared page, ring, log) in system memory behind the GART, as Darren's RX 7600 driver keeps it
    // (boot-arg rednavi_vcn_host, default 1; 0 keeps it in VRAM). The PSP's register table stays in VRAM. Offsets stay relative to memOff;
    // vramWrite/vramRead/mcOf below route the memOff window to the host copy.
    const uint64_t kWin = 0xE0000, sramWin = memOff + 0xA2000;
    uint32_t hostArg = 1; bootArg("rednavi_vcn_host", &hostArg, sizeof(hostArg));
    uint8_t *vhost = nullptr; uint64_t vhostVa = 0;
    if (hostArg) {
        const int bo = createHostBo(static_cast<uint32_t>(kWin), false, true, nullptr);
        if (bo >= 0) {
            vhost = static_cast<uint8_t *>(bos[bo].md->getBytesNoCopy()); vhostVa = bos[bo].gpuVa;
            rn_mmhub_prepare_invalidation(&gpu);
            rn_mmhub_flush(&gpu, 0);
        }
    }
    auto inHost = [&](uint64_t off) { return vhost && off >= memOff && off < memOff + kWin && !(off >= sramWin && off < sramWin + 0x1000); };
    auto vramWrite = [&](uint64_t off, uint32_t v) { if (inHost(off)) { *reinterpret_cast<volatile uint32_t *>(vhost + (off - memOff)) = v; __sync_synchronize(); } else this->vramWrite(off, v); };
    auto vramRead = [&](uint64_t off) -> uint32_t { if (inHost(off)) { __sync_synchronize(); return *reinterpret_cast<volatile uint32_t *>(vhost + (off - memOff)); } return this->vramRead(off); };
    auto mcOf = [&](uint64_t off) { return inHost(off) ? vhostVa + (off - memOff) : kRNVramMcBase + off; };
    const uint64_t mem = mcOf(memOff), shared = mcOf(sharedOff), ring = mcOf(ringOff);
    for (uint64_t off = 0; off < 0xA2000; off += 4) vramWrite(memOff + off, 0);
    // amdgpu_vcn4_fw_shared: present_flag_0 = UNIFIED_QUEUE | SMU_DPM_INTERFACE; sq.is_enabled (byte 16) = 1; smu_dpm_interface.smu_interface_type (byte 120) = 0, a dGPU
    // rednavi_vcn_smudpm (default 1, as Linux; 0 made no difference to the IB hang): AMDGPU_VCN_SMU_DPM_INTERFACE_FLAG, the firmware then asks the SMU for its clocks itself
    uint32_t smuDpm = 1; bootArg("rednavi_vcn_smudpm", &smuDpm, sizeof(smuDpm));
    vramWrite(sharedOff + 0, (1u << 2) | (smuDpm ? (1u << 11) : 0u) | (1u << 10));   // UNIFIED_QUEUE | SMU_DPM | FW_LOGGING
    rnPublishOne(out, "smu_dpm_flag", smuDpm != 0);
    vramWrite(sharedOff + 16, 1);
    // The firmware log (amdgpu_vcn_fwlog_init): fw_log at byte 32 of the shared page (is_enabled, addr_lo, addr_hi, size), a 32 KB ring with a
    // 20-byte header (rptr, wptr, buffer_size, header_size, wrapped). Ours sits at memOff + 0xD8000, addressed by its MC address.
    const uint64_t logOff = memOff + 0xD8000, logMc = mcOf(logOff);
    for (uint64_t off = 0; off < 0x8000; off += 4) vramWrite(logOff + off, 0);
    vramWrite(sharedOff + 32, 1); vramWrite(sharedOff + 36, static_cast<uint32_t>(logMc)); vramWrite(sharedOff + 40, static_cast<uint32_t>(logMc >> 32)); vramWrite(sharedOff + 44, 0x8000);
    vramWrite(logOff + 0, 20); vramWrite(logOff + 4, 20); vramWrite(logOff + 8, 0x8000); vramWrite(logOff + 12, 20);

    const uint32_t fwWin = (fw->vcn_size + 8 + 4095) & ~4095u;
    trace("vcn: start");
    if (arg == 2 || arg == 3) {
        // 4. vcn_v4_0_start_dpg_mode, the mode Linux runs this card in, with direct writes (indirect = false): each register goes through UVD_DPG_LMA_DATA and
        // UVD_DPG_LMA_CTL at its internal address (SOC15_DPG_MODE_OFFSET: the AON window at byte 0x1f800 maps to 0x30000, the video window at 0x1fb00 to 0, video first).
        enum : uint32_t { DPG_LMA_CTL = 0x0011, DPG_LMA_DATA = 0x0012 };
        auto internal = [&](uint32_t o) {
            const uint32_t a = ((vb + o) * 4) & 0xFFFFF;
            if (a >= 0x1fb00 && a < 0x1fb00 + 0x2600) return (a - 0x1fb00) >> 2;
            if (a >= 0x1f800 && a < 0x1f800 + 0x600) return (a - 0x1f800 + 0x30000) >> 2;
            if (a >= 0x48300 && a < 0x48300 + 0x2600) return (a - 0x48300) >> 2;             // instance 1 (VCN1_VID_SOC_ADDRESS_3_0)
            if (a >= 0x48000 && a < 0x48000 + 0x600) return (a - 0x48000 + 0x30000) >> 2;     // instance 1 (VCN1_AON_SOC_ADDRESS_3_0)
            return a >> 2;
        };
        // rednavi_vcn=3 is Linux's indirect mode (indirect_sram, the default with PSP loading): the writes are collected as (internal offset, value) pairs in a
        // VRAM table that the PSP applies (amdgpu_vcn_psp_update_sram, LOAD_IP_FW GFX_FW_TYPE_VCN0_RAM); the firmware and stack windows are then left to the PSP.
        const bool ind = arg == 3;
        const uint64_t sramOff = memOff + 0xA2000;
        uint32_t sramBytes = 0;
        auto D = [&](uint32_t o, uint32_t v) {
            if (ind) { vramWrite(sramOff + sramBytes, internal(o)); vramWrite(sramOff + sramBytes + 4, v); sramBytes += 8; }
            else { W(DPG_LMA_DATA, v); W(DPG_LMA_CTL, 1u | (internal(o) << 16)); }
        };
        P(POWER_STATUS, 1, ~0x3u);                                           // anti-hang off
        W(POWER_STATUS, R(POWER_STATUS) | 0x4u | 0x100u);                    // PG_MODE, PG_EN: dynamic power gating
        // clock gating: Linux skips vcn_v4_0_disable_clock_gating_dpg_mode on this card (medium grain clock gating).
        // rednavi_vcn_ungate=1 writes it anyway (every IB hung without it, 2026-12-07): software clock control with every clock on.
        uint32_t ungate = 0; bootArg("rednavi_vcn_ungate", &ungate, sizeof(ungate));
        if (ungate) { D(0x00c2, (1u << 2) | (4u << 6)); D(0x00c1, 0); D(0x00c4, 1); D(0x00c6, 0); }   // UVD_CGC_CTRL, UVD_CGC_GATE, UVD_SUVD_CGC_GATE, UVD_SUVD_CGC_CTRL
        rnPublishOne(out, "ungate", ungate);
        D(VCPU_CNTL, (0xFFu << 20) | 0x200u | 0x10000000u);                  // PRB_TIMEOUT_VAL, CLK_EN, BLK_RST
        D(MASTINT_EN, 0);
        D(LMI_CTRL, 0x100u | 0x200u | 0x4000u | 0x1000u | 0x2000u | 0x200000u | 8u | 0x00100000u);
        D(MPC_CNTL, 0x2u << 3);
        D(MPC_SET_MUXA0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24));
        D(MPC_SET_MUXB0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24));
        D(MPC_SET_MUX, (0u << 0) | (1u << 3) | (2u << 6));
        if (ind) { D(CACHE_BAR_LOW, 0); D(CACHE_BAR_HIGH, 0); D(CACHE_OFFSET0, 0); D(CACHE_SIZE0, 0); D(CACHE1_BAR_LOW, 0); D(CACHE1_BAR_HIGH, 0); }
        else { D(CACHE_BAR_LOW, resp[2]); D(CACHE_BAR_HIGH, resp[3]); D(CACHE_OFFSET0, 0); D(CACHE_SIZE0, fwWin);
               D(CACHE1_BAR_LOW, static_cast<uint32_t>(mem)); D(CACHE1_BAR_HIGH, static_cast<uint32_t>(mem >> 32)); }
        D(CACHE_OFFSET1, 0); D(CACHE_SIZE1, 128u * 1024);
        D(CACHE2_BAR_LOW, static_cast<uint32_t>(mem + 0x20000)); D(CACHE2_BAR_HIGH, static_cast<uint32_t>((mem + 0x20000) >> 32)); D(CACHE_OFFSET2, 0); D(CACHE_SIZE2, 512u * 1024);
        D(NC0_BAR_LOW, static_cast<uint32_t>(shared)); D(NC0_BAR_HIGH, static_cast<uint32_t>(shared >> 32)); D(NONCACHE_OFFSET0, 0); D(NONCACHE_SIZE0, 4096);
        D(GFX10_ADDR_CONFIG, gbAddrCfg);
        D(VCPU_CNTL, (0xFFu << 20) | 0x200u);                                // out of reset
        D(LMI_CTRL2, 0x1fu << 17);                                           // RE_OFLD_MIF_WR_REQ_NUM
        // vcn_v4_0_enable_ras: only with RAS support for VCN, which Linux does not report for this card
        D(MASTINT_EN, 0x2u);
        if (ind) {
            const uint64_t sram = kRNVramMcBase + sramOff;
            uint32_t a2[4] = {static_cast<uint32_t>(sram), static_cast<uint32_t>(sram >> 32), sramBytes, vinst ? 50u : 49u};   // GFX_FW_TYPE_VCN0_RAM / VCN1_RAM
            uint32_t r2[4] = {};
            const bool f2 = pspSubmit(kRNPspCmdLoadIpFw, a2, 4, r2, 4);
            rnPublishOne(out, "sram_bytes", sramBytes);
            rnPublishOne(out, "sram_psp_fence", f2);
            rnPublishOne(out, "sram_psp_status", r2[0]);
            if (!f2 || r2[0] != 0) { setProperty("vcn-init", out); out->release(); return; }
        }
        IOSleep(10);
        rnPublishOne(out, "mode_dpg", 1);
        rnPublishOne(out, "status_boot", R(STATUS));
        rnPublishOne(out, "power_status_boot", R(POWER_STATUS));
    } else {
        // 4. vcn_v4_0_start for one instance, without DPG. Static power gating off with the PG configuration Linux uses when the block supports power gating.
        const uint32_t pg = (1u << 0) | (1u << 2) | (1u << 12) | (2u << 4) | (2u << 6) | (2u << 8) | (2u << 10) | (2u << 14) | (2u << 16) | (2u << 18) | (2u << 20) | (2u << 24) | (2u << 26) | (2u << 28);
        W(PGFSM_CONFIG, pg);
        rnPublishOne(out, "pgfsm_wait_ok", waitFor(PGFSM_STATUS, 0x2A2A8AA0u, 0x3F3FFFFFu, 100));
        rnPublishOne(out, "pgfsm_status", R(PGFSM_STATUS));
        { uint32_t d = R(POWER_STATUS) & ~0x103u; d |= 0x2u | 0x100u; W(POWER_STATUS, d); }
        W(STATUS, R(STATUS) | 0x4u);                                             // UVD_BUSY
        // clock gating: Linux skips vcn_v4_0_disable_clock_gating on this card (medium grain clock gating is supported)
        P(VCPU_CNTL, 0x200u, ~0x200u);                                           // CLK_EN
        P(MASTINT_EN, 0, ~0x2u);                                                 // master interrupt off
        P(LMI_CTRL2, 0, ~0x100u);                                                // STALL_ARB_UMC off
        W(SOFT_RESET, R(SOFT_RESET) & ~(0x4u | 0x2000u));                         // LMI and LMI_UMC out of reset
        W(LMI_CTRL, R(LMI_CTRL) | 0x100u | 0x1000u | 0x2000u | 0x200000u);
        W(MPC_CNTL, (R(MPC_CNTL) & ~0x38u) | (0x2u << 3));
        W(MPC_SET_MUXA0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24));
        W(MPC_SET_MUXB0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24));
        W(MPC_SET_MUX, (0u << 0) | (1u << 3) | (2u << 6));
        // vcn_v4_0_mc_resume: window 0 is the firmware where the PSP put it, 1 the stack, 2 the context, the non-cache window the shared page
        W(CACHE_BAR_LOW, resp[2]); W(CACHE_BAR_HIGH, resp[3]); W(CACHE_OFFSET0, 0); W(CACHE_SIZE0, fwWin);
        W(CACHE1_BAR_LOW, static_cast<uint32_t>(mem)); W(CACHE1_BAR_HIGH, static_cast<uint32_t>(mem >> 32)); W(CACHE_OFFSET1, 0); W(CACHE_SIZE1, 128u * 1024);
        W(CACHE2_BAR_LOW, static_cast<uint32_t>(mem + 0x20000)); W(CACHE2_BAR_HIGH, static_cast<uint32_t>((mem + 0x20000) >> 32)); W(CACHE_OFFSET2, 0); W(CACHE_SIZE2, 512u * 1024);
        W(NC0_BAR_LOW, static_cast<uint32_t>(shared)); W(NC0_BAR_HIGH, static_cast<uint32_t>(shared >> 32)); W(NONCACHE_OFFSET0, 0); W(NONCACHE_SIZE0, 4096);
        W(GFX10_ADDR_CONFIG, gbAddrCfg);                                         // GB_ADDR_CONFIG of this card (what Linux reads)
        P(RB_ARB_CTRL, 0, ~0x8u);                                                // VCPU register access unblocked
        P(VCPU_CNTL, 0, ~0x10000000u);                                           // VCPU out of reset: the firmware boots
        bool up = false; uint32_t tries = 0, st = 0;
        for (; tries < 10 && !up; tries++) {
            for (uint32_t k = 0; k < 100; k++) { st = R(STATUS); if (st & 2) { up = true; break; } IOSleep(10); }
            if (!up) { P(VCPU_CNTL, 0x10000000u, ~0x10000000u); IOSleep(10); P(VCPU_CNTL, 0, ~0x10000000u); IOSleep(10); }
        }
        rnPublishOne(out, "vcpu_up", up);
        rnPublishOne(out, "vcpu_tries", tries);
        rnPublishOne(out, "status_boot", st);
        IOLog("RedNavi: VCN VCPU %s after %u tries, UVD_STATUS 0x%x\n", up ? "up" : "not responding", tries, st);
        if (!up) { setProperty("vcn-init", out); out->release(); return; }
        P(MASTINT_EN, 0x2u, ~0x2u);
        P(STATUS, 0, ~(2u << 1));
    }
    trace("vcn: ring");
    // the unified ring (ring_enc[0]): 4 KB
    W(RB_BASE_LO, static_cast<uint32_t>(ring)); W(RB_BASE_HI, static_cast<uint32_t>(ring >> 32)); W(RB_SIZE, 4096 / 4);
    W(RB_ENABLE, R(RB_ENABLE) & ~0x4u);
    vramWrite(sharedOff + 16, 1u | (1u << 8));                                // sq.queue_mode |= FW_QUEUE_RING_RESET
    W(RB_RPTR, 0); W(RB_WPTR, 0);
    W(RB_WPTR, R(RB_RPTR));
    W(RB_ENABLE, R(RB_ENABLE) | 0x4u);
    vramWrite(sharedOff + 16, 1u);                                            // queue_mode &= ~(RING_RESET | DPG_HOLD_OFF)
    // the doorbell (vcn_v4_0_sw_init, vcn_v4_0_hw_init): ring 0 of instance 0 is dword (AMDGPU_NAVI10_DOORBELL64_VCN0_1 0x188 << 1) + 2; the S2A range starts at 0x310.
    // In DPG mode the block wakes on a doorbell, not on a register write.
    const uint32_t dbIndex = (0x188u << 1) + 2 + 8 * vinst;
    volatile uint32_t *db = nullptr;
    if (doorbellKeep && doorbellKeep->getLength() > (dbIndex + 1) * 4) {
        rnPublishOne(out, "s2a_entry4", rn_vcn_doorbell_range(&gpu, (0x188u << 1) + 8 * vinst, vinst));
        W(0x0072, (dbIndex << 2) | 0x40000000u);                             // VCN_RB1_DB_CTRL: OFFSET, EN
        db = reinterpret_cast<volatile uint32_t *>(doorbellKeep->getVirtualAddress()) + dbIndex;
    }
    rnPublishOne(out, "doorbell", db != nullptr);

    // 5. Ring test: one VCN_ENC_CMD_END, padded with NOPs (0) to the ring's 64-dword alignment, then the write pointer; the read pointer must follow.
    const uint32_t rptr0 = R(RB_RPTR);
    vramWrite(ringOff + rptr0 * 4, 0x1u);
    for (uint32_t i = 1; i < 64; i++) vramWrite(ringOff + (rptr0 + i) * 4, 0);
    if (db) *db = rptr0 + 64; else W(RB_WPTR, rptr0 + 64);
    uint32_t rptr = rptr0, ms = 0;
    for (; ms < 1000; ms++) { rptr = R(RB_RPTR); if (rptr != rptr0) break; IOSleep(1); }
    rnPublishOne(out, "ring_rptr_before", rptr0);
    rnPublishOne(out, "ring_rptr_after", rptr);
    rnPublishOne(out, "ring_ms", ms);
    rnPublishOne(out, "ring_ok", rptr != rptr0);
    rnPublishOne(out, "status_after", R(STATUS));
    IOLog("RedNavi: VCN ring test: rptr 0x%x -> 0x%x after %u ms\n", rptr0, rptr, ms);

    // 6. IB test (amdgpu_vcn_dec_sw_ring_test_ib on the unified queue): a decoder session create message and a destroy message, each in its own page, each sent by
    // an IB with the unified queue header (checksum and engine info, engine 3 = decode) and a decode buffer that points at the message; then FENCE and TRAP.
    // The IBs run in VMID 0, so their addresses are VRAM MC addresses (system aperture). Passes when the fence value lands in VRAM.
    if (rptr != rptr0) {
        const uint64_t fenceOff = memOff + 0xA3000, ibOff = memOff + 0xA4000, msgOff = memOff + 0xA6000;
        // The test area lives in system memory behind the GART, as Linux's IB pool and Darren's driver have it (with VRAM pages, GART or MC
        // addresses alike, every IB hung, 2026-12-07). Offsets below stay relative to memOff; tw/tr reach the host copy.
        const uint32_t gartPages = 0x3E;
        uint64_t gartBase = 0;
        uint8_t *host = nullptr;
        const int hostBo = createHostBo(gartPages * 4096, false, true, nullptr);
        if (hostBo >= 0) {
            host = static_cast<uint8_t *>(bos[hostBo].md->getBytesNoCopy());
            gartBase = bos[hostBo].gpuVa;
            rn_mmhub_prepare_invalidation(&gpu);
            rnPublishOne(out, "ib_mmhub_flush", static_cast<uint32_t>(-rn_mmhub_flush(&gpu, 0)));   // 0 ok
        }
        auto tw = [&](uint64_t off, uint32_t v) { if (host) { *reinterpret_cast<volatile uint32_t *>(host + (off - fenceOff)) = v; __sync_synchronize(); } else vramWrite(off, v); };
        auto tr = [&](uint64_t off) -> uint32_t { __sync_synchronize(); return host ? *reinterpret_cast<volatile uint32_t *>(host + (off - fenceOff)) : vramRead(off); };
        rnPublishOne(out, "ib_gart", gartBase != 0);   // 1: host memory behind the GART
        // GART addresses, now with the MMHUB flushed (without it no fence landed, 2026-12-07)
        auto va = [&](uint64_t off) { return gartBase ? gartBase + (off - fenceOff) : kRNVramMcBase + off; };
        // the messages (amdgpu_vcn_dec_get_create_msg / _destroy_msg, handle 1, 1920x1088)
        const uint32_t create[14] = {0x28, 0x38, 1, 0, 1, 0, 1, 0x28, 0x10, 0, 7, 0, 0x780, 0x440};
        const uint32_t destroy[6] = {0x28, 0x18, 0, 2, 1, 0};
        for (uint32_t i = 0; i < 14; i++) tw(msgOff + i * 4, create[i]);
        for (uint32_t i = 0; i < 6; i++) tw(msgOff + 0x1000 + i * 4, destroy[i]);
        // ibDw is the real length (8 header + 2 + 33 decode buffer = 43, 0x2b in Linux's ring): with trailing zero dwords counted in, the firmware
        // reads them as zero-size packets and the queue hangs (every IB hung that way until 2026-12-07; found in tools/linux_vcn_capture.sh ring dumps)
        const uint32_t ibDw = 43, pack = 33 + 4 + 2;
        for (uint32_t k = 0; k < 2; k++) {
            const uint64_t msg = va(msgOff + k * 0x1000);
            uint32_t ib[72] = {};
            uint32_t n = 0;
            ib[n++] = 0x10; ib[n++] = 0x30000002; n++; ib[n++] = pack;              // single queue checksum (filled below)
            ib[n++] = 0x10; ib[n++] = 0x30000001; ib[n++] = 3; ib[n++] = pack * 4;   // engine info: decode
            ib[n++] = 33 * 4 + 8; ib[n++] = 1;                                     // AMDGPU_VCN_IB_FLAG_DECODE_BUFFER
            ib[n++] = 1;                                                            // valid_buf_flag: AMDGPU_VCN_CMD_FLAG_MSG_BUFFER
            ib[n++] = static_cast<uint32_t>(msg >> 32); ib[n++] = static_cast<uint32_t>(msg);
            uint32_t sum = 0;
            for (uint32_t i = 0; i < pack; i++) sum += ib[4 + i];
            ib[2] = sum;
            for (uint32_t i = 0; i < ibDw; i++) tw(ibOff + k * 0x1000 + i * 4, ib[i]);
        }
        uint32_t w = rptr0 + 64;
        auto put = [&](uint32_t v) { vramWrite(ringOff + (w % 1024) * 4, v); w++; };
        // a fence before, between and after the two IBs (values 1, 2, 3) shows how far the ring got
        const uint64_t fva = va(fenceOff);
        auto fenceCmd = [&](uint32_t v) { put(0x3); put(static_cast<uint32_t>(fva)); put(static_cast<uint32_t>(fva >> 32)); put(v); };   // FENCE; no TRAP: with no interrupt handler the firmware stopped after the first one (Darren's driver emits it only with an IH owner)
        // first an encoder session create (amdgpu_vcn_enc_get_create_msg, handle 1, engine 2), as Linux's unified IB test does before the decode one;
        // its session buffer is 128 KB at encOff
        const uint64_t encOff = memOff + 0xB0000, encIbOff = memOff + 0xA9000;
        for (uint64_t off = 0; off < 0x21000; off += 4) tw(encOff + off, 0);
        {
            const uint64_t sb = va(encOff);
            uint32_t e[24] = {0x10, 0x30000002, 0, 0x11, 0x10, 0x30000001, 2, 0x11 * 4,
                              0x18, 1, 1, static_cast<uint32_t>(sb >> 32), static_cast<uint32_t>(sb), 0,
                              0x14, 2, 0x1c, 0, 0,
                              0x8, 0x08000001, 0, 0, 0};
            uint32_t sum = 0;
            for (uint32_t i = 0; i < 0x11; i++) sum += e[4 + i];
            e[2] = sum;
            for (uint32_t i = 0; i < 24; i++) tw(encIbOff + i * 4, e[i]);
        }
        fenceCmd(1);
        uint32_t encIb = 0; bootArg("rednavi_vcn_enc_ib", &encIb, sizeof(encIb));   // one more IB in the self-test, not needed for decoding
        if (encIb) { const uint64_t ibva = va(encIbOff); put(0x2); put(0); put(static_cast<uint32_t>(ibva)); put(static_cast<uint32_t>(ibva >> 32)); put(21); }   // 8 + 6 + 5 + 2 dwords, 0x15 as in Linux's ring
        fenceCmd(10);
        for (uint32_t k = 0; k < 2; k++) {
            const uint64_t ibva = va(ibOff + k * 0x1000);
            put(0x2); put(0); put(static_cast<uint32_t>(ibva)); put(static_cast<uint32_t>(ibva >> 32)); put(ibDw);   // VCN_ENC_CMD_IB, vmid 0
            fenceCmd(k + 2);
        }
        put(0x1);   // VCN_ENC_CMD_END, as Darren's buildUnifiedJob ends each job
        while (w % 64) put(0);
        if (db) *db = w; else W(RB_WPTR, w);
        uint32_t fence = 0, fms = 0;
        bool regKick = false;
        for (; fms < 2000; fms++) {
            fence = tr(fenceOff); if (fence == 3) break;
            if (fms == 1000 && R(RB_RPTR) == rptr0 + 64) { W(RB_WPTR, w); regKick = true; }   // the doorbell did not wake it: try the register too
            IOSleep(1);
        }
        rnPublishOne(out, "ib_reg_kick", regKick);
        rnPublishOne(out, "ib_fence", fence);
        rnPublishOne(out, "ib_ms", fms);
        rnPublishOne(out, "ib_ok", fence == 3);
        if (fence == 3 && vhost) {   // the queue works: keep it for the user client (RN_SUBMIT_VCN)
            vcnRingCpu = reinterpret_cast<volatile uint32_t *>(vhost + (ringOff - memOff));
            vcnDb = db; vcnWptr = w % 1024; vcnBase = vb;
            rn_vm_mirror_mmhub(&gpu);
            vcnLive = true;
            setProperty("vcn-ready", true);                 // the Metal plug-in registers its video decoder only with this (RedNaviVideo/rn_vt_decoder.m)
        }
        rnPublishOne(out, "ib_rptr", R(RB_RPTR));
        rnPublishOne(out, "ib_status", R(STATUS));
        rnPublishOne(out, "ib_power_status", R(POWER_STATUS));
        rnPublishOne(out, "ib_cgc_gate", R(0x00c1));
        rnPublishOne(out, "ib_cgc_ctrl", R(0x00c2));
        u32 mf[3] = {};
        rn_mmhub_fault(&gpu, mf);
        rnPublishOne(out, "mmhub_fault_status", mf[0]);
        rnPublishOne(out, "mmhub_fault_addr_lo", mf[1]);
        rnPublishOne(out, "mmhub_fault_addr_hi", mf[2]);
        IOLog("RedNavi: VCN IB test: fence %u after %u ms\n", fence, fms);
    }
    {   // what the firmware logged: write pointer and the first 4 KB of the log ring
        const uint64_t logOff = memOff + 0xD8000;
        rnPublishOne(out, "fwlog_wptr", vramRead(logOff + 4));
        static uint32_t logBuf[1024];
        for (uint32_t i = 0; i < 1024; i++) logBuf[i] = vramRead(logOff + i * 4);
        if (OSData *d = OSData::withBytes(logBuf, sizeof(logBuf))) { setProperty("vcn-fwlog", d); d->release(); }
    }
    setProperty("vcn-init", out);
    out->release();
}

// One job on the VCN unified queue, as Linux's ring of vcn_v4_0 has it (tools/linux_vcn_capture.sh): VCN_ENC_CMD_IB with the VMID, the IB's
// address and its real length, VCN_ENC_CMD_FENCE with the sequence number, VCN_ENC_CMD_END, zero NOPs to the next 64 dwords. Linux also writes
// the HDP flush register from the ring before the IB; here the CPU flushes the HDP before the doorbell. No TRAP: nothing handles the interrupt.
int RedNaviProbe::vcnSubmit(uint64_t ibVa, uint32_t ibDwords, uint32_t vmid, uint64_t fenceVa, uint32_t seq) {
    if (!vcnLive) return -ENODEV;
    constexpr uint32_t kMask = 1023, kRbRptr = 0x00ac, kRbWptr = 0x00ad;
    for (uint32_t us = 0;; us += 50) {                                       // a job takes 64 dwords; keep one slot free so that full and empty differ
        const uint32_t rptr = rd((vcnBase + kRbRptr) * 4) & kMask;
        if (((vcnWptr - rptr) & kMask) <= 1024 - 128) break;
        if (us >= 2000000) return -EAGAIN;
        IODelay(50);
    }
    auto put = [&](uint32_t v) { vcnRingCpu[vcnWptr] = v; vcnWptr = (vcnWptr + 1) & kMask; };
    put(0x2); put(vmid); put(static_cast<uint32_t>(ibVa)); put(static_cast<uint32_t>(ibVa >> 32)); put(ibDwords);
    put(0x3); put(static_cast<uint32_t>(fenceVa)); put(static_cast<uint32_t>(fenceVa >> 32)); put(seq);
    put(0x1);
    while (vcnWptr % 64) put(0);
    __sync_synchronize();
    rn_hdp_flush(&gpu);
    if (vcnDb) *vcnDb = vcnWptr; else wr((vcnBase + kRbWptr) * 4, vcnWptr);
    return 0;
}

// First command on the graphics engines (boot-arg rednavi_sdma_test=1, needs the GC firmware and the SMU features enabled so the RLC has
// booted): enable the GC memory hub on VRAM, start SDMA0 on a ring in VRAM and have it write a magic value that the CPU then reads.
// The GPU's interrupt: ack the IH ring (which re-arms the next one) and count it.
void RedNaviProbe::msiHandler(OSObject *owner, IOInterruptEventSource *, int) {
    RedNaviProbe *self = OSDynamicCast(RedNaviProbe, owner);
    if (!self) return;
    self->msiLastWptr = rn_ih_ack(&self->gpu, 4096);
    self->msiCount = self->msiCount + 1;
}

int RedNaviProbe::waitMsi(void *ctx, uint32_t timeoutMs) {
    RedNaviProbe *self = static_cast<RedNaviProbe *>(ctx);
    for (uint32_t ms = 0; ms < timeoutMs && self->msiCount == 0; ms++) IOSleep(1);
    return self->msiCount != 0;
}

// The door from user space (docs/COMPAT.md, "The user client", interface in rn_uapi.h): buffers in host memory that the GPU reaches
// through the GART, a way to hand the compute queue a command buffer, and a fence wait. Every buffer belongs to the connection that
// created it and goes away with it; command buffers and fences must lie inside the connection's own buffers. The caller is still trusted
// with the whole GPU (one shared address space): it needs administrator privilege unless boot-arg rednavi_uc_anyone=1 is set.
// Adaptive GPU fence poll (2042 us of spinning before 1 ms sleeps; `ms` counts only sleeps):
//   0..15: 16 x 2 us (32 us), 16..47: 32 x 5 us (192 us), 48..87: 40 x 15 us (792 us), 88..137: 50 x 25 us (2042 us).
// The ceiling matters: jobs of 1 to 2 ms are common, and at 992 us they slept a whole millisecond or more. Geekbench 7 on the RX 7800 XT: 101000 with 992 us, 110700 with 2042 us.
#define RN_WAIT_SPIN_LIMIT 138u
#define RN_WAIT_STEP(spins, ms) do { \
    if ((spins) < 16)                      { IODelay(2);  (spins)++; } \
    else if ((spins) < 48)                 { IODelay(5);  (spins)++; } \
    else if ((spins) < 88)                 { IODelay(15); (spins)++; } \
    else if ((spins) < RN_WAIT_SPIN_LIMIT) { IODelay(25); (spins)++; } \
    else                                   { IOSleep(1);  (ms)++;    } \
} while (0)

class IOAccelRedNaviClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelRedNaviClient)
    static constexpr uint32_t kMaxHandles = 32768;
    uint32_t stageIdLo {0}, stageIdHi {0};          // the IOSurface the next lease or commit is for (RN_PRESENT_ID_LO / _HI)
    bool flipped {false};                          // this connection flipped the display itself (RN_UC_PRESENT with a surface number)
    bool setDirect {false};                        // this connection set RedNaviProbe::gpuDirect
    bool isCompositor {false};                     // WindowServer connection (scanout / present): may draw from the reserved host-BO cushion
    RedNaviProbe *gpuOwner {nullptr};
    IOLock *lock {nullptr};
    bool closing {false};
    uint32_t waiters {0};
    int *boIdx {nullptr};                          // handle - 1 -> index in the probe's buffer table, -1 for a free handle
    uint32_t boUsed {0};
    struct Map { uint64_t va; uint64_t size; uint32_t handle; bool used; };
    static constexpr uint32_t kMaxMaps = 65536;
    Map *maps {nullptr};                           // what is mapped in this connection's address space
    task_t ownerTask {nullptr};                    // the process that opened the connection (RN_UC_BO_USERPTR wires its memory)
    int space {0};                                 // its address space (RedNaviProbe::vmAlloc); the VMID comes with each submit
    int fenceIdx {-1};                             // the context's fence: a kernel-owned page, the GPU writes the sequence number of each finished submit to its first dword
    uint32_t seqSubmitted {0};                     // the compute queue's counter (bit 31 clear)
    uint32_t gfxSeqSubmitted {0};                  // the graphics queue's: bit 31 set once something was submitted
    uint32_t lostFrom {1}, lostTo {0};             // sequence numbers dropped by the last queue reset (none when lostFrom > lostTo)
    uint32_t gfxLostFrom {1}, gfxLostTo {0};       // the same for the graphics queue (numbers with bit 31 set)
    uint32_t vcnSeqSubmitted {0};                  // the VCN queue's: bits 31 and 30 set
    friend class RedNaviProbe;

    // Synchronisation objects (rn_uapi.h): the binary state and a timeline per object. Work that signals one is attached as a number of this connection's
    // fence and counts as done when the fence has reached it; nothing here is in the kernel's way, it is all evaluated when somebody looks.
    static constexpr uint32_t kMaxPend = 32;
    struct Syncobj {
        bool used, binSignaled;
        uint32_t binSeq;                           // work attached to the binary state (0: none)
        uint64_t tlValue;                          // the timeline, as far as it is known to be done
        struct { uint64_t point; uint32_t seq; } pend[kMaxPend];   // work attached to timeline points, of one queue in the order of its numbers
        uint32_t npend;
    };
    static constexpr uint32_t kMaxSync = 512;
    Syncobj *sync {nullptr};

    // GPU time of this connection, for Activity Monitor, which reads "accumulatedGPUTime" and "lastSubmittedTime" (nanoseconds) from the user clients under the accelerator, as
    // the Intel accelerator publishes them. Every job gets a pair of GPU timestamps in the fence page (from byte kTsOff, kTsSlots slots per queue, picked by sequence number).
    // A finished pair is added at the next submit or wait; a slot taken again before that is not counted. All under the queue lock.
    static constexpr uint32_t kTsOff = 0x100, kTsSlots = 64;
    uint32_t tsSeq[2][kTsSlots] {};                // the sequence number whose pair is still to be added, 0: none
    uint64_t gpuBusyNs {0}, lastSubmitNs {0}, gpuPublishedNs {0}, gpuPushedNs {0};
    void harvestGpuTime() {
        if (fenceIdx < 0) return;
        const uint8_t *page = static_cast<const uint8_t *>(gpuOwner->bos[fenceIdx].md->getBytesNoCopy());
        for (uint32_t ring = 0; ring < 2; ring++)
            for (uint32_t i = 0; i < kTsSlots; i++) {
                if (!tsSeq[ring][i] || !reached(tsSeq[ring][i])) continue;
                tsSeq[ring][i] = 0;
                const volatile uint64_t *ts = reinterpret_cast<const volatile uint64_t *>(page + kTsOff + (ring * kTsSlots + i) * 16);
                const uint64_t from = ts[0], to = ts[1];
                if (from && to > from && (to - from) < 20000000000ull / RN_GPU_TICK_NS) {
                    gpuBusyNs += (to - from) * RN_GPU_TICK_NS;
                    OSAddAtomic64(static_cast<SInt64>((to - from) * RN_GPU_TICK_NS), &gpuOwner->gpuBusyTotalNs);
                }
            }
        const uint64_t now = uptimeNs();
        if (now - gpuPublishedNs < 100000000ull) return;                     // the registry is not written more than ten times a second
        gpuPublishedNs = now;
        setProperty("accumulatedGPUTime", gpuBusyNs, 64);
        setProperty("lastSubmittedTime", lastSubmitNs, 64);
        pushGpuTime();
    }
    // Activity Monitor does not look at this client: SafeEjectGPU takes the time only from a client of the accelerator that is an IOAccelSubmitter2. The Metal plug-in opens a 2D
    // context in each process for that; what this connection has used since the last call is added to the first one with the same creator.
    void pushGpuTime() {
        IOService *accel = getProvider();
        OSObject *mine = copyProperty("IOUserClientCreator");
        OSIterator *it = accel && mine ? accel->getClientIterator() : nullptr;
        while (OSObject *o = it ? it->getNextObject() : nullptr) {
            IOService *s = OSDynamicCast(IOService, o);
            if (!s || strcmp(s->getMetaClass()->getClassName(), "RedNavi2DContext2")) continue;
            OSObject *creator = s->copyProperty("IOUserClientCreator");
            const bool same = creator && creator->isEqualTo(mine);
            OSSafeReleaseNULL(creator);
            if (!same) continue;
            OSObject *had = s->copyProperty("accumulatedGPUTime");
            const OSNumber *n = OSDynamicCast(OSNumber, had);
            s->setProperty("accumulatedGPUTime", (n ? n->unsigned64BitValue() : 0) + (gpuBusyNs - gpuPushedNs), 64);
            s->setProperty("lastSubmittedTime", lastSubmitNs, 64);
            gpuPushedNs = gpuBusyNs;
            OSSafeReleaseNULL(had);
            break;
        }
        OSSafeReleaseNULL(it);
        OSSafeReleaseNULL(mine);
    }

    // The buffer behind a handle, or -1.
    int boOf(uint32_t handle) const {
        if (handle == 0 || handle > kMaxHandles) return -1;
        return boIdx[handle - 1];
    }
    // A program's address of `size` bytes as the 48 bits the page table is built over: the lower half as it is, the upper half only in canonical form (bits 63:47 all
    // set) with the high bits dropped, as Linux does in the GEM_VA ioctl (AMDGPU_GMC_HOLE_MASK). A range does not cross the hole: it stays in its half.
    static bool canonical(uint64_t va, uint64_t size, uint64_t *out) {
        if (va < (1ull << 47)) {
            if (size > (1ull << 47) - va) return false;
            *out = va;
            return true;
        }
        if (va < 0xffff800000000000ull || size > ~va + 1) return false;
        *out = va & 0x0000FFFFFFFFFFFFull;
        return true;
    }
    // Is [va, va + len) inside one mapping of this connection's address space?
    bool inMap(uint64_t va, uint64_t len) const {
        for (uint32_t i = 0; i < kMaxMaps; i++) {
            if (!maps[i].used) continue;
            if (va >= maps[i].va && len <= maps[i].size && va - maps[i].va <= maps[i].size - len) return true;
        }
        return false;
    }
    void unmapSlot(uint32_t i) {
        gpuOwner->vmUnmap(space, maps[i].va / 4096, static_cast<uint32_t>(maps[i].size / 4096));
        maps[i].used = false;
    }
    void freeAll() {
        // A program that goes away while it draws leaves jobs on the shared queues. They must finish before their pages, the fence page and the VMID are released. The VCN does not
        // survive losing the pages of a running job and has no reset here: every later decode hung until the next boot (2026-12-23, after 11 kills). The graphics queue hung
        // with a VM fault on an RX 7800 XT when 8 programs were killed while they drew and computed, and its reset failed; with this wait 1600 kills passed (2026-12-24,
        // tools/rn_kill_test.sh). An RX 7700 XT hung the same way when four drawing browser windows closed at once: not yet tested there with the wait.
        // A job takes a few ms, but other programs' jobs can be ahead of it in the ring.
        // A job of its own that does not end is dropped by a reset after 2 s, before the pages go: releasing them under a running shader ended in a VM fault and a dead queue.
        uint32_t ms = 0;
        auto shared = [this] { return (seqSubmitted && !reached(seqSubmitted)) || (gfxSeqSubmitted && !reached(gfxSeqSubmitted)); };
        while (!idle() && (ms < 2000 || (shared() && ms < 30000))) {
            IOSleep(1);
            if (++ms % 100) continue;
            IOLockLock(gpuOwner->queueLock);
            for (int q = 0; q < 2; q++) { gpuOwner->checkHang(q == 1, 2000, space); gpuOwner->checkHang(q == 1, gpuOwner->hangMs); }
            IOLockUnlock(gpuOwner->queueLock);
        }
        if (!idle()) gpuOwner->bootMark("client closed, job still running");
        if (!idle()) IOLog("RedNavi: a job was still running when its program closed (compute %d, graphics %d, video %d)\n", seqSubmitted && !reached(seqSubmitted),
                              gfxSeqSubmitted && !reached(gfxSeqSubmitted), vcnSeqSubmitted && !reached(vcnSeqSubmitted));
        for (uint32_t i = 0; i < kMaxMaps; i++) if (maps[i].used) unmapSlot(i);   // the GPU must not reach a page after it is released
        if (space > 0) {
            IOLockLock(gpuOwner->queueLock);
            for (auto &q : gpuOwner->jobs) for (auto &job : q) if (job.space == space) job.space = 0;   // the number of the space goes to another program
            if (gpuOwner->vmClient[space] == this) gpuOwner->vmClient[space] = nullptr;    // a reset must not look at this connection while its fence page goes away
            IOLockUnlock(gpuOwner->queueLock);
            gpuOwner->vmFree(space);
            space = 0;
        }
        for (uint32_t i = 0; i < kMaxHandles; i++)
            if (boIdx[i] >= 0) { gpuOwner->destroyBo(boIdx[i]); boIdx[i] = -1; }
        boUsed = 0;
        if (fenceIdx >= 0) { gpuOwner->destroyBo(fenceIdx); fenceIdx = -1; }
    }
    uint32_t fenceNow() const {
        return *reinterpret_cast<volatile uint32_t *>(gpuOwner->bos[fenceIdx].md->getBytesNoCopy());
    }
    // Copies up to count dwords from an address of this connection's space (for recordGfxHang): how many were readable.
    uint32_t readVa(uint64_t va, uint32_t count, uint32_t *out) {
        if (!lock || !IOLockTryLock(lock)) return 0;
        uint32_t n = 0;
        if (!closing && gpuOwner && maps && boIdx) {
            for (uint32_t i = 0; i < kMaxMaps; i++) {
                if (!maps[i].used || va < maps[i].va || va >= maps[i].va + maps[i].size) continue;
                const int idx = boOf(maps[i].handle);
                if (idx < 0) break;
                const uint64_t off = va - maps[i].va;
                IOLockLock(gpuOwner->boLock);
                const auto &b = gpuOwner->bos[idx];
                for (; b.size && !b.dying && n < count && off + n * 4ull + 4 <= b.size; n++) {
                    if (b.dom) out[n] = rn_vram_rd32(&gpuOwner->gpu, b.vramOff + off + n * 4ull);
                    else if (b.md && b.md->getBytesNoCopy()) out[n] = *reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(b.md->getBytesNoCopy()) + off + n * 4ull);
                    else break;
                }
                IOLockUnlock(gpuOwner->boLock);
                break;
            }
        }
        IOLockUnlock(lock);
        return n;
    }
    // Sequence numbers are 31-bit counters (bit 31 names the queue) compared modulo 2^31 against the fence of their queue.
    uint32_t fenceWord(uint32_t ring) const {
        return *reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(gpuOwner->bos[fenceIdx].md->getBytesNoCopy()) + ring * 8);
    }
    // Nothing submitted by this connection is still in a queue (a VMID bound to its space may be taken over).
    bool idle() const {
        return shadersIdle() && (fenceIdx < 0 || !vcnSeqSubmitted || reached(vcnSeqSubmitted));
    }
    bool shadersIdle() const {      // the same without the video engine
        return fenceIdx < 0 || ((!seqSubmitted || reached(seqSubmitted)) && (!gfxSeqSubmitted || reached(gfxSeqSubmitted)));
    }
    // Compute numbers have 31 bits; graphics and VCN numbers 30 (their top two bits name the queue). A fence that never got a number of its
    // queue (0) must not count as ahead of the first one: with a 31-bit compare, 0 passed for 0xc0000001.
    static bool seqDone(uint32_t fenceValue, uint32_t seq) {
        if (!(seq >> 31)) return ((fenceValue - seq) & 0x7fffffffu) < 0x40000000u;
        return (fenceValue >> 30) == (seq >> 30) && ((fenceValue - seq) & 0x3fffffffu) < 0x20000000u;
    }
    // bit 31 clear: compute; 10: graphics; 11: the VCN (fence at dword 4)
    static uint32_t ringOf(uint32_t seq) { return seq >> 31 ? ((seq >> 30) & 1 ? 2 : 1) : 0; }
    bool reached(uint32_t seq) const { return seqDone(fenceWord(ringOf(seq)), seq); }
    Syncobj *findSync(uint32_t h) { return (h == 0 || h > kMaxSync || !sync[h - 1].used) ? nullptr : &sync[h - 1]; }
    // The timeline value: the highest point whose work is done. Done work leaves the pending list.
    uint64_t tlNow(Syncobj &s) {
        uint64_t v = s.tlValue;
        uint32_t keep = 0;
        for (uint32_t i = 0; i < s.npend; i++) {
            if (reached(s.pend[i].seq)) { if (s.pend[i].point > v) v = s.pend[i].point; }
            else s.pend[keep++] = s.pend[i];
        }
        s.npend = keep;
        s.tlValue = v;
        return v;
    }
    bool binDone(Syncobj &s) {
        if (s.binSignaled) return true;
        if (s.binSeq && reached(s.binSeq)) { s.binSignaled = true; s.binSeq = 0; return true; }
        return false;
    }
    bool isDone(Syncobj &s, uint64_t point) { return point == 0 ? binDone(s) : tlNow(s) >= point; }
    // Is there work attached for this point, or has it been done?
    bool isAttached(Syncobj &s, uint64_t point) {
        if (isDone(s, point)) return true;
        if (point == 0) return s.binSeq != 0;
        for (uint32_t i = 0; i < s.npend; i++) if (s.pend[i].point >= point) return true;
        return false;
    }
    // More work than the list holds is not refused: the driver takes a refused job for a lost card. metal2vulkan's runtime signals one timeline from every queue of the program, three
    // jobs each: with a list of 8 (until 2026-12-26) four busy queues were enough, and WindowServer lost its device seconds after the boot. The newest entry of the same queue takes
    // the point over instead, which then signals with the later of the two jobs: late, never early.
    bool canAttach(Syncobj &s, uint64_t point, uint32_t seqRing) {
        if (point == 0) return true;
        tlNow(s);
        return s.npend < kMaxPend || lastOfRing(s, seqRing) < kMaxPend;
    }
    static uint32_t lastOfRing(const Syncobj &s, uint32_t ring) {
        for (uint32_t i = s.npend; i-- > 0;) if (ringOf(s.pend[i].seq) == ring) return i;
        return kMaxPend;
    }
    void attachWork(Syncobj &s, uint64_t point, uint32_t seq) {
        if (point == 0) { s.binSignaled = false; s.binSeq = seq; return; }
        if (s.npend < kMaxPend) { s.pend[s.npend].point = point; s.pend[s.npend].seq = seq; s.npend++; return; }
        const uint32_t i = lastOfRing(s, ringOf(seq));
        if (i == kMaxPend) return;                                        // canAttach was asked first
        if (point > s.pend[i].point) s.pend[i].point = point;
        s.pend[i].seq = seq;
    }
    void signalNow(Syncobj &s, uint64_t point) {
        if (point == 0) { s.binSignaled = true; s.binSeq = 0; }
        else if (point > s.tlValue) s.tlValue = point;
    }
    // INFO queries (DRM_AMDGPU_INFO), answered in the caller's buffer, min(size, what the query returns) bytes as Linux does. The device info, the IP info and
    // the firmware versions are what the Linux kernel answered on this card (the drm_info of its row in RedNavi/asic.cpp, tools/linux_amdgpu_info_raw.py), with the one thing the
    // kext does differently: it submits to one compute queue only. What it cannot say yet is refused (kIOReturnUnsupported): the timestamp, the sensors, the video
    // and user-queue queries.
    static void putOut(void *out, uint32_t outSize, const void *v, size_t n) { memcpy(out, v, n < outSize ? n : outSize); }
    IOReturn infoQuery(const drm_amdgpu_info *r, void *out, uint32_t outSize) {
        memset(out, 0, outSize);
        const struct rn_drm_info *li = gpuOwner->asic ? gpuOwner->asic->drm_info : nullptr;
        if (!li) return kIOReturnUnsupported;                                // a card outside the ASIC table: nothing to answer with
        const uint64_t gttTotal = gpuOwner->boBudget, gttUsed = gpuOwner->boBytes;      // the host memory that can be wired for buffers, and what is
        switch (r->query) {
        case AMDGPU_INFO_ACCEL_WORKING: { const uint32_t v = 1; putOut(out, outSize, &v, sizeof(v)); return kIOReturnSuccess; }
        case AMDGPU_INFO_DEV_INFO: {                                         // the board's own answer where it differs from the ASIC's (compute units, clocks)
            const struct rn_asic_board *bd = gpuOwner->board;
            if (bd && bd->dev_info) putOut(out, outSize, bd->dev_info, bd->dev_info_size);
            else putOut(out, outSize, li->dev_info, li->dev_info_size);
            return kIOReturnSuccess;
        }
        case AMDGPU_INFO_HW_IP_COUNT: {                                      // only what the kext can submit to: one compute queue (Linux says 4 compute, 1 graphics, 2 SDMA)
            const uint32_t v = r->query_hw_ip.type == AMDGPU_HW_IP_COMPUTE ? 1 : (r->query_hw_ip.type == AMDGPU_HW_IP_GFX && gpuOwner->gfxQueueOk) ? 1
                             : (r->query_hw_ip.type == AMDGPU_HW_IP_VCN_ENC && gpuOwner->vcnLive) ? 1 : 0;   // the VCN unified queue answers as VCN_ENC, as on Linux
            putOut(out, outSize, &v, sizeof(v));
            return kIOReturnSuccess;
        }
        case AMDGPU_INFO_HW_IP_INFO: {
            uint8_t ip[sizeof(li->hw_ip_info[0])];
            memset(ip, 0, sizeof(ip));
            if (r->query_hw_ip.type == AMDGPU_HW_IP_COMPUTE && r->query_hw_ip.ip_instance == 0) {
                memcpy(ip, li->hw_ip_info[AMDGPU_HW_IP_COMPUTE], sizeof(ip));
                reinterpret_cast<drm_amdgpu_info_hw_ip *>(ip)->available_rings = 1;       // Linux: 0xf, four compute rings
            }
            if (r->query_hw_ip.type == AMDGPU_HW_IP_GFX && r->query_hw_ip.ip_instance == 0 && gpuOwner->gfxQueueOk) {
                memcpy(ip, li->hw_ip_info[AMDGPU_HW_IP_GFX], sizeof(ip));                 // one graphics ring, as Linux (available_rings 1)
            }
            if (r->query_hw_ip.type == AMDGPU_HW_IP_VCN_ENC && r->query_hw_ip.ip_instance == 0 && gpuOwner->vcnLive) {
                memcpy(ip, li->hw_ip_info[AMDGPU_HW_IP_VCN_ENC], sizeof(ip));             // VCN 4.0, one unified ring (Linux answered the same)
            }
            putOut(out, outSize, ip, sizeof(ip));
            return kIOReturnSuccess;
        }
        case AMDGPU_INFO_FW_VERSION: {
            for (uint32_t i = 0; i < li->fw_count; i++) {
                if (li->fw[i].type != r->query_fw.fw_type) continue;
                drm_amdgpu_info_firmware f;
                f.ver = li->fw[i].version;
                f.feature = li->fw[i].feature;
                putOut(out, outSize, &f, sizeof(f));
                return kIOReturnSuccess;
            }
            return kIOReturnBadArgument;                                     // a firmware this chip does not have: -EINVAL
        }
        case AMDGPU_INFO_READ_MMR_REG: {                                     // what RADV reads for the gpu info: GB_ADDR_CONFIG (GC base 0 + 0x13de = 0x263e)
            if (r->read_mmr_reg.dword_offset != 0x263e || r->read_mmr_reg.count != 1) return kIOReturnUnsupported;
            const uint32_t v = gpuOwner->gbAddrConfig();                    // the live register, else the value of the GC version
            gpuOwner->setProperty("gb-addr-config", v, 32);
            putOut(out, outSize, &v, sizeof(v));
            return kIOReturnSuccess;
        }
        case AMDGPU_INFO_GPUVM_FAULT: {                                      // struct drm_amdgpu_info_gpuvm_fault: the address (a 4 KB page number in the registers), the status, the hub
            u32 dg[11];
            rn_compute_diag(&gpuOwner->gpu, dg);
            struct { uint64_t addr; uint32_t status; uint32_t vmhub; } f = {(static_cast<uint64_t>(dg[5]) << 12) | (static_cast<uint64_t>(dg[6]) << 44), dg[4], 0};
            putOut(out, outSize, &f, sizeof(f));
            return kIOReturnSuccess;
        }
        case AMDGPU_INFO_MEMORY: {
            drm_amdgpu_memory_info m;
            memset(&m, 0, sizeof(m));
            const uint64_t devTotal = gpuOwner->devPool.totalPages * 4096, visTotal = gpuOwner->visPool.totalPages * 4096;
            const uint64_t devUsed = devTotal - gpuOwner->devPool.freePages * 4096, visUsed = visTotal - gpuOwner->visPool.freePages * 4096;
            m.vram.total_heap_size = devTotal + visTotal; m.vram.usable_heap_size = devTotal + visTotal; m.vram.heap_usage = devUsed + visUsed; m.vram.max_allocation = RedNaviProbe::kBoMaxBytes;
            m.cpu_accessible_vram.total_heap_size = visTotal; m.cpu_accessible_vram.usable_heap_size = visTotal; m.cpu_accessible_vram.heap_usage = visUsed; m.cpu_accessible_vram.max_allocation = RedNaviProbe::kBoMaxBytes;
            m.gtt.total_heap_size = gttTotal; m.gtt.usable_heap_size = gttTotal; m.gtt.heap_usage = gttUsed; m.gtt.max_allocation = RedNaviProbe::kBoMaxBytes;
            putOut(out, outSize, &m, sizeof(m));
            return kIOReturnSuccess;
        }
        case AMDGPU_INFO_VRAM_GTT: {
            drm_amdgpu_info_vram_gtt g;
            g.vram_size = gpuOwner->devPool.totalPages * 4096 + gpuOwner->visPool.totalPages * 4096; g.vram_cpu_accessible_size = gpuOwner->visPool.totalPages * 4096; g.gtt_size = gttTotal;
            putOut(out, outSize, &g, sizeof(g));
            return kIOReturnSuccess;
        }
        case AMDGPU_INFO_VRAM_USAGE: case AMDGPU_INFO_VIS_VRAM_USAGE: {
            const VramPool &p = r->query == AMDGPU_INFO_VIS_VRAM_USAGE ? gpuOwner->visPool : gpuOwner->devPool;
            const uint64_t v = r->query == AMDGPU_INFO_VIS_VRAM_USAGE ? (p.totalPages - p.freePages) * 4096
                                                                      : (gpuOwner->devPool.totalPages - gpuOwner->devPool.freePages + gpuOwner->visPool.totalPages - gpuOwner->visPool.freePages) * 4096;
            putOut(out, outSize, &v, sizeof(v));
            return kIOReturnSuccess;
        }
        case AMDGPU_INFO_NUM_BYTES_MOVED: case AMDGPU_INFO_NUM_EVICTIONS: case AMDGPU_INFO_NUM_VRAM_CPU_PAGE_FAULTS: {
            const uint64_t v = 0;
            putOut(out, outSize, &v, sizeof(v));
            return kIOReturnSuccess;
        }
        case AMDGPU_INFO_GTT_USAGE: putOut(out, outSize, &gttUsed, sizeof(gttUsed)); return kIOReturnSuccess;
        case AMDGPU_INFO_VIDEO_CAPS: {                                       // the codecs of VCN 4.0.0 instance 0 (soc21.c, vcn_4_0_0_video_codecs_*_array_vcn0); the same table is answered for Navi 33's VCN 4.0.4 (unverified)
            if (!gpuOwner->vcnLive) return kIOReturnUnsupported;
            struct Codec { uint32_t idx, w, h, level; };
            static const Codec dec[] = {{AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC, 4096, 4096, 52}, {AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC, 8192, 4352, 186},
                                        {AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_JPEG, 16384, 16384, 0}, {AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_VP9, 8192, 4352, 0},
                                        {AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1, 8192, 4352, 0}};
            static const Codec enc[] = {{AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC, 4096, 4096, 0}, {AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC, 8192, 4352, 0},
                                        {AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1, 8192, 4352, 0}};
            const uint32_t type = r->video_cap.type;
            if (type > 1) return kIOReturnBadArgument;                       // AMDGPU_INFO_VIDEO_CAPS_DECODE 0, _ENCODE 1
            uint32_t caps[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_COUNT][6];          // drm_amdgpu_info_video_codec_info: valid, max_width, max_height, max_pixels_per_frame, max_level, pad
            memset(caps, 0, sizeof(caps));
            const Codec *t = type ? enc : dec;
            const uint32_t n = type ? 3 : 5;
            for (uint32_t i = 0; i < n; i++) { uint32_t *c = caps[t[i].idx]; c[0] = 1; c[1] = t[i].w; c[2] = t[i].h; c[3] = t[i].w * t[i].h; c[4] = t[i].level; }
            putOut(out, outSize, caps, sizeof(caps));
            return kIOReturnSuccess;
        }
        case AMDGPU_INFO_MAX_IBS: {                                          // IBs per submit, one value per IP type: a submit of the kext takes one IB (Linux: 192, 125, 49, ...)
            uint32_t v[16];
            const uint32_t nIbs = li->max_ibs_count < 16 ? li->max_ibs_count : 16;
            for (uint32_t i = 0; i < nIbs; i++) v[i] = (i == AMDGPU_HW_IP_COMPUTE || (i == AMDGPU_HW_IP_GFX && gpuOwner->gfxQueueOk) || (i == AMDGPU_HW_IP_VCN_ENC && gpuOwner->vcnLive)) ? 1 : 0;
            putOut(out, outSize, v, nIbs * sizeof(v[0]));
            return kIOReturnSuccess;
        }
        default:
            return kIOReturnUnsupported;
        }
    }

    static bool pendingSeqFor(const Syncobj &s, uint64_t point, uint32_t *outSeq) {
        if (point == 0) {
            if (s.binSeq == 0) return false;
            *outSeq = s.binSeq;
            return true;
        }
        uint64_t bestPt = ~0ull;
        uint32_t bestSeq = 0;
        for (uint32_t i = 0; i < s.npend; i++) {
            if (s.pend[i].point >= point && s.pend[i].point <= bestPt) {
                bestPt = s.pend[i].point;
                bestSeq = s.pend[i].seq;
            }
        }
        if (bestPt == ~0ull) return false;
        *outSeq = bestSeq;
        return true;
    }

    // Unlocked micro-poll of the wired fence page: while waiters > 0, clientClose() blocks before freeAll()
    // can release bos[fenceIdx], cutting IOLock contention between wait and submit threads.
    void waitFenceStep(bool haveSeq, uint32_t waitSeq, uint32_t &spins, uint32_t &ms) {
        const uint8_t *const fenceBase = (haveSeq && fenceIdx >= 0 && gpuOwner && gpuOwner->bos[fenceIdx].md)
            ? static_cast<const uint8_t *>(gpuOwner->bos[fenceIdx].md->getBytesNoCopy())
            : nullptr;
        waiters++;
        IOLockUnlock(lock);
        if (fenceBase && spins < RN_WAIT_SPIN_LIMIT) {
            const volatile uint32_t *const fw = reinterpret_cast<const volatile uint32_t *>(fenceBase + ringOf(waitSeq) * 8);
            for (uint32_t k = 0; k < 8 && spins < RN_WAIT_SPIN_LIMIT; ++k) {
                RN_WAIT_STEP(spins, ms);
                if (__atomic_load_n(&closing, __ATOMIC_ACQUIRE) ||
                    !__atomic_load_n(&gpuOwner->gpuLive, __ATOMIC_ACQUIRE) ||
                    seqDone(*fw, waitSeq)) break;
            }
        } else {
            RN_WAIT_STEP(spins, ms);
        }
        IOLockLock(lock);
        waiters--;
    }

    // Waits for one (object, point): until work is attached (when `forSubmit`, else an object nothing was ever attached to is an error), then until it is done.
    IOReturn syncWaitOne(uint32_t handle, uint64_t point, uint32_t timeoutMs, bool forSubmit, bool availableOnly) {
        uint32_t ms = 0, spins = 0;
        for (;;) {
            if (closing || !gpuOwner || !gpuOwner->gpuLive || fenceIdx < 0) return kIOReturnNotOpen;
            Syncobj *sp = findSync(handle);
            if (!sp) return kIOReturnBadArgument;
            if (availableOnly ? isAttached(*sp, point) : isDone(*sp, point)) return kIOReturnSuccess;
            if (!forSubmit && !isAttached(*sp, point)) return kIOReturnBadArgument;
            if (ms >= timeoutMs) return kIOReturnTimeout;
            uint32_t waitSeq = 0;
            const bool haveSeq = !availableOnly && pendingSeqFor(*sp, point, &waitSeq);
            waitFenceStep(haveSeq, waitSeq, spins, ms);
        }
    }

public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        gpuOwner = OSDynamicCast(RedNaviProbe, provider);
        lock = IOLockAlloc();
        boIdx = static_cast<int *>(IOMalloc(sizeof(int) * kMaxHandles));
        maps = static_cast<Map *>(IOMalloc(sizeof(Map) * kMaxMaps));
        sync = static_cast<Syncobj *>(IOMalloc(sizeof(Syncobj) * kMaxSync));
        if (!boIdx || !maps || !sync) return false;
        for (uint32_t i = 0; i < kMaxHandles; i++) boIdx[i] = -1;
        if (!gpuOwner || !lock) return false;
        memset(maps, 0, sizeof(Map) * kMaxMaps);
        memset(sync, 0, sizeof(Syncobj) * kMaxSync);
        space = gpuOwner->vmAlloc();
        if (space < 0) { space = 0; return false; }    // kVmSpaces connections are open
        fenceIdx = gpuOwner->createHostBo(4096);
        if (fenceIdx < 0) return false;
        IOLockLock(gpuOwner->queueLock);
        gpuOwner->vmClient[space] = this;
        IOLockUnlock(gpuOwner->queueLock);
        return IOUserClient::start(provider);
    }
    void free() APPLE_KEXT_OVERRIDE {
        if (lock && gpuOwner && boIdx && maps) freeAll();                // normally clientClose did it already
        if (lock) { IOLockFree(lock); lock = nullptr; }
        if (boIdx) { IOFree(boIdx, sizeof(int) * kMaxHandles); boIdx = nullptr; }
        if (maps) { IOFree(maps, sizeof(Map) * kMaxMaps); maps = nullptr; }
        if (sync) { IOFree(sync, sizeof(Syncobj) * kMaxSync); sync = nullptr; }
        IOUserClient::free();
    }
    IOReturn clientClose() APPLE_KEXT_OVERRIDE {
        if (lock && gpuOwner) {
            IOLockLock(lock);
            __atomic_store_n(&closing, true, __ATOMIC_RELEASE);
            while (waiters > 0) { IOLockUnlock(lock); IOSleep(1); IOLockLock(lock); }
            freeAll();                                  // the PTEs go invalid before the pages are released, so a late GPU access faults instead of corrupting memory
            IOLockUnlock(lock);
            const bool plugin = setDirect;
            if (setDirect) { gpuOwner->gpuDirect = 0; setDirect = false; gpuOwner->stagedQuarantine = false; }       // the plug-in is gone: the display pipe copies surfaces again
            // The plug-in, or a program that flipped to its own surface, went away: the desktop's surface is shown again. Not for any other program: surface 0 is one of the staged
            // ones, with an old frame, or the other screen's.
            if ((plugin || flipped) && gpuOwner->modeLock) {
                StageLock guard(gpuOwner->modeLock);
                if (plugin) rn_stage::drop(gpuOwner->stage);
                for (uint32_t i = 0; i < rn_stage::head_max; i++) {
                    const rn_stage::Head &h = gpuOwner->stage.heads[i];
                    if (h.on && h.front != rn_stage::home(i) && (plugin || !gpuOwner->stage.heads[1].on)) gpuOwner->present(rn_stage::home(i), false, i);
                }
                flipped = false;
            }
            if (gpuOwner->p1FrontSurface != 0) gpuOwner->presentPipe1(0, false);
        }
        if (!isInactive()) terminate();
        return kIOReturnSuccess;
    }

    // The buffer with handle `type` as the memory to map into the caller (IOConnectMapMemory64 with that type).
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE {
        if (!gpuOwner || !lock) return kIOReturnBadArgument;
        IOLockLock(lock);
        const int idx = boOf(type);
        IOMemoryDescriptor *md = idx < 0 ? nullptr : gpuOwner->bos[idx].dom ? gpuOwner->bos[idx].vmd : static_cast<IOMemoryDescriptor *>(gpuOwner->bos[idx].md);
        const bool vis = idx >= 0 && gpuOwner->bos[idx].dom == RN_BO_VRAM_VISIBLE;
        if (md) md->retain();
        IOLockUnlock(lock);
        if (!md) return kIOReturnBadArgument;                     // not a buffer, or a device-local one: no CPU mapping
        *options = vis ? kIOMapWriteCombineCache : 0;
        *memory = md;
        return kIOReturnSuccess;
    }

    // Exact struct sizes in and out, see rn_uapi.h.
    static bool sized(const IOExternalMethodArguments *a, size_t in, size_t out) {
        return a->structureInputSize == in && a->structureOutputSize == out && (!in || a->structureInput) && (!out || a->structureOutput) &&
               a->scalarInputCount == 0 && a->scalarOutputCount == 0;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE {
        if (!gpuOwner || !args || !lock) return kIOReturnBadArgument;
        IOLockLock(lock);
        if (closing) { IOLockUnlock(lock); return kIOReturnNotOpen; }
        IOReturn rc = kIOReturnBadArgument;
        switch (selector) {
        case RN_UC_INFO:
            if (sized(args, 0, sizeof(rn_uc_info))) {
                rn_uc_info *o = static_cast<rn_uc_info *>(args->structureOutput);
                memset(o, 0, sizeof(*o));
                o->version = RN_UAPI_VERSION;
                o->doorbell_mapped = gpuOwner->doorbellKeep != nullptr;
                o->gart_base = 0x2000000000ull;
                o->gart_bytes = gpuOwner->boBudget;                // no longer a window: the host memory the kext may wire for buffers
                o->max_bo_bytes = RedNaviProbe::kBoMaxBytes;
                o->bo_count = boUsed;
                o->bo_limit = kMaxHandles;
                o->vm_va_start = RedNaviProbe::kVmMin;
                o->vm_va_bytes = (1ull << 47) - RedNaviProbe::kVmMin;                // the lower half; the upper half is 0xffff800000000000 up to 2^64 - 4 MB
                o->vmid = static_cast<uint32_t>(space);          // the address space; the VMID changes from submit to submit
                o->va_map_limit = kMaxMaps;
                o->gfx_queue = gpuOwner->gfxQueueOk ? RN_GFX_QUEUE_MAPPED | RN_GFX_QUEUE_GANG : 0;
                if (gpuOwner->fbReady) { o->fb_width = gpuOwner->gopScaled ? gpuOwner->gopFbWidth : gpuOwner->selMode.hactive; o->fb_height = gpuOwner->gopScaled ? gpuOwner->gopFbHeight : gpuOwner->selMode.vactive; o->fb_pitch = gpuOwner->selPitch * 4; o->fb_surfaces = gpuOwner->scanoutSurfaces(); }
                o->vram_bytes = gpuOwner->devPool.totalPages * 4096; o->vram_free = gpuOwner->devPool.freePages * 4096;
                o->vram_vis_bytes = gpuOwner->visPool.totalPages * 4096; o->vram_vis_free = gpuOwner->visPool.freePages * 4096;
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_BO_CREATE:
            if (sized(args, sizeof(rn_uc_bo_create), sizeof(rn_uc_bo_info))) {
                const rn_uc_bo_create *in = static_cast<const rn_uc_bo_create *>(args->structureInput);
                const bool scan = in->flags == RN_BO_SCANOUT;
                if (!scan && ((in->flags & ~(RN_BO_VRAM | RN_BO_VRAM_VISIBLE)) != 0 || in->flags == (RN_BO_VRAM | RN_BO_VRAM_VISIBLE) || in->size == 0 || in->size > RedNaviProbe::kBoMaxBytes)) break;
                uint32_t h = 0;
                while (h < kMaxHandles && boIdx[h] >= 0) h++;
                if (h == kMaxHandles) { rc = kIOReturnNoResources; break; }
                if (scan) isCompositor = true;
                const int idx = scan ? gpuOwner->createScanoutBo(in->pad)
                                : in->flags ? gpuOwner->createVramBo(static_cast<uint32_t>(in->size), in->flags == RN_BO_VRAM_VISIBLE)
                                          : gpuOwner->createHostBo(static_cast<uint32_t>(in->size), false, false, nullptr, isCompositor || setDirect);   // not in the GART window: the address spaces map it from its page list
                if (idx < 0) { rc = kIOReturnNoResources; break; }
                boIdx[h] = idx;
                boUsed++;
                rn_uc_bo_info *o = static_cast<rn_uc_bo_info *>(args->structureOutput);
                memset(o, 0, sizeof(*o));
                o->handle = h + 1;
                o->gpu_va = gpuOwner->bos[idx].gpuVa;
                o->size = gpuOwner->bos[idx].size;
                o->flags = gpuOwner->bos[idx].dom;
                if (gpuOwner->bos[idx].dom) o->gpu_va = gpuOwner->bos[idx].vramOff;           // a VRAM buffer: its offset in VRAM
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_BO_USERPTR:
            // A buffer over memory the caller already has (a page-aligned range of its own address space, such as an IOSurface's): the GPU reaches the same pages, nothing is copied.
            if (sized(args, sizeof(rn_uc_bo_userptr), sizeof(rn_uc_bo_info)) && ownerTask) {
                const rn_uc_bo_userptr *in = static_cast<const rn_uc_bo_userptr *>(args->structureInput);
                if ((in->addr & 4095) || (in->size & 4095) || in->size == 0 || in->size > RedNaviProbe::kBoMaxBytes || in->flags != 0) break;
                uint32_t h = 0;
                while (h < kMaxHandles && boIdx[h] >= 0) h++;
                if (h == kMaxHandles) { rc = kIOReturnNoResources; break; }
                IOMemoryDescriptor *umd = IOMemoryDescriptor::withAddressRange(in->addr, in->size, kIODirectionInOut, ownerTask);
                if (!umd) { rc = kIOReturnVMError; break; }
                const int idx = gpuOwner->createHostBo(static_cast<uint32_t>(in->size), false, false, umd, isCompositor || setDirect);   // like any host buffer: the address spaces map it from its page list
                if (idx < 0) { umd->release(); rc = kIOReturnNoResources; break; }
                boIdx[h] = idx;
                boUsed++;
                rn_uc_bo_info *o = static_cast<rn_uc_bo_info *>(args->structureOutput);
                memset(o, 0, sizeof(*o));
                o->handle = h + 1;
                o->size = gpuOwner->bos[idx].size;
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_BO_FREE:
            if (sized(args, sizeof(rn_uc_bo_free), 0)) {
                const uint32_t handle = static_cast<const rn_uc_bo_free *>(args->structureInput)->handle;
                const int idx = boOf(handle);
                if (idx < 0) break;
                for (uint32_t i = 0; i < kMaxMaps; i++) if (maps[i].used && maps[i].handle == handle) unmapSlot(i);
                gpuOwner->destroyBo(idx);
                boIdx[handle - 1] = -1;
                boUsed--;
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_SUBMIT:
            if ((sized(args, sizeof(rn_uc_submit), sizeof(rn_uc_submit_result)) || sized(args, sizeof(rn_uc_submit_chain), sizeof(rn_uc_submit_result)) || sized(args, sizeof(rn_uc_submit_gang), sizeof(rn_uc_submit_result))) && fenceIdx >= 0) {
                const rn_uc_submit *in = static_cast<const rn_uc_submit *>(args->structureInput);   // the first member of rn_uc_submit_chain
                const rn_uc_submit_gang *gang = args->structureInputSize == sizeof(rn_uc_submit_gang) ? static_cast<const rn_uc_submit_gang *>(args->structureInput) : nullptr;
                const rn_uc_submit_chain *more = gang ? &gang->job : args->structureInputSize == sizeof(rn_uc_submit_chain) ? static_cast<const rn_uc_submit_chain *>(args->structureInput) : nullptr;
                uint64_t ibVa = 0;
                const bool gfx = (in->flags & RN_SUBMIT_GFX) != 0, vcn = (in->flags & RN_SUBMIT_VCN) != 0;
                if ((in->flags & ~(RN_SUBMIT_GFX | RN_SUBMIT_VCN)) != 0 || (gfx && vcn) || (gfx && !gpuOwner->gfxQueueOk) || (vcn && !gpuOwner->vcnLive) || in->ib_dwords == 0 || in->ib_dwords > 0xFFFFF || (in->ib_va & 3) || !canonical(in->ib_va, in->ib_dwords * 4ull, &ibVa) || !inMap(ibVa, in->ib_dwords * 4ull)) break;
                // A command buffer in the upper half of the address space hangs the compute queue (docs/COMPAT.md): the command processor does not run it and later
                // dispatches of every connection stay dead until the next boot, a reset does not bring them back. Data and shaders up there work, so only this is refused.
                if (ibVa >= (1ull << 47)) { rc = kIOReturnUnsupported; break; }
                rn_gfx_ib chain[RN_UC_SUBMIT_MAX_IB] = {{ibVa, in->ib_dwords}};
                const uint32_t ibCount = more ? more->ib_count : 1;
                if (ibCount == 0 || ibCount > RN_UC_SUBMIT_MAX_IB || (!gfx && ibCount != 1)) break;
                rn_gfx_ib ace[RN_UC_SUBMIT_MAX_IB] = {};                             // the compute part of a gang
                const uint32_t aceCount = gang ? gang->ace_count : 0;
                if (gang && (!gfx || aceCount == 0 || aceCount > RN_UC_SUBMIT_MAX_IB)) break;
                bool badIb = false;
                auto checkIb = [&](uint64_t va, uint32_t dwords) -> rn_gfx_ib {      // the same rules as for the first one
                    uint64_t v = 0;
                    if (dwords == 0 || dwords > 0xFFFFF || (va & 3) || !canonical(va, dwords * 4ull, &v) || v >= (1ull << 47) || !inMap(v, dwords * 4ull)) badIb = true;
                    return {v, dwords};
                };
                for (uint32_t i = 1; i < ibCount && !badIb; i++) chain[i] = checkIb(more->chain_va[i - 1], more->chain_dwords[i - 1]);
                for (uint32_t i = 0; i < aceCount && !badIb; i++) ace[i] = checkIb(gang->ace_va[i], gang->ace_dwords[i]);
                if (badIb) break;
                if (in->in_count > RN_UC_SUBMIT_SYNC_MAX || in->out_count > RN_UC_SUBMIT_SYNC_MAX) break;
                bool badSync = false;
                for (uint32_t i = 0; i < in->in_count; i++) if (!findSync(in->in[i].handle)) badSync = true;
                for (uint32_t i = 0; i < in->out_count; i++) { Syncobj *o = findSync(in->out[i].handle); if (!o || !canAttach(*o, in->out[i].point, vcn ? 2 : gfx ? 1 : 0)) badSync = true; }
                if (badSync) break;
                IOReturn waitRc = kIOReturnSuccess;                                 // the objects this work waits for, before anything goes to the ring
                for (uint32_t i = 0; i < in->in_count && waitRc == kIOReturnSuccess; i++) waitRc = syncWaitOne(in->in[i].handle, in->in[i].point, 10000, true, false);
                if (waitRc != kIOReturnSuccess) { rc = waitRc; break; }
                if (in->in_count > 0) {
                    if (closing || !gpuOwner || !gpuOwner->gpuLive || fenceIdx < 0) { rc = kIOReturnNotOpen; break; }
                    for (uint32_t i = 0; i < in->out_count; i++) { Syncobj *o = findSync(in->out[i].handle); if (!o || !canAttach(*o, in->out[i].point, vcn ? 2 : gfx ? 1 : 0)) badSync = true; }
                    if (badSync) { rc = kIOReturnBadArgument; break; }
                }
                int hw = -1;                                                         // a VMID for this address space; one that has work in flight is not taken from another space
                for (uint32_t waited = 0; hw < 0 && waited < 10000; waited++) { hw = gpuOwner->vmGrab(space, waited); if (hw < 0) IOSleep(1); }
                if (hw < 0) { gpuOwner->vmGiveUp(space); rc = kIOReturnBusy; break; }
                IOLockLock(gpuOwner->queueLock);
                uint32_t seq = ((seqSubmitted + 1) & 0x7fffffffu) ? ((seqSubmitted + 1) & 0x7fffffffu) : 1;
                if (gfx) seq = (((gfxSeqSubmitted + 1) & 0x3fffffffu) ? ((gfxSeqSubmitted + 1) & 0x3fffffffu) : 1) | 0x80000000u;   // 30 bits: bit 30 names the VCN
                if (vcn) seq = (((vcnSeqSubmitted + 1) & 0x3fffffffu) ? ((vcnSeqSubmitted + 1) & 0x3fffffffu) : 1) | 0xc0000000u;
                if (vcn) {                                                   // the VCN queue: its own ring, no graphics state, no timestamps
                    const int r = gpuOwner->vcnSubmit(ibVa, in->ib_dwords, static_cast<uint32_t>(hw), gpuOwner->bos[fenceIdx].gpuVa + 16, seq);
                    if (r == 0) { vcnSeqSubmitted = seq; lastSubmitNs = uptimeNs(); }
                    IOLockUnlock(gpuOwner->queueLock);
                    gpuOwner->vmUnpin(hw);
                    if (r == 0) {
                        for (uint32_t i = 0; i < in->out_count; i++) attachWork(*findSync(in->out[i].handle), in->out[i].point, seq);
                        rn_uc_submit_result *o = static_cast<rn_uc_submit_result *>(args->structureOutput);
                        memset(o, 0, sizeof(*o));
                        o->seq = seq;
                        rc = kIOReturnSuccess;
                    } else rc = r == -EAGAIN ? kIOReturnBusy : kIOReturnNoSpace;
                    break;
                }
                {   // the first job of each queue in this boot
                    static bool said[2];
                    if (!said[gfx]) { said[gfx] = true; gpuOwner->bootMark(gfx ? "first graphics job" : "first compute job"); }
                }
                if (gpuOwner->gfxOffAllowed) rn_gc_safe_mode(&gpuOwner->gpu, 1);   // skipped when DisallowGfxOff keeps GC awake
                harvestGpuTime();
                const uint32_t tsRing = gfx ? 1 : 0, tsSlot = seq % kTsSlots;
                const uint32_t tsByte = kTsOff + (tsRing * kTsSlots + tsSlot) * 16;
                tsSeq[tsRing][tsSlot] = 0;
                memset(static_cast<uint8_t *>(gpuOwner->bos[fenceIdx].md->getBytesNoCopy()) + tsByte, 0, 16);
                const uint64_t tsVa = gpuOwner->bos[fenceIdx].gpuVa + tsByte;
                if (gang) {                                                  // the compute part first; the queue lock keeps the two rings' gangs in one order
                    const uint32_t aceSeq = ((seqSubmitted + 1) & 0x7fffffffu) ? ((seqSubmitted + 1) & 0x7fffffffu) : 1;
                    tsSeq[0][aceSeq % kTsSlots] = 0;                         // no timestamps: it mostly waits for the graphics part, whose time is counted
                    auto sendAce = [&]() { return rn_compute_submit_chain(&gpuOwner->gpu, kRNVramMcBase, gpuOwner->computeRingOff, 4096, ace, aceCount, gpuOwner->bos[fenceIdx].gpuVa, aceSeq, static_cast<uint32_t>(hw)); };
                    int ar = sendAce();
                    uint32_t info[4];
                    if (ar == -EAGAIN && gpuOwner->resetQueue(info) == 0) ar = sendAce();
                    if (ar != 0) {
                        IOLockUnlock(gpuOwner->queueLock);
                        gpuOwner->vmUnpin(hw);
                        rc = ar == -EAGAIN ? kIOReturnBusy : kIOReturnNoSpace;
                        break;
                    }
                    seqSubmitted = aceSeq;
                    gpuOwner->noteJob(false, space, aceSeq, static_cast<uint32_t>(hw));
                }
                int r = gfx ? rn_gfx_submit_chain(&gpuOwner->gpu, chain, ibCount, gpuOwner->bos[fenceIdx].gpuVa + 8, seq, static_cast<uint32_t>(hw), tsVa)
                            : rn_compute_submit_ib(&gpuOwner->gpu, kRNVramMcBase, gpuOwner->computeRingOff, 4096, ibVa, in->ib_dwords, gpuOwner->bos[fenceIdx].gpuVa, seq, static_cast<uint32_t>(hw), tsVa);
                if (r == -EAGAIN && !gfx) {                                  // the ring stayed full for about 2 s: the queue is not draining, it is stuck
                    uint32_t info[4];
                    const int rr = gpuOwner->resetQueue(info);
                    IOLog("RedNavi: ring full and not draining, queue reset: %d (step %u)\n", rr, info[0]);
                    if (rr == 0) r = rn_compute_submit_ib(&gpuOwner->gpu, kRNVramMcBase, gpuOwner->computeRingOff, 4096, ibVa, in->ib_dwords, gpuOwner->bos[fenceIdx].gpuVa, seq, static_cast<uint32_t>(hw), tsVa);
                }
                if (r == -EAGAIN && gfx) {
                    uint32_t info[4];
                    const int rr = gpuOwner->resetGfxQueue(info);
                    IOLog("RedNavi: graphics ring full and not draining, queue reset: %d (step %u)\n", rr, info[0]);
                    if (rr == 0) r = rn_gfx_submit_chain(&gpuOwner->gpu, chain, ibCount, gpuOwner->bos[fenceIdx].gpuVa + 8, seq, static_cast<uint32_t>(hw), tsVa);
                }
                if (r != 0 && gang) { uint32_t info[4]; (void)gpuOwner->resetQueue(info); }   // the compute part is in its ring and would wait for a graphics part that never comes
                if (r == 0) { if (gfx) gfxSeqSubmitted = seq; else seqSubmitted = seq; }   // taken under the queue lock, in the order the packets reach the ring
                uint64_t submitNs = 0;
                if (r == 0) { submitNs = uptimeNs(); tsSeq[tsRing][tsSlot] = seq; lastSubmitNs = submitNs; gpuOwner->noteJob(gfx, space, seq, static_cast<uint32_t>(hw)); gpuOwner->checkHang(gfx, gpuOwner->hangMs); }
                IOLockUnlock(gpuOwner->queueLock);
                gpuOwner->vmUnpin(hw);
                if (r == 0) {
                    gpuOwner->notifySubmitBurst(isCompositor, gfx, in->ib_dwords, submitNs);
                    gpuOwner->boostNotify();
                    for (uint32_t i = 0; i < in->out_count; i++) attachWork(*findSync(in->out[i].handle), in->out[i].point, seq);
                    rn_uc_submit_result *o = static_cast<rn_uc_submit_result *>(args->structureOutput);
                    memset(o, 0, sizeof(*o));
                    o->seq = seq;
                    rc = kIOReturnSuccess;
                } else {
                    rc = r == -EAGAIN ? kIOReturnBusy : kIOReturnNoSpace;
                }
            }
            break;
        case RN_UC_WAIT_SEQ:
            if (sized(args, sizeof(rn_uc_wait_seq), sizeof(rn_uc_wait_seq_result)) && fenceIdx >= 0) {
                const rn_uc_wait_seq *in = static_cast<const rn_uc_wait_seq *>(args->structureInput);
                const uint32_t ring = ringOf(in->seq);
                const uint32_t submitted = ring == 2 ? vcnSeqSubmitted : ring ? gfxSeqSubmitted : seqSubmitted;
                const uint32_t mask = ring ? 0x3fffffffu : 0x7fffffffu;
                const uint32_t half = ring ? 0x20000000u : 0x40000000u;
                if ((in->seq & mask) == 0 || (ring && !submitted) || ((submitted - in->seq) & mask) >= half) break;   // never submitted
                const uint32_t timeout = in->timeout_ms > 10000 ? 10000 : in->timeout_ms;
                uint32_t ms = 0, spins = 0, nextCheck = 50;
                bool aborted = false;
                while (ms < timeout && !seqDone(fenceWord(ring), in->seq)) {
                    waitFenceStep(true, in->seq, spins, ms);
                    if (closing || !gpuOwner || !gpuOwner->gpuLive || fenceIdx < 0) { aborted = true; break; }   // the connection is being closed on another thread, or the GPU went away, while the lock was dropped
                    if (ms >= nextCheck && ring != 2) {                      // the VCN has no reset yet: the wait times out
                        nextCheck = ms + 100;
                        IOLockLock(gpuOwner->queueLock);
                        gpuOwner->checkHang(ring == 1, gpuOwner->hangMs);
                        IOLockUnlock(gpuOwner->queueLock);
                    }
                }
                if (aborted) {                                                 // the fence page may be gone, nothing to read
                    if (timeout && ring != 2 && gpuOwner && gpuOwner->gfxOffAllowed) rn_gc_safe_mode(&gpuOwner->gpu, 0);
                    rc = kIOReturnNotOpen;
                    break;
                }
                rn_uc_wait_seq_result *o = static_cast<rn_uc_wait_seq_result *>(args->structureOutput);
                memset(o, 0, sizeof(*o));
                IOLockLock(gpuOwner->queueLock);
                o->signaled = fenceWord(ring);
                o->reached = seqDone(o->signaled, in->seq);
                harvestGpuTime();
                {
                    const uint32_t from = ring == 2 ? 1 : ring ? gfxLostFrom : lostFrom, to = ring == 2 ? 0 : ring ? gfxLostTo : lostTo;
                    if (o->reached && static_cast<int32_t>(in->seq - from) >= 0 && static_cast<int32_t>(to - in->seq) >= 0) o->status = RN_UC_SEQ_LOST;
                }
                IOLockUnlock(gpuOwner->queueLock);
                if (timeout && ring != 2 && gpuOwner->gfxOffAllowed) rn_gc_safe_mode(&gpuOwner->gpu, 0);
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_PRESENT:
            if (sized(args, sizeof(rn_uc_present), sizeof(rn_uc_present_result))) {
                isCompositor = true;
                const rn_uc_present *in = static_cast<const rn_uc_present *>(args->structureInput);
                if (in->surface == RN_PRESENT_FRAME_DONE) {          // not a flip: a desktop frame was rendered into the scanout by the GPU, the next display transaction need not copy
                    gpuOwner->gpuDirect = 1; setDirect = true;
                    rn_uc_present_result *o = static_cast<rn_uc_present_result *>(args->structureOutput);
                    memset(o, 0, sizeof(*o));
                    rc = kIOReturnSuccess;
                    break;
                }
                if ((in->surface & 0xFFFE0000u) == 0xFFFC0000u || in->surface == RN_PRESENT_LEASE || in->surface == RN_PRESENT_LEASE_P1 || in->surface == RN_PRESENT_QUERY_HEAD || (in->surface & ~0xFFu) == RN_PRESENT_COMMIT) {
                    rn_uc_present_result *o = static_cast<rn_uc_present_result *>(args->structureOutput);
                    memset(o, 0, sizeof(*o));
                    const uint32_t sid = (stageIdHi << 16) | stageIdLo;
                    if ((in->surface & 0xFFFF0000u) == RN_PRESENT_ID_LO) { stageIdLo = in->surface & 0xFFFFu; rc = kIOReturnSuccess; }
                    else if ((in->surface & 0xFFFF0000u) == RN_PRESENT_ID_HI) { stageIdHi = in->surface & 0xFFFFu; rc = kIOReturnSuccess; }
                    else if (in->surface == RN_PRESENT_QUERY_HEAD) {
                        uint32_t hd = 0;
                        if (gpuOwner->lookupSurfHead(sid, &hd)) { o->status = hd; rc = kIOReturnSuccess; }
                        else rc = kIOReturnNotFound;
                    } else if (in->surface == RN_PRESENT_LEASE) {
                        uint32_t sf = 0;
                        rc = gpuOwner->leaseStaged(sid, 0, &sf);
                        if (rc == kIOReturnSuccess) o->status = sf;
                    } else if (in->surface == RN_PRESENT_LEASE_P1) {
                        uint32_t sf = 0;
                        if (gpuOwner->inheritPipe) rc = gpuOwner->leaseStagedPipe1(sid, &sf);
                        else { rc = gpuOwner->leaseStaged(sid, 1, &sf); sf -= rn_stage::home(1); }
                        if (rc == kIOReturnSuccess) o->status = sf;
                    } else if ((in->surface & ~0x0Fu) == RN_PRESENT_COMMIT_P1) {
                        const uint32_t slot = in->surface & 0x0Fu;
                        if (gpuOwner->inheritPipe) rc = gpuOwner->commitStagedPipe1(slot, sid);
                        else if (slot < rn_stage::one_head) rc = gpuOwner->commitStaged(rn_stage::home(1) + slot, sid);
                    } else rc = gpuOwner->commitStaged(in->surface & 0xFFu, sid);
                    break;
                }
                if ((in->flags & ~RN_PRESENT_WAIT) != 0) break;
                if (in->surface >= gpuOwner->scanoutSurfaces()) break;               // the ones above are for a second screen
                const int pr = gpuOwner->present(in->surface, (in->flags & RN_PRESENT_WAIT) != 0);
                if (pr < 0) break;
                flipped = true;
                rn_uc_present_result *o = static_cast<rn_uc_present_result *>(args->structureOutput);
                memset(o, 0, sizeof(*o));
                o->status = static_cast<uint32_t>(pr);
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_VRAM_PEEK:
            if (sized(args, sizeof(rn_uc_vram_peek), sizeof(rn_uc_vram_peek_result))) {
                const rn_uc_vram_peek *in = static_cast<const rn_uc_vram_peek *>(args->structureInput);
                if (in->count == 0 || in->count > 64 || (in->offset & 3) || in->offset >= (static_cast<uint64_t>(gpuOwner->vramMbytes) << 20) - 256) break;
                rn_uc_vram_peek_result *o = static_cast<rn_uc_vram_peek_result *>(args->structureOutput);
                memset(o, 0, sizeof(*o));
                for (uint32_t i = 0; i < in->count; i++) o->v[i] = rn_vram_rd32(&gpuOwner->gpu, in->offset + i * 4ull);
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_BO_WAIT:
            if (sized(args, sizeof(rn_uc_bo_wait), sizeof(rn_uc_bo_wait_result))) {
                const rn_uc_bo_wait *in = static_cast<const rn_uc_bo_wait *>(args->structureInput);
                const int idx = boOf(in->handle);
                if (idx < 0 || gpuOwner->bos[idx].dom || in->offset > gpuOwner->bos[idx].size - 4 || (in->offset & 3)) break;   // host buffers only
                uint32_t timeout = in->timeout_ms > 10000 ? 10000 : in->timeout_ms;
                volatile uint32_t *w = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(gpuOwner->bos[idx].md->getBytesNoCopy()) + in->offset);
                uint32_t ms = 0;
                while (ms < timeout && *w != in->value) { IOSleep(1); ms++; }
                rn_uc_bo_wait_result *o = static_cast<rn_uc_bo_wait_result *>(args->structureOutput);
                memset(o, 0, sizeof(*o));
                o->reached = *w == in->value;
                if (gpuOwner->gfxOffAllowed) rn_gc_safe_mode(&gpuOwner->gpu, 0);
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_VA_MAP:
            if (sized(args, sizeof(rn_uc_va_map), 0)) {
                const rn_uc_va_map *in = static_cast<const rn_uc_va_map *>(args->structureInput);
                const int idx = boOf(in->handle);
                uint64_t va = 0;
                if (idx < 0 || in->flags != 0 || in->size == 0 || ((in->va | in->offset | in->size) & 4095) || !canonical(in->va, in->size, &va)) break;
                if (va < RedNaviProbe::kVmMin || in->size > RedNaviProbe::kVmEnd - va) break;
                if (in->offset > gpuOwner->bos[idx].size || in->size > gpuOwner->bos[idx].size - in->offset) break;
                bool clash = false;
                uint32_t slot = kMaxMaps;
                for (uint32_t i = 0; i < kMaxMaps; i++) {
                    if (!maps[i].used) { if (slot == kMaxMaps) slot = i; continue; }
                    if (va < maps[i].va + maps[i].size && maps[i].va < va + in->size) clash = true;
                }
                if (clash) break;
                if (slot == kMaxMaps) { rc = kIOReturnNoResources; break; }
                if (!gpuOwner->vmMap(space, idx, static_cast<uint32_t>(in->offset / 4096), va / 4096, static_cast<uint32_t>(in->size / 4096))) { rc = kIOReturnNoResources; break; }
                maps[slot] = {va, in->size, in->handle, true};
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_VA_UNMAP:
            if (sized(args, sizeof(rn_uc_va_unmap), 0)) {
                const rn_uc_va_unmap *in = static_cast<const rn_uc_va_unmap *>(args->structureInput);
                uint64_t va = 0;
                if (!canonical(in->va, in->size, &va)) break;
                for (uint32_t i = 0; i < kMaxMaps; i++)
                    if (maps[i].used && maps[i].va == va && maps[i].size == in->size) { unmapSlot(i); rc = kIOReturnSuccess; break; }
            }
            break;
        case RN_UC_INFO_QUERY:
            if (args->structureInputSize == sizeof(drm_amdgpu_info) && args->structureInput && args->structureOutput && args->structureOutputSize > 0 && args->structureOutputSize <= 4096 &&
                args->scalarInputCount == 0 && args->scalarOutputCount == 0) {
                const drm_amdgpu_info *req = static_cast<const drm_amdgpu_info *>(args->structureInput);
                const uint32_t outSize = req->return_size < args->structureOutputSize ? req->return_size : args->structureOutputSize;
                rc = infoQuery(req, args->structureOutput, outSize);
            }
            break;
        case RN_UC_SYNCOBJ_CREATE:
            if (sized(args, sizeof(rn_uc_syncobj_create), sizeof(rn_uc_syncobj_create_result))) {
                const rn_uc_syncobj_create *in = static_cast<const rn_uc_syncobj_create *>(args->structureInput);
                if (in->flags & ~RN_UC_SYNCOBJ_CREATE_SIGNALED) break;
                uint32_t h = 0;
                while (h < kMaxSync && sync[h].used) h++;
                if (h == kMaxSync) { rc = kIOReturnNoResources; break; }
                memset(&sync[h], 0, sizeof(sync[h]));
                sync[h].used = true;
                sync[h].binSignaled = (in->flags & RN_UC_SYNCOBJ_CREATE_SIGNALED) != 0;
                rn_uc_syncobj_create_result *o = static_cast<rn_uc_syncobj_create_result *>(args->structureOutput);
                memset(o, 0, sizeof(*o));
                o->handle = h + 1;
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_SYNCOBJ_DESTROY:
            if (sized(args, sizeof(rn_uc_syncobj_destroy), 0)) {
                Syncobj *so = findSync(static_cast<const rn_uc_syncobj_destroy *>(args->structureInput)->handle);
                if (!so) break;
                so->used = false;
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_SYNCOBJ_WAIT:
            if (sized(args, sizeof(rn_uc_syncobj_wait), sizeof(rn_uc_syncobj_wait_result))) {
                const rn_uc_syncobj_wait *in = static_cast<const rn_uc_syncobj_wait *>(args->structureInput);
                if (in->count == 0 || in->count > RN_UC_SYNC_MAX || in->timeout_nsec < 0 || (in->flags & ~7u)) break;
                Syncobj *so[RN_UC_SYNC_MAX];
                bool bad = false;
                for (uint32_t i = 0; i < in->count; i++) { so[i] = findSync(in->handles[i]); if (!so[i]) bad = true; }
                if (bad) break;
                const bool all = in->flags & RN_UC_SYNCOBJ_WAIT_ALL, forSubmit = in->flags & RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT, availOnly = in->flags & RN_UC_SYNCOBJ_WAIT_AVAILABLE;
                const uint64_t ns = static_cast<uint64_t>(in->timeout_nsec) > 10000000000ull ? 10000000000ull : static_cast<uint64_t>(in->timeout_nsec);
                const uint32_t timeoutMs = static_cast<uint32_t>(ns / 1000000);
                uint32_t ms = 0, spins = 0, nextCheck = 50;
                for (;;) {
                    if (closing || !gpuOwner || !gpuOwner->gpuLive || fenceIdx < 0) { rc = kIOReturnNotOpen; break; }
                    uint32_t nDone = 0, first = 0xffffffffu;
                    bool noWork = false;
                    for (uint32_t i = 0; i < in->count; i++) {
                        Syncobj *cur = findSync(in->handles[i]);
                        if (!cur || !cur->used) { noWork = true; break; }
                        const bool ok = availOnly ? isAttached(*cur, in->points[i]) : isDone(*cur, in->points[i]);
                        if (ok) { nDone++; if (first == 0xffffffffu) first = i; }
                        else if (!forSubmit && !isAttached(*cur, in->points[i])) noWork = true;
                    }
                    if (noWork) { rc = kIOReturnBadArgument; break; }       // as drm_syncobj_array_wait_timeout: an object nothing was ever attached to is an error unless the caller waits for a submit
                    if (all ? nDone == in->count : nDone > 0) {
                        rn_uc_syncobj_wait_result *o = static_cast<rn_uc_syncobj_wait_result *>(args->structureOutput);
                        memset(o, 0, sizeof(*o));
                        o->first_signaled = first == 0xffffffffu ? 0 : first;
                        rc = kIOReturnSuccess;
                        break;
                    }
                    if (ms >= timeoutMs) { rc = kIOReturnTimeout; break; }
                    uint32_t waitSeq = 0;
                    bool haveSeq = false;
                    if (!availOnly && in->count == 1) {
                        Syncobj *s0 = findSync(in->handles[0]);
                        if (s0 && s0->used) haveSeq = pendingSeqFor(*s0, in->points[0], &waitSeq);
                    }
                    waitFenceStep(haveSeq, waitSeq, spins, ms);
                    if (ms >= nextCheck && !closing && gpuOwner && gpuOwner->gpuLive) {
                        nextCheck = ms + 100;
                        IOLockLock(gpuOwner->queueLock);
                        gpuOwner->checkHang(false, gpuOwner->hangMs);
                        gpuOwner->checkHang(true, gpuOwner->hangMs);
                        IOLockUnlock(gpuOwner->queueLock);
                    }
                }
            }
            break;
        case RN_UC_SYNCOBJ_RESET:
        case RN_UC_SYNCOBJ_SIGNAL:
            if (sized(args, sizeof(rn_uc_syncobj_array), 0)) {
                const rn_uc_syncobj_array *in = static_cast<const rn_uc_syncobj_array *>(args->structureInput);
                if (in->count == 0 || in->count > RN_UC_SYNC_MAX) break;
                Syncobj *so[RN_UC_SYNC_MAX];
                bool bad = false;
                for (uint32_t i = 0; i < in->count; i++) { so[i] = findSync(in->handles[i]); if (!so[i]) bad = true; }
                if (bad) break;
                for (uint32_t i = 0; i < in->count; i++) {
                    if (selector == RN_UC_SYNCOBJ_RESET) { so[i]->binSignaled = false; so[i]->binSeq = 0; }
                    else signalNow(*so[i], in->points[i]);
                }
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_SYNCOBJ_QUERY:
            if (sized(args, sizeof(rn_uc_syncobj_array), sizeof(rn_uc_syncobj_array))) {
                const rn_uc_syncobj_array *in = static_cast<const rn_uc_syncobj_array *>(args->structureInput);
                if (in->count == 0 || in->count > RN_UC_SYNC_MAX) break;
                rn_uc_syncobj_array *o = static_cast<rn_uc_syncobj_array *>(args->structureOutput);
                bool bad = false;
                for (uint32_t i = 0; i < in->count; i++) if (!findSync(in->handles[i])) bad = true;
                if (bad) break;
                memcpy(o, in, sizeof(*o));
                for (uint32_t i = 0; i < in->count; i++) o->points[i] = tlNow(*findSync(in->handles[i]));
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_SYNCOBJ_TRANSFER:
            if (sized(args, sizeof(rn_uc_syncobj_transfer), 0)) {
                const rn_uc_syncobj_transfer *in = static_cast<const rn_uc_syncobj_transfer *>(args->structureInput);
                Syncobj *src = findSync(in->src_handle), *dst = findSync(in->dst_handle);
                if (!src || !dst || in->flags != 0) break;
                if (isDone(*src, in->src_point)) { signalNow(*dst, in->dst_point); rc = kIOReturnSuccess; break; }
                uint32_t seq = 0;                                                     // not done yet: the destination waits for the same work
                if (in->src_point == 0) seq = src->binSeq;
                else for (uint32_t i = 0; i < src->npend; i++) if (src->pend[i].point >= in->src_point) { seq = src->pend[i].seq; break; }
                if (seq == 0 || !canAttach(*dst, in->dst_point, ringOf(seq))) break;
                attachWork(*dst, in->dst_point, seq);
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_FB_OVERRIDE: {
            if (args->structureInputSize % 24 != 0 || args->structureInputSize > 24 * 16) break;
            IOService *fb = nullptr;
            if (OSIterator *it = gpuOwner->getClientIterator()) {
                while (OSObject *o = it->getNextObject()) {
                    IOService *c = OSDynamicCast(IOService, o);
                    if (c && !strcmp(c->getMetaClass()->getClassName(), "AMDRedNaviFB")) { fb = c; break; }
                }
                it->release();
            }
            if (!fb) { rc = kIOReturnNotFound; break; }
            OSData *d = OSData::withBytes(args->structureInput, args->structureInputSize);
            OSDictionary *dict = OSDictionary::withCapacity(1);
            if (d && dict) { dict->setObject("attr-override", d); rc = fb->setProperties(dict); }
            if (d) d->release();
            if (dict) dict->release();
            break;
        }
        case RN_UC_QUEUE_RESET:
            if ((sized(args, 0, sizeof(rn_uc_reset_result)) || sized(args, sizeof(uint32_t), sizeof(rn_uc_reset_result))) && fenceIdx >= 0) {
                const bool gfx = args->structureInputSize != 0 && *static_cast<const uint32_t *>(args->structureInput) == 1;   // the optional input names the queue: 1 graphics, otherwise compute
                if (gfx && !gpuOwner->gfxQueueOk) break;
                uint32_t info[4];
                IOLockLock(gpuOwner->queueLock);
                const int rr = gfx ? gpuOwner->resetGfxQueue(info) : gpuOwner->resetQueue(info);
                rn_uc_reset_result *o = static_cast<rn_uc_reset_result *>(args->structureOutput);
                memset(o, 0, sizeof(*o));
                o->status = rr == 0 ? 0 : (info[0] ? info[0] : 0xff);
                o->resets = gfx ? gpuOwner->gfxQueueResets : gpuOwner->queueResets;
                o->lost_from = gfx ? gfxLostFrom : lostFrom;
                o->lost_to = gfx ? gfxLostTo : lostTo;
                IOLockUnlock(gpuOwner->queueLock);
                rc = kIOReturnSuccess;
            }
            break;
        case RN_UC_DIAG:
            if (sized(args, sizeof(rn_uc_diag_req), sizeof(rn_uc_diag))) {
                const rn_uc_diag_req *req = static_cast<const rn_uc_diag_req *>(args->structureInput);
                rn_uc_diag *o = static_cast<rn_uc_diag *>(args->structureOutput);
                memset(o, 0, sizeof(*o));
                u32 dg[11], d2[8], rs[4];
                rn_compute_diag(&gpuOwner->gpu, dg);
                rn_compute_diag2(&gpuOwner->gpu, d2);
                rn_compute_ring_state(&gpuOwner->gpu, rs);
                o->hqd_rptr = dg[0]; o->hqd_wptr = dg[1]; o->hqd_active = dg[2]; o->cp_stat = dg[3];
                o->fault_status = dg[4]; o->fault_addr_lo = dg[5]; o->fault_addr_hi = dg[6]; o->ring_wptr = dg[7];
                o->sdma0_version = dg[8]; o->grbm_status = dg[9]; o->rlc_gpm_stat = dg[10];
                o->hqd_doorbell_control = d2[0]; o->cp_pq_status = d2[1]; o->doorbell_range_lower = d2[2]; o->doorbell_range_upper = d2[3];
                o->doorbell_aper_en = d2[4]; o->pq_base = d2[5]; o->pq_control = d2[6]; o->mqd_base = d2[7];
                o->ring_rptr_word = rs[0]; o->ring_wptr_word = rs[1]; o->driver_wptr = rs[2]; o->ring_full_waits = rs[3];
                o->seq_submitted = seqSubmitted; o->seq_signaled = fenceIdx >= 0 ? fenceNow() : 0;
                { u32 fs[2]; rn_vm_flush_stats(fs); o->flush_failures = fs[0]; o->flush_last_ack = fs[1]; }
                o->queue_resets = gpuOwner->queueResets; o->gfx_queue_resets = gpuOwner->gfxQueueResets;
                rn_gfx_ring_pointers(&gpuOwner->gpu, &o->gfx_rptr, &o->gfx_wptr);
                if (req->flags & RN_UC_DIAG_CLEAR_FAULT) rn_vm_clear_fault(&gpuOwner->gpu);
                rc = kIOReturnSuccess;
            }
            break;
        }
        IOLockUnlock(lock);
        return rc;
    }
};
OSDefineMetaClassAndStructors(IOAccelRedNaviClient, IOUserClient)

// The last queue reset as the property "queue-reset": IOLog and the clients' standard error are lost with a hung
// desktop, and this can still be read over ssh. The monitor counts date it against cable moves.
void RedNaviProbe::publishReset(bool gfx, int result, const uint32_t info[4], const uint32_t state[11]) {
    const char *const n[] = {"gfx", "result", "step", "compute_resets", "gfx_resets", "cp_stat", "grbm_status", "fault_status",
                             "fault_addr_lo", "fault_addr_hi", "hdmi_replugs"};
    const uint32_t v[] = {gfx, static_cast<uint32_t>(result), info[0], queueResets, gfxQueueResets, state[3], state[9], state[4],
                          state[5], state[6], hdmiReplugs};
    rnPublish(this, "queue-reset", n, v, 11);
    if (gfx) {
        const char *const ln[] = {"vmid", "mes_status", "mes_active", "mes_reset", "mes_cp_stat", "mes_grbm", "vmid_active", "vmid_reset", "vmid_cp_stat", "vmid_grbm", "pipe_active", "pipe_reset", "pipe_cp_stat", "pipe_grbm", "mes_passes", "ring_left", "info1", "info2", "info3"};
        uint32_t lv[RN_GFX_RESET_LOG + 3];
        rn_gfx_reset_log(lv);
        for (uint32_t i = 0; i < 3; i++) lv[RN_GFX_RESET_LOG + i] = info[1 + i];
        rnPublish(this, gfxQueueResets > 1 ? "gfx-reset-log" : "gfx-reset-first", ln, lv, RN_GFX_RESET_LOG + 3);
    }
}

void RedNaviProbe::noteJob(bool gfx, int space, uint32_t seq, uint32_t vmid) {
    if (jobHead[gfx] - jobTail[gfx] == kJobs) jobTail[gfx]++;
    jobs[gfx][jobHead[gfx]++ % kJobs] = {space, seq, vmid};
}

const RedNaviProbe::Job *RedNaviProbe::oldestJob(bool gfx) {
    for (; jobTail[gfx] != jobHead[gfx]; jobTail[gfx]++) {
        const Job &j = jobs[gfx][jobTail[gfx] % kJobs];
        IOAccelRedNaviClient *c = j.space > 0 ? vmClient[j.space] : nullptr;
        if (c && c->fenceIdx >= 0 && !c->reached(j.seq)) return &j;
    }
    return nullptr;
}

void RedNaviProbe::checkHang(bool gfx, uint64_t limitMs, int space) {
    const Job *j = oldestJob(gfx);
    if (!j) { oldestSince[gfx] = 0; return; }
    if (!oldestSince[gfx] || j->space != oldest[gfx].space || j->seq != oldest[gfx].seq) { oldest[gfx] = *j; oldestSince[gfx] = uptimeNs(); return; }
    if ((space && j->space != space) || uptimeNs() - oldestSince[gfx] < limitMs * 1000000) return;
    uint32_t info[4];
    const int rr = gfx ? resetGfxQueue(info) : resetQueue(info);
    IOLog("RedNavi: %s queue: job %x of space %d did not end in %llu ms, reset: %d (step %u)\n", gfx ? "graphics" : "compute", oldest[gfx].seq, oldest[gfx].space, limitMs, rr, info[0]);
    oldestSince[gfx] = 0;                                 // a reset that failed is tried again after the same time
}

// The queue is shared by every connection, so a reset drops everybody's work. Each connection's numbers from the last fence value it saw to the last it
// submitted are lost; the fence then jumps to the last submitted number so that no wait is left hanging (the work that finished before keeps its result).
int RedNaviProbe::resetQueue(uint32_t info[4]) {
    memset(info, 0, 4 * sizeof(uint32_t));
    if (justReset(false)) return 0;
    uint32_t state[11];
    rn_compute_diag(&gpu, state);                      // as the hang left it
    uint32_t *const before = resetBefore;
    for (uint32_t v = 1; v <= kVmSpaces; v++) before[v] = vmClient[v] ? vmClient[v]->fenceNow() : 0;
    bootMark("compute reset");
    const int rr = rn_compute_queue_reset(&gpu, info);
    bootMark(rr ? "reset FAILED" : "reset ok");
    queueResets++;
    publishReset(false, rr, info, state);
    if (rr != 0) return rr;
    for (uint32_t v = 1; v <= kVmSpaces; v++) {
        IOAccelRedNaviClient *c = vmClient[v];
        if (!c) continue;
        c->lostFrom = before[v] + 1;
        c->lostTo = c->seqSubmitted;
        memset(c->tsSeq[0], 0, sizeof(c->tsSeq[0]));
        *reinterpret_cast<volatile uint32_t *>(bos[c->fenceIdx].md->getBytesNoCopy()) = c->seqSubmitted;
    }
    resetDoneNs[0] = uptimeNs();
    return 0;
}

// The first graphics hang of this boot, before any reset touches it: the CP's state ("gfx-hang"), the ring around the read pointer ("gfx-hang-ring"), the
// buffers it points at ("gfx-hang-ibN-vmidM-ringP": their first 1024 dwords; P: place in gfx-hang-ring), their compute shader ("gfx-hang-shaderN"), and which program each VMID and
// address space belonged to with its fences ("gfx-hang-clients"). Everything the reset and the clients' exit destroy.
void RedNaviProbe::recordGfxHang() {
    static bool done;
    static uint32_t regs[RN_GFX_HANG_REGS], ring[128], ib[1024];                 // static: the kernel stack is small, and queueLock is held
    if (done) return;
    done = true;
    rn_gfx_hang_state(&gpu, regs, ring);
    rnPublish(this, "gfx-hang", rn_gfx_hang_names, regs, RN_GFX_HANG_REGS);
    setProperty("gfx-hang-ring", ring, sizeof(ring));
    static char s[1024];
    uint32_t used = 0;
    for (uint32_t v = 1; v <= kVmSpaces && used < sizeof(s) - 128; v++) {
        IOAccelRedNaviClient *c = vmClient[v];
        if (!c) continue;
        uint32_t hw = 0;
        for (uint32_t i = 1; i <= kVmHw; i++) if (vmSlot[i].space == static_cast<int>(v)) hw = i;
        if (!hw && c->fenceWord(1) == c->gfxSeqSubmitted) continue;              // no VMID and nothing in flight
        OSObject *who = c->copyProperty("IOUserClientCreator");                  // "pid N, NAME", set by IOKit
        const OSString *name = OSDynamicCast(OSString, who);
        used += static_cast<uint32_t>(snprintf(s + used, sizeof(s) - used, "space %u vmid %u %.40s fence %x of %x; ", v, hw, name ? name->getCStringNoCopy() : "?", c->fenceWord(1), c->gfxSeqSubmitted));
        if (who) who->release();
    }
    setProperty("gfx-hang-clients", used ? s : "none");
    // The buffers and their VMID come from the ring's INDIRECT_BUFFER packets (CP_IB1_BUFSZ read 0 in a real hang). The shader is the last COMPUTE_PGM_LO/HI the buffer sets.
    uint32_t saved = 0;
    for (uint32_t i = 0; i + 3 < 128 && saved < 8; i++) {
        if (ring[i] != 0xC0023F00u) continue;
        const uint64_t base = (static_cast<uint64_t>(ring[i + 2] & 0xFFFF) << 32) | (ring[i + 1] & ~3u);
        const uint32_t size = ring[i + 3] & 0xFFFFF, vmid = (ring[i + 3] >> 24) & 0xF;
        IOAccelRedNaviClient *c = vmid >= 1 && vmid <= kVmHw && vmSlot[vmid].space > 0 ? vmClient[vmSlot[vmid].space] : nullptr;
        const uint32_t n = c && base ? c->readVa(base, size < 1024 ? size : 1024, ib) : 0;
        if (!n) continue;
        char name[40];
        snprintf(name, sizeof(name), "gfx-hang-ib%u-vmid%u-ring%u", saved, vmid, i);
        setProperty(name, ib, n * 4);
        uint32_t code = 0, args = 0;
        for (uint32_t k = 0; k + 2 < n; k++) {
            if ((ib[k] & 0xC000FF00u) != 0xC0007600u) continue;                  // SET_SH_REG
            if (ib[k + 1] == 0x20Cu) code = ib[k + 2];                           // COMPUTE_PGM_LO: RADV keeps shaders and descriptors in the 32-bit window at 0x8000 << 32
            if (ib[k + 1] == 0x240u) args = ib[k + 2];                           // COMPUTE_USER_DATA_0: a pointer into the same window
        }
        const uint64_t window = 0x8000ull << 32;
        uint32_t m = code ? c->readVa(window + (static_cast<uint64_t>(code) << 8 & 0xFFFFFFFFull), 1024, ib) : 0;
        snprintf(name, sizeof(name), "gfx-hang-shader%u", saved);
        if (m) setProperty(name, ib, m * 4);
        m = args ? c->readVa(window + args, 64, ib) : 0;
        snprintf(name, sizeof(name), "gfx-hang-args%u", saved++);
        if (m) setProperty(name, ib, m * 4);
    }
}

// The graphics queue's reset: same bookkeeping, with the fence in dword 2 and sequence numbers that carry bit 31.
int RedNaviProbe::resetGfxQueue(uint32_t info[4]) {
    memset(info, 0, 4 * sizeof(uint32_t));
    if (justReset(true)) return 0;
    uint32_t state[11];
    rn_compute_diag(&gpu, state);
    recordGfxHang();
    uint32_t *const before = resetBefore;
    for (uint32_t v = 1; v <= kVmSpaces; v++) before[v] = vmClient[v] ? vmClient[v]->fenceWord(1) : 0;
    bootMark("graphics reset");
    const int rr = rn_gfx_queue_reset(&gpu, info, [](void *p) -> uint32_t { const Job *j = static_cast<RedNaviProbe *>(p)->oldestJob(true); return j ? j->vmid : 0; }, this);
    bootMark(rr ? "reset FAILED" : "reset ok");
    gfxQueueResets++;
    publishReset(true, rr, info, state);
    if (rr != 0) return rr;
    for (uint32_t v = 1; v <= kVmSpaces; v++) {
        IOAccelRedNaviClient *c = vmClient[v];
        if (!c) continue;
        bool dropped = false;                                                 // a program whose jobs all ran loses nothing: its fence is read again
        for (uint32_t i = 1; i <= kVmHw; i++) if (vmSlot[i].space == static_cast<int>(v) && (rn_gfx_reset_vmids() & (1u << i))) dropped = true;
        if (!dropped) before[v] = c->fenceWord(1);
        c->gfxLostFrom = (before[v] + 1) | 0x80000000u;
        c->gfxLostTo = c->gfxSeqSubmitted;
        memset(c->tsSeq[1], 0, sizeof(c->tsSeq[1]));
        *reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(bos[c->fenceIdx].md->getBytesNoCopy()) + 8) = c->gfxSeqSubmitted;
    }
    resetDoneNs[1] = uptimeNs();
    return 0;
}

IOReturn RedNaviProbe::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
    if (!gpuLive || !doorbellKeep || !handler) return kIOReturnNotReady;
    if (progressLock) OSIncrementAtomic(&progressClients);
    uint32_t anyone = 0;
    if (!(bootArg("rednavi_uc_anyone", &anyone, sizeof(anyone)) && anyone == 1) &&
        IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    IOAccelRedNaviClient *c = OSTypeAlloc(IOAccelRedNaviClient);
    if (!c) return kIOReturnNoMemory;
    c->ownerTask = owningTask;
    if (!c->initWithTask(owningTask, securityID, type) || !c->attach(this) || !c->start(this)) {
        c->detach(this);
        c->release();
        return kIOReturnError;
    }
    *handler = c;
    return kIOReturnSuccess;
}

struct RNLockGuard {
    IOLock *l;
    explicit RNLockGuard(IOLock *lk) : l(lk) { if (l) IOLockLock(l); }
    ~RNLockGuard() { if (l) IOLockUnlock(l); }
};

void RedNaviProbe::destroyBo(int idx) {
    RNBo dying {};
    {
        IOLockLock(boLock);
        if (idx < 0 || idx >= static_cast<int>(kBoCap) || !bos[idx].size) { IOLockUnlock(boLock); return; }
        bos[idx].dying = true;
        while (bos[idx].mapRefs > 0) {
            IOLockUnlock(boLock);
            IOSleep(1);
            IOLockLock(boLock);
            if (!bos || !bos[idx].size) { IOLockUnlock(boLock); return; }
        }
        if (bos[idx].gart) {
            const uint32_t firstPage = static_cast<uint32_t>((bos[idx].gpuVa - 0x2000000000ull) / 4096);
            for (uint32_t p = 0; p < bos[idx].size / 4096; p++) rn_gart_unmap_page(&gpu, &gmcLive, firstPage + p);
            rn_gart_flush(&gpu);
        }
        if (bos[idx].dom) {
            if (!bos[idx].fixed) (bos[idx].dom == RN_BO_VRAM_VISIBLE ? visPool : devPool).release(bos[idx].vramOff, bos[idx].size);
            dying = bos[idx];
            bos[idx] = {};
        } else {
            dying = bos[idx];
            boBytes -= dying.size;
            bos[idx] = {};
        }
        IOLockUnlock(boLock);
    }
    // Release VRAM descriptors and unwire/free host backing pages outside boLock so WindowServer is never stalled.
    if (dying.vmd) dying.vmd->release();
    if (dying.bus) IOFree(dying.bus, sizeof(uint64_t) * (dying.size / 4096));
    if (dying.dma) { dying.dma->complete(); dying.dma->clearMemoryDescriptor(); dying.dma->release(); }
    if (dying.umd) { dying.umd->complete(); dying.umd->release(); } else if (dying.md) dying.md->release();
}

static inline uint64_t rnRd64(struct rn_device *adev, uint64_t off) {
    return static_cast<uint64_t>(rn_vram_rd32(adev, off)) | (static_cast<uint64_t>(rn_vram_rd32(adev, off + 4)) << 32);
}

uint64_t RedNaviProbe::vmPageAlloc(int space) {
    VmSpace &sp = vmSpace[space];
    if (sp.npages == sp.cap) {                                            // the list of the space's pages grows by doubling
        const uint32_t ncap = sp.cap ? sp.cap * 2 : 16;
        uint32_t *np = static_cast<uint32_t *>(IOMalloc(ncap * sizeof(uint32_t)));
        if (!np) return 0;
        if (sp.pages) { memcpy(np, sp.pages, sp.npages * sizeof(uint32_t)); IOFree(sp.pages, sp.cap * sizeof(uint32_t)); }
        sp.pages = np; sp.cap = ncap;
    }
    for (uint32_t w = 0; w < kVmPoolTotal / 32; w++) {
        if (vmPool[w] == 0xffffffffu) continue;
        uint32_t b = 0;
        while (vmPool[w] & (1u << b)) b++;
        vmPool[w] |= 1u << b;
        const uint32_t page = w * 32 + b;
        sp.pages[sp.npages++] = page;
        const uint64_t off = kVmTables + static_cast<uint64_t>(page) * 4096;
        rn_vram_zero_dwords(&gpu, off, 1024u);   // VRAM keeps its contents over a warm reboot
        return off;
    }
    return 0;
}

// The page table (PTB) that holds the PTE of the 4 KB page `vaPage`, walking PDB2, PDB1, PDB0 from the root; with `create` the missing directories
// and the table are made. A directory entry is the VRAM offset of the next table with the VALID bit (amdgpu_vm_pde_update, gmc_v11_0_get_vm_pde).
bool RedNaviProbe::vmPtb(int vmid, uint64_t vaPage, bool create, uint64_t *ptbOff) {   // vmid here is the address space
    uint64_t table = vmSpace[vmid].root;
    uint64_t badSlot = 0, badEntry = 0; int badShift = 0;
    for (int shift = 27; shift >= 9; shift -= 9) {
        const uint64_t slot = table + ((vaPage >> shift) & 0x1ff) * 8;
        uint64_t entry = rnRd64(&gpu, slot);
        if ((entry & 1) && ((entry & 0x0000FFFFFFFFF000ull) < kVmTables || (entry & 0x0000FFFFFFFFF000ull) >= kVmTables + static_cast<uint64_t>(kVmPoolTotal) * 4096) && !badSlot) { badSlot = slot; badEntry = entry; badShift = shift; }
        if (!(entry & 1)) {
            if (!create) return false;
            const uint64_t next = vmPageAlloc(vmid);
            if (!next) return false;
            entry = next | 1;
            rn_vm_write_pte(&gpu, slot - ((vaPage >> shift) & 0x1ff) * 8, static_cast<uint32_t>((vaPage >> shift) & 0x1ff), entry);
        }
        table = entry & 0x0000FFFFFFFFF000ull;
    }
    // A table outside the page-table pools would have PTEs written over whatever lives there (the scanout, in the observed case): refused, and the first offenders are
    // published as vm-bad-ptb so that the cause can be read off a boot.
    if (table < kVmTables || table >= kVmTables + static_cast<uint64_t>(kVmPoolTotal) * 4096) {
        static uint32_t bad;
        if (bad++ < 8) { char key[24]; snprintf(key, sizeof key, "vm-bad-ptb-%u", bad); char val[160]; snprintf(val, sizeof val, "vmid %d va page 0x%llx table 0x%llx shift %d slot 0x%llx entry 0x%llx", vmid, vaPage, table, badShift, badSlot, badEntry); setProperty(key, val); }
        return false;
    }
    *ptbOff = table;
    return true;
}

int RedNaviProbe::vmAlloc() {
    int space = -1;
    {
        RNLockGuard g(boLock);
        if (!gpuLive) return -1;
        for (uint32_t v = 1; v <= kVmSpaces; v++) if (!vmSpace[v].used) { space = static_cast<int>(v); break; }
        if (space < 0) return -1;
        if (!vmReady) {
            rn_vm_enable_contexts(&gpu, 0, kVmEnd - 1, 3, 1, kVmHw);
            vmReady = true;
        }
        vmSpace[space] = VmSpace {};
        vmSpace[space].used = true;                                       // reserved before releasing boLock
    }
    uint64_t root = 0;
    {
        RNLockGuard pg(vmPtLock);
        root = vmPageAlloc(space);
        if (!root) {
            VmSpace &sp = vmSpace[space];
            if (sp.pages) { IOFree(sp.pages, sp.cap * sizeof(uint32_t)); sp.pages = nullptr; sp.cap = 0; sp.npages = 0; }
        }
    }
    RNLockGuard g(boLock);
    if (!root) { vmSpace[space].used = false; return -1; }
    vmSpace[space].root = root;
    return space;
}

void RedNaviProbe::vmFree(int space) {
    if (space < 1 || space > static_cast<int>(kVmSpaces)) return;
    {
        RNLockGuard g(boLock);
        if (!vmSpace[space].used) return;
        vmidUnreserve(vmSlot, kVmHw, space);
        VmSpace &sp = vmSpace[space];
        if (sp.vmid > 0) {
            rn_vm_bind(&gpu, sp.vmid, 0);
            vmSlot[sp.vmid].space = 0;
            sp.vmid = 0;
        }
        sp.root = 0;
    }
    {
        RNLockGuard pg(vmPtLock);
        VmSpace &sp = vmSpace[space];
        for (uint32_t i = 0; i < sp.npages; i++) vmPool[sp.pages[i] / 32] &= ~(1u << (sp.pages[i] % 32));
        if (sp.pages) IOFree(sp.pages, sp.cap * sizeof(uint32_t));
        sp.pages = nullptr; sp.npages = 0; sp.cap = 0;
    }
    RNLockGuard g(boLock);
    vmSpace[space].used = false;
}

// A VMID for the work the connection is about to submit (amdgpu_vmid_grab): the one its space is bound to, else a free one, else the least recently used one whose space has nothing
// in flight (both queues' fences have reached everything that space submitted). A space that has waited 2 ms reserves one, so that programs with work always in flight cannot keep
// all seven (vmid_sched.h). The bind drops the TLBs of that VMID. The VMID stays pinned until the packets are in the ring (vmUnpin): from then on the space's own fence says whether
// it is busy.
int RedNaviProbe::vmGrab(int space, uint32_t waited) {
    RNLockGuard g(boLock);
    if (!gpuLive || space < 1 || !vmSpace[space].used) return -1;
    VmSpace &sp = vmSpace[space];
    const int v = vmidPick(vmSlot, kVmHw, space, sp.vmid, waited >= 2, [this](int o) { return !vmClient[o] || vmClient[o]->idle(); });
    if (v < 0) return -1;
    if (v != sp.vmid) {
        if (vmSlot[v].space) vmSpace[vmSlot[v].space].vmid = 0;
        rn_vm_bind(&gpu, v, sp.root);
        vmSlot[v].space = space;
        sp.vmid = v;
    }
    vmSlot[v].pins++;
    vmSlot[v].lastUse = ++vmTick;
    return v;
}

void RedNaviProbe::vmGiveUp(int space) {
    RNLockGuard g(boLock);
    vmidUnreserve(vmSlot, kVmHw, space);
}

void RedNaviProbe::vmUnpin(int vmid) {
    RNLockGuard g(boLock);
    if (vmid >= 1 && vmid <= static_cast<int>(kVmHw) && vmSlot[vmid].pins) vmSlot[vmid].pins--;
}

bool RedNaviProbe::vmMap(int vmid, int boIdx, uint32_t boPage, uint64_t vaPage, uint32_t pages) {
    const uint64_t *bus = nullptr;
    bool vram = false;
    uint64_t vramPa = 0;
    {
        RNLockGuard g(boLock);
        if (boIdx < 0 || boIdx >= static_cast<int>(kBoCap) || !bos[boIdx].size || bos[boIdx].dying) return false;
        bos[boIdx].mapRefs++;
        bus = bos[boIdx].bus;
        vram = bos[boIdx].dom != 0;                        // a VRAM buffer is contiguous: page i is at kRNVramMcBase + vramOff + i * 4096
        vramPa = bos[boIdx].vramOff;                       // the PTE of a local page holds the offset in VRAM, not the MC address (measured 2026-11-02: with 0x80_0000_0000 added the GPU's writes vanish)
        if (!vram && !bus) { bos[boIdx].mapRefs--; return false; }
    }
    // System pages of a program's address space are mapped MTYPE_NC, as Linux maps GTT buffers (gmc_v11_0_get_vm_pte): the GL2 caches them and does device-scope atomics
    // itself. With MTYPE_UC an atomic on host memory goes out as a PCIe AtomicOp. PCIe has only FetchAdd, Swap and CAS: SUB, AND, OR, XOR, MIN and MAX were dropped without an
    // error, and the others took a round trip each (measured on the RX 7800 XT, 2026-12-27: 65536 adds 7.96 ms, with MTYPE_NC 0.01 ms and every operation right). Coherence: each
    // job starts with an ACQUIRE_MEM that invalidates the GL2 and ends with a RELEASE_MEM that writes it back (gfx11.cpp). The GART keeps MTYPE_UC. Boot-arg
    // rednavi_userptr_uc=1 forces MTYPE_UC.
    static int ucUserptr = -1;
    if (ucUserptr < 0) { uint32_t v = 0; bootArg("rednavi_userptr_uc", &v, sizeof(v)); ucUserptr = v == 1; }
    const bool ncData = !ucUserptr;
    bool ok = true;
    {
        RNLockGuard pg(vmPtLock);
        uint64_t ptb = 0;
        uint32_t done = 0;
        uint64_t ptes[64];
        while (done < pages) {
            const uint64_t vp = vaPage + done;
            const uint32_t idx = static_cast<uint32_t>(vp & 0x1ffu);
            if (done == 0 || idx == 0) { if (!vmPtb(vmid, vp, true, &ptb)) { ok = false; break; } }
            uint32_t run = 512u - idx;
            if (run > pages - done) run = pages - done;
            if (run > 64u) run = 64u;
            for (uint32_t j = 0; j < run; j++) {
                const uint32_t bp = boPage + done + j;
                ptes[j] = vram ? rn_vram_pte(vramPa + static_cast<uint64_t>(bp) * 4096) : ncData ? rn_system_pte_nc(bus[bp]) : rn_system_pte(bus[bp]);
            }
            rn_vram_wr_ptes(&gpu, ptb + static_cast<uint64_t>(idx) * 8u, ptes, run);
            done += run;
        }
        if (!ok) {                                       // leave nothing half mapped
            uint32_t p = 0;
            while (p < done) {
                const uint64_t vp = vaPage + p;
                const uint32_t idx = static_cast<uint32_t>(vp & 0x1ffu);
                uint32_t run = 512u - idx;
                if (run > done - p) run = done - p;
                if (vmPtb(vmid, vp, false, &ptb)) rn_vram_zero_dwords(&gpu, ptb + static_cast<uint64_t>(idx) * 8u, run * 2u);
                p += run;
            }
        }
    }
    RNLockGuard g(boLock);
    if (boIdx >= 0 && boIdx < static_cast<int>(kBoCap) && bos[boIdx].mapRefs > 0) bos[boIdx].mapRefs--;
    if (vmSpace[vmid].vmid > 0) rn_vm_flush(&gpu, vmSpace[vmid].vmid);         // an unbound space is flushed when a VMID is bound to it
    return ok;
}

void RedNaviProbe::vmUnmap(int vmid, uint64_t vaPage, uint32_t pages) {
    {
        RNLockGuard pg(vmPtLock);
        uint64_t ptb = 0;
        uint32_t p = 0;
        while (p < pages) {
            const uint64_t vp = vaPage + p;
            const uint32_t idx = static_cast<uint32_t>(vp & 0x1ffu);
            uint32_t run = 512u - idx;
            if (run > pages - p) run = pages - p;
            if (vmPtb(vmid, vp, false, &ptb)) rn_vram_zero_dwords(&gpu, ptb + static_cast<uint64_t>(idx) * 8u, run * 2u);
            p += run;
        }
    }
    RNLockGuard g(boLock);
    if (vmSpace[vmid].vmid > 0) rn_vm_flush(&gpu, vmSpace[vmid].vmid);
}

int RedNaviProbe::createHostBo(uint32_t size, bool writeCombine, bool gart, IOMemoryDescriptor *umd, bool privileged) {
    if (size == 0 || size > kBoMaxBytes) return -1;
    size = (size + 4095u) & ~4095u;
    const uint32_t pages = size / 4096;
    const uint64_t limit = (!privileged && boBudget >= (1024ull << 20)) ? (boBudget - (512ull << 20)) : boBudget;
    // Fast pre-check under boLock before wiring pages, then wire/DMA-map outside boLock for non-GART BOs so
    // WindowServer never blocks while another process wires a 24 MB 4K x420 IOSurface.
    if (!gart) {
        RNLockGuard g(boLock);
        int slot = -1;
        for (uint32_t i = 0; i < boCount; i++) if (!bos[i].size) { slot = static_cast<int>(i); break; }
        if (slot < 0 && boCount < kBoCap) slot = static_cast<int>(boCount);
        if (!gpuLive || !bos || slot < 0 || boBytes + size > limit) return -1;
    }
    IOBufferMemoryDescriptor *md = nullptr;
    IOMemoryDescriptor *mdAny;                               // what the DMA command and the page list are made from
    if (umd) {                                               // a caller's memory: wired for as long as the buffer lives, pages are the caller's
        if (umd->getLength() < size || umd->prepare() != kIOReturnSuccess) return -1;
        mdAny = umd;
    } else {
        md = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | (writeCombine ? kIOMapWriteCombineCache : 0), size, 4096);
        if (!md) return -1;
        md->prepare();
        memset(md->getBytesNoCopy(), 0, size);
        mdAny = md;
    }
    IODMACommand *dma = IODMACommand::withSpecification(kIODMACommandOutputHost64, 64, 0, IODMACommand::kMapped, 0, 1, nullptr, 0);
    if (!dma || dma->setMemoryDescriptor(mdAny) != kIOReturnSuccess) {
        if (dma) dma->release();
        if (umd) umd->complete(); else md->release();
        return -1;
    }
    uint64_t *bus = static_cast<uint64_t *>(IOMalloc(sizeof(uint64_t) * pages));
    if (!bus) {
        dma->complete(); dma->clearMemoryDescriptor(); dma->release();
        if (umd) umd->complete(); else md->release();
        return -1;
    }
    uint32_t n = 0;
    UInt64 off = 0;
    while (off < size) {
        IODMACommand::Segment64 segs[8] = {};
        UInt32 nseg = 8;
        if (dma->genIOVMSegments(&off, segs, &nseg) != kIOReturnSuccess || nseg == 0) break;
        for (UInt32 i = 0; i < nseg; i++)
            for (uint64_t p = 0; p < segs[i].fLength / 4096 && n < pages; p++)
                bus[n++] = segs[i].fIOVMAddr + p * 4096;
    }
    if (n != pages) {                                        // a short mapping: give up on this buffer
        IOFree(bus, sizeof(uint64_t) * pages);
        dma->complete(); dma->clearMemoryDescriptor(); dma->release();
        if (umd) umd->complete(); else md->release();
        return -1;
    }
    {
        RNLockGuard g(boLock);
        int slot = -1;
        for (uint32_t i = 0; i < boCount; i++) if (!bos[i].size) { slot = static_cast<int>(i); break; }
        if (slot < 0 && boCount < kBoCap) slot = static_cast<int>(boCount);
        if (gpuLive && bos && slot >= 0 && boBytes + size <= limit && (!gart || gartNextPage + pages <= 16384)) {
            if (gart) {
                uint32_t page = gartNextPage;
                for (uint32_t p = 0; p < pages; p++) rn_gart_map_page(&gpu, &gmcLive, page++, bus[p]);
                rn_gart_flush(&gpu);
            }
            const int idx = slot;
            if (static_cast<uint32_t>(slot) == boCount) boCount++;
            bos[idx] = {md, dma, gart ? 0x2000000000ull + static_cast<uint64_t>(gartNextPage) * 4096 : 0, size, bus, gart, nullptr, 0, 0, false, umd};
            if (gart) gartNextPage += pages;
            boBytes += size;
            return idx;
        }
    }
    IOFree(bus, sizeof(uint64_t) * pages);
    dma->complete(); dma->clearMemoryDescriptor(); dma->release();
    if (umd) umd->complete(); else md->release();
    return -1;
}

// A buffer in VRAM, from the device-local pool or, for `visible`, from the part of the aperture the CPU can reach. A visible buffer is cleared through the aperture; a device-local
// one is not (nothing but the GPU can write it: rn_uapi.h).
int RedNaviProbe::createVramBo(uint32_t size, bool visible) {
    if (size == 0 || size > kBoMaxBytes) return -1;
    size = (size + 4095u) & ~4095u;
    int slot = -1;
    uint64_t off = 0;
    {
        RNLockGuard g(boLock);
        for (uint32_t i = 0; i < boCount; i++) if (!bos[i].size) { slot = static_cast<int>(i); break; }
        if (slot < 0 && boCount < kBoCap) slot = static_cast<int>(boCount);
        if (!gpuLive || !bos || slot < 0) return -1;
        VramPool &pool = visible ? visPool : devPool;
        if (!pool.alloc(size, &off)) return -1;
        if (static_cast<uint32_t>(slot) == boCount) boCount++;
        // Reserve the slot and VRAM range under boLock, then map and zero visible BAR0 outside boLock so
        // another process allocating a visible VRAM slab never stalls WindowServer's vmGrab/RN_UC_SUBMIT.
        bos[slot] = {nullptr, nullptr, 0, size, nullptr, false, nullptr, off, visible ? RN_BO_VRAM_VISIBLE : RN_BO_VRAM};
    }
    if (!visible) return slot;
    IOMemoryDescriptor *vmd = bar0Mem ? IODeviceMemory::withSubRange(bar0Mem, off, size) : nullptr;
    IOMemoryMap *km = vmd ? vmd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (!km) {
        if (vmd) vmd->release();
        RNLockGuard g(boLock);
        visPool.release(off, size);
        bos[slot] = {};
        return -1;
    }
    // Zero with 64-bit stores instead of kernel memset (rep stosb): byte-by-byte stores over BAR0 take ~420 ms for 4 MB.
    volatile uint64_t *p = reinterpret_cast<volatile uint64_t *>(km->getVirtualAddress());
    const size_t n64 = size / sizeof(uint64_t);
    for (size_t i = 0; i < n64; i += 4) {
        p[i] = 0; p[i + 1] = 0; p[i + 2] = 0; p[i + 3] = 0;
    }
    km->release();
    {
        RNLockGuard g(boLock);
        bos[slot].vmd = vmd;
    }
    return slot;
}

// Surface 0 is the desktop's: RedNaviFB hands it to WindowServer, which keeps drawing into it. A program that presents uses the others (so that the desktop does not flash into its
// frames) and the display goes back to surface 0 when it leaves. Where they are: rn_scanout_layout.h.
uint64_t RedNaviProbe::scanoutStride() const {
    return rn_scanout_stride(selPitch, selMode.vactive);
}
uint32_t RedNaviProbe::scanoutSurfaces() const {
    if (inheritPipe) {
        if (!dcn321FlipEnabled) return 1;
        const uint64_t limit = (dcn321Pipe1Active && dcn321Pipe1ScanoutOff > kRNScanoutVramOff)
                                   ? (dcn321Pipe1ScanoutOff - kRNScanoutVramOff)
                                   : (kRNCursorVramOff - kRNScanoutVramOff);
        const uint64_t n = limit / scanoutStride();
        return n >= 2 ? 3 : static_cast<uint32_t>(1 + n);
    }
    return rn_scanout_surfaces(scanoutStride());
}

// A page flip, as hubp1_program_surface_flip_and_addr does it: vsync flip type (SURFACE_FLIP_TYPE 0, the value the pipe has), the high half of the address first and then the low
// half, which latches the pair for the next vertical update. Done when SURFACE_FLIP_PENDING is clear and the earliest address in use is the new one
// (hubp1_is_flip_pending). The pitch, size and format of the surface are those of the mode, which is why only surfaces of the current mode exist.
int RedNaviProbe::present(uint32_t surface, bool wait, uint32_t head) {
    uint32_t b2 = 0;
    if (inheritPipe && !dcn321FlipEnabled) return fbReady && surface == 0 ? 0 : -EINVAL;
    if (!fbReady || liveSwitch || head >= rn_stage::head_max || !stage.heads[head].on || surface >= scanoutPool() || !ipBase(kRNHwIdDmu, &b2, 2)) return -EINVAL;
    if (headDark(head)) { rn_stage::flipped(stage.heads[head], surface); return 0; }      // dualPlaneOn() starts with it
    b2 += head * kRNHubpStep;
    const uint64_t mc = kRNVramMcBase + scanoutOff(surface);
    const uint32_t flipCtl = (b2 + 0x61b) * 4, addr = (b2 + 0x60a) * 4, addrHi = (b2 + 0x60b) * 4, earliest = (b2 + 0x624) * 4, earliestHi = (b2 + 0x625) * 4;
    wr(flipCtl, rd(flipCtl) & ~(1u << 1));
    wr(addrHi, static_cast<uint32_t>(mc >> 32));
    wr(addr, static_cast<uint32_t>(mc));
    rn_stage::flipped(stage.heads[head], surface);
    if (inheritPipe && dcn321FlipEnabled) {
        const uint32_t fc = ++inheritFlipCount;
        if (fc == 1u || !(fc & 63u)) setProperty("inherit-flip-count", fc, 32);
    }
    if (!wait) return 0;
    for (int i = 0; i < 5000; i++) {                                         // up to 50 ms: three frames at 60 Hz
        if (!(rd(flipCtl) & (1u << 8)) && rd(earliest) == static_cast<uint32_t>(mc) && (rd(earliestHi) & 0xffffu) == static_cast<uint32_t>((mc >> 32) & 0xffffu)) return 0;
        IODelay(10);
    }
    return 1;
}

// The surface a head's HUBP reads now: its earliest address in use (HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE, the register present() waits on). -1 when it is none of the scanout surfaces.
int RedNaviProbe::scannedSurface(uint32_t head) {
    uint32_t b2 = 0;
    if (!fbReady || liveSwitch || headDark(head) || !ipBase(kRNHwIdDmu, &b2, 2)) return -1;
    b2 += head * kRNHubpStep;
    const uint64_t inUse = (static_cast<uint64_t>(rd((b2 + 0x625) * 4) & 0xffffu) << 32) | rd((b2 + 0x624) * 4);
    for (uint32_t i = 0; i < scanoutPool(); i++) if (inUse == kRNVramMcBase + scanoutOff(i)) return static_cast<int>(i);
    return -1;
}

int RedNaviProbe::createScanoutBo(uint32_t surface) {
    RNLockGuard g(boLock);
    int slot = -1;
    for (uint32_t i = 0; i < boCount; i++) if (!bos[i].size) { slot = static_cast<int>(i); break; }
    if (slot < 0 && boCount < kBoCap) slot = static_cast<int>(boCount);
    uint64_t off = 0, bytes = 0;
    if (inheritPipe && surface >= 3u && surface <= 5u) {
        const uint32_t p1 = surface - 3u;
        if (!dcn321Pipe1Active || !dcn321Pipe1Pitch || !dcn321Pipe1Mode.vactive) return -1;
        if (p1 > 0u && !dcn321Pipe1FlipEnabled) return -1;
        off = pipe1SurfaceOff(p1);
        bytes = (static_cast<uint64_t>(dcn321Pipe1Pitch) * 4 * dcn321Pipe1Mode.vactive + 4095) & ~4095ull;
    } else {
        if (surface >= scanoutPool()) return -1;               // 3 to 5: the second screen's, of the same size
        off = scanoutOff(surface);
        bytes = (static_cast<uint64_t>(selPitch) * 4 * selMode.vactive + 4095) & ~4095ull;
    }
    if (!gpuLive || !bos || slot < 0 || !bar0Mem || !fbReady || bytes == 0 || off + bytes > bar0Mem->getLength()) return -1;
    IOMemoryDescriptor *vmd = IODeviceMemory::withSubRange(bar0Mem, off, bytes);
    if (!vmd) return -1;
    if (static_cast<uint32_t>(slot) == boCount) boCount++;
    bos[slot] = {nullptr, nullptr, 0, static_cast<uint32_t>(bytes), nullptr, false, vmd, off, RN_BO_VRAM_VISIBLE, true};
    return slot;
}

// The MES bring-up result as ioreg properties (ioreg -rn RedNaviProbe -l -x). Out of line so that its name tables do not sit in sdmaTest's frame.
__attribute__((noinline)) void RedNaviProbe::publishMes(const struct rn_mes_result &mr) {
    static const char *const sn[] = {"step", "cntl", "p0_pc", "p1_pc", "kiq_active", "kiq_doorbell_ctl", "kiq_rptr", "sched_active", "ring_fence", "api_status", "hw_res_ok",
                                     "add_ok", "q_active", "q_doorbell_ctl", "fault_status", "sched_version", "kiq_version", "sched_rptr", "sched_wptr", "mepc", "mcause",
                                     "ring_fence_late", "p0_pc_end", "q_pipe", "q_queue"};
    const uint32_t sv[] = {mr.step, mr.cntl, mr.p0_pc, mr.p1_pc, mr.kiq_active, mr.kiq_doorbell_ctl, mr.kiq_rptr, mr.sched_active, mr.ring_fence, mr.api_status,
                           static_cast<uint32_t>(mr.hw_res_ok), static_cast<uint32_t>(mr.add_ok), mr.q_active, mr.q_doorbell_ctl, mr.fault_status, mr.sched_version,
                           mr.kiq_version, mr.sched_rptr, mr.sched_wptr, mr.mepc, mr.mcause, mr.ring_fence_late, mr.p0_pc_end, mr.q_pipe, mr.q_queue};
    rnPublish(this, "mes-start", sn, sv, sizeof(sv) / sizeof(sv[0]));
    static const char *const vn[] = {"sched", "kiq", "bootload", "rlc_srm", "cp_stat", "cp_me_cntl", "mec_cntl", "rlc_sched", "hqd_active"};
    const uint32_t vv[] = {mr.fw_ver0, mr.fw_ver1, mr.bootload, mr.rlc_srm, mr.cp_stat0, mr.cp_me_cntl, mr.mec_cntl, mr.rlc_sched, mr.hqd_active};
    rnPublish(this, "mes-fw-version", vn, vv, sizeof(vv) / sizeof(vv[0]));
    static const char *const isn[] = {"cntl", "rlc_sched", "pc0", "pc1", "act0", "act1", "db0", "db1", "mec_active", "bootload"};
    rnPublish(this, "mes-init", isn, mr.init_state, 10);
    static const char *const hn[] = {"pqb", "pqb_hi", "mqdb", "pqc", "dbc", "rptr", "wptr", "act", "rptr_rep", "wptr_poll"};
    rnPublish(this, "mes-sched-hqd", hn, mr.sched_hqd, 10);
    static const char *const fn[] = {"lo32", "hi32"};
    rnPublish(this, "mes-fault-addr", fn, mr.fault_addr, 2);
    static const char *const rn[] = {"d0", "d1", "d2", "d3", "rptr_w", "wptr_w", "fence", "api"};
    rnPublish(this, "mes-ring-head", rn, mr.ring_head, 8);
    static const char *const ktn[] = {"a_scratch", "a_pc", "b_scratch", "b_pc", "c_scratch", "c_pc"};
    rnPublish(this, "mes-kiq-test", ktn, mr.ktest, 6);
    static const char *const pn[] = {"cleaner", "flags"};
    static const char *const bn[] = {"gc0", "gc1", "gc2", "gc3", "mmhub0", "mmhub1", "mmhub2", "oss0", "oss1"};
    const uint32_t bv[] = {gpu.reg_offset[RN_GC_HWIP][0][0], gpu.reg_offset[RN_GC_HWIP][0][1], gpu.reg_offset[RN_GC_HWIP][0][2], gpu.reg_offset[RN_GC_HWIP][0][3],
                           gpu.reg_offset[RN_MMHUB_HWIP][0][0], gpu.reg_offset[RN_MMHUB_HWIP][0][1], gpu.reg_offset[RN_MMHUB_HWIP][0][2],
                           gpu.reg_offset[RN_OSSSYS_HWIP][0][0], gpu.reg_offset[RN_OSSSYS_HWIP][0][1]};
    rnPublish(this, "mes-bases", bn, bv, 9);   // the register bases SET_HW_RESOURCES gave the MES
}

// The memory image of the compute queue (MQD at VRAM 0x0C022000): the dwords the firmware may save and restore the queue state through.
void RedNaviProbe::mqdSnapshot(const char *property) {
    static const uint32_t dw[12] = {130, 132, 136, 137, 138, 139, 143, 145, 162, 167, 182, 183};
    static const char *nm[12] = {"active", "persist", "pq_base_lo", "pq_base_hi", "rptr", "rptr_addr_lo", "doorbell_ctl", "pq_control", "mqd_control", "eop_control", "wptr_lo", "wptr_hi"};
    uint32_t v[12];
    for (int i = 0; i < 12; i++) v[i] = rn_vram_rd32(&gpu, 0x0C022000ull + dw[i] * 4);
    rnPublish(this, property, nm, v, 12);
}

void RedNaviProbe::watchStep() {
    uint32_t d1[11], d2[8];
    rn_compute_diag(&gpu, d1);
    rn_compute_diag2(&gpu, d2);
    const uint32_t cur[5] = {d2[0], d2[6], d2[1], d1[0], d1[1]};   // doorbell control, pq control, pq status, rptr, wptr
    const bool first = watchTick == 0;
    bool changed = first;
    // the rptr/wptr move with the work; the control state is what must not change by itself
    if (cur[0] != watchPrev[0] || cur[1] != watchPrev[1] || cur[2] != watchPrev[2]) changed = true;
    {   // the PCI command register (bit 2: bus master) and status, at every change and at the start
        const uint32_t cmd = pci->configRead16(kIOPCIConfigCommand), st = pci->configRead16(kIOPCIConfigStatus);
        if (first || cmd != watchPciCmd) {
            const char *pn[3] = {"tick", "command", "status"};
            uint32_t pv[3] = {watchTick, cmd, st};
            rnPublish(this, first ? "pci-cmd-start" : "pci-cmd-changed", pn, pv, 3);
            watchPciCmd = cmd;
        }
    }
    if (first) mqdSnapshot("queue-mqd-before");
    if (changed && !first && watchEvents < 8 && watchEvents == 1) mqdSnapshot("queue-mqd-after");
    if (changed && watchEvents < 8) {
        uint32_t *e = watchLog[watchEvents++];
        e[0] = watchTick; e[1] = cur[0]; e[2] = cur[1]; e[3] = cur[2]; e[4] = cur[3]; e[5] = cur[4]; e[6] = d1[3];
        char names[56][16];
        const char *np[56];
        uint32_t vals[56];
        for (uint32_t k = 0; k < watchEvents; k++)
            for (int j = 0; j < 7; j++) {
                static const char *f[7] = {"tick", "dbctl", "pqctl", "pqst", "rptr", "wptr", "cpstat"};
                snprintf(names[k * 7 + j], 16, "e%u_%s", k, f[j]);
                np[k * 7 + j] = names[k * 7 + j];
                vals[k * 7 + j] = watchLog[k][j];
            }
        rnPublish(this, "queue-watch", np, vals, watchEvents * 7);
    }
    for (int i = 0; i < 5; i++) watchPrev[i] = cur[i];
    // Timed resubmissions of the same command buffer from the kernel (10, 30 and 80 s after the test): does an idle queue still work
    // without a user client in between? The result is read 2 s later.
    if (watchBoA >= 0 && watchBoB >= 0 && !keepAlive) {
        volatile uint32_t *B = static_cast<volatile uint32_t *>(bos[watchBoB].md->getBytesNoCopy());
        static const uint32_t at[3] = {40, 120, 320};
        for (uint32_t k = 0; k < 3; k++) {
            if (watchTick == at[k]) {
                B[0] = 0xDEAD0000u; B[1] = 0;
                resubLog[k][0] = at[k];
                uint32_t ib[48];
                (void)ib;
                rn_gc_safe_mode(&gpu, 1);
                // the command buffer in buffer A is still intact; run it again with a new fence value
                rn_compute_submit_ib(&gpu, kRNVramMcBase, computeRingOff, 4096, bos[watchBoA].gpuVa, watchIbDwords, bos[watchBoB].gpuVa + 4, 0xBEEF0000u + k, 0);
            }
            if (watchTick == at[k] + 8) {
                resubLog[k][1] = B[0]; resubLog[k][2] = B[1];
                resubLog[k][3] = d2[0]; resubLog[k][4] = d1[0]; resubLog[k][5] = d1[1]; resubLog[k][6] = d2[6];
                rn_gc_safe_mode(&gpu, 0);
                resubCount = k + 1;
                const char *f[7] = {"tick", "b0", "b1", "dbctl", "rptr", "wptr", "pqctl"};
                char names[21][16];
                const char *np[21];
                uint32_t vals[21];
                for (uint32_t kk = 0; kk < resubCount; kk++)
                    for (int j = 0; j < 7; j++) { snprintf(names[kk * 7 + j], 16, "r%u_%s", kk, f[j]); np[kk * 7 + j] = names[kk * 7 + j]; vals[kk * 7 + j] = resubLog[kk][j]; }
                rnPublish(this, "queue-resubmit", np, vals, resubCount * 7);
            }
        }
    }
    if (keepAlive && watchBoA >= 0 && watchBoB >= 0 && watchTick >= 4 && watchTick < 440) {
        volatile uint32_t *B = static_cast<volatile uint32_t *>(bos[watchBoB].md->getBytesNoCopy());
        if (kaSent && B[1] == 0xCAFE0000u + kaSent) kaOk++;                       // the previous one finished
        else if (kaSent && !kaFirstFail) { kaFirstFail = watchTick; kaDbctl = d2[0]; }
        if (!kaFirstFail) {
            kaSent++;
            B[0] = 0xDEAD0000u;
            rn_compute_submit_ib(&gpu, kRNVramMcBase, computeRingOff, 4096, bos[watchBoA].gpuVa, watchIbDwords, bos[watchBoB].gpuVa + 4, 0xCAFE0000u + kaSent, 0);
        }
        const char *kn[5] = {"sent", "ok", "first_fail_tick", "dbctl_at_fail", "tick"};
        uint32_t kv[5] = {kaSent, kaOk, kaFirstFail, kaDbctl, watchTick};
        if ((watchTick & 7) == 0 || kaFirstFail) rnPublish(this, "keepalive", kn, kv, 5);
    }
    watchTick++;
    if (watchTimer && watchTick < 480) watchTimer->setTimeoutMS(250);
}

void RedNaviProbe::sdmaTest() {
    uint32_t arg = 0;
    if (!bootArg("rednavi_sdma_test", &arg, sizeof(arg)) || arg != 1) { setProperty("sdma-skip", "rednavi_sdma_test is not 1"); return; }
    uint32_t gc1 = 0;
    if (!ipBase(kRNHwIdGc, &gc1, 1)) { setProperty("sdma-skip", "no GC base in the discovery table"); return; }
    uint32_t boot = rd((gc1 + 0x4e82) * 4);
    if (!(boot & 0x80000000u)) { IOLog("RedNavi: SDMA test: the RLC has not booted (BOOTLOAD_STATUS 0x%08x), skipping\n", boot); setProperty("sdma-skip", "the RLC has not booted (BOOTLOAD_STATUS bit 31 clear)"); return; }
    // With the SMU features on, GFXOFF powers the graphics block down when it is idle and its registers read back as zero (the SDMA
    // status did). Linux brackets register access with amdgpu_gfx_off_ctrl; here GFXOFF is simply disallowed for the test.
    struct rn_device *adev = &gpu;                                         // the RREG32 macros expect this name
    pci->setBusMasterEnable(true);                                         // the GPU reads and writes host memory (GART buffers, interrupt vectors)
    // The IP bases are only known once the discovery table is parsed, which is after rn_device_init in start(): fill them in here.
    // (They were all 0 until now, so every macro access in this test hit the wrong register.)
    for (uint32_t i = 0; i < 4; i++) ipBase(kRNHwIdGc, &gpu.reg_offset[RN_GC_HWIP][0][i], i);
    ipBase(kRNHwIdMp1, &gpu.reg_offset[RN_MP1_HWIP][0][0]);
    ipBase(RN_HWID_THM, &gpu.reg_offset[RN_THM_HWIP][0][0]);
    for (uint32_t i = 0; i < 2; i++) ipBase(kRNHwIdOsssys, &gpu.reg_offset[RN_OSSSYS_HWIP][0][i], i);
    for (uint32_t i = 0; i < 5; i++) ipBase(kRNHwIdMmhub, &gpu.reg_offset[RN_MMHUB_HWIP][0][i], i);   // SET_HW_RESOURCES hands these to the MES
    gpu.mmhub_reg_delta = (disc && rn_mmhub_is_302(static_cast<const uint8_t *>(disc->getBytesNoCopy()), disc->getLength())) ? -0x80 : 0;
    for (uint32_t i = 0; i < 6; i++) ipBase(kRNHwIdNbif, &gpu.reg_offset[RN_NBIO_HWIP][0][i], i);
    // After the features are enabled the SMU may be busy for a while with C2PMSG_90 at 0: wait for it (up to 10 s) and record how long.
    {
        const char *sn[2] = {"c2pmsg_90", "sdma_version"};
        uint32_t sv[2] = {RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90), rd(0x1295 * 4)};
        rnPublish(this, "sdma-start", sn, sv, 2);
    }
    uint32_t waitedMs = 0;
    // Not while the SDMA is up (SDMA0_VERSION nonzero): the mailbox reads 0 from here on, and the block went dark during this wait.
    while (rd(0x1295 * 4) == 0 && waitedMs < 10000 && RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90) == 0) { IOSleep(1); waitedMs++; }
    {
        const char *wn[1] = {"smu_idle_wait_ms"};
        uint32_t wv[1] = {waitedMs};
        rnPublish(this, "sdma-wait", wn, wv, 1);
    }
    uint32_t goResult = 0, goResp = 0, c66 = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_66), c82 = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_82), c90 = RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90);
    uint32_t trace[6] = {rd(0x1295 * 4), 0, 0, 0, 0, 0};   // SDMA0_VERSION after: start, GetSmuVersion, DisallowGfxOff, vram writes, gfxhub, test
    uint32_t verResult = 0, verResp = 0;
    int ver = rn_smu13_send(&gpu, PPSMC_MSG_GetSmuVersion, 0, &verResult, &verResp, 500000);   // is the SMU still answering at all?
    {
        const char *sn[6] = {"c2pmsg_66", "c2pmsg_82", "c2pmsg_90", "version_rc", "version_resp", "version"};
        uint32_t sv[6] = {c66, c82, c90, static_cast<uint32_t>(ver), verResp, verResult};
        rnPublish(this, "sdma-smu", sn, sv, 6);
    }
    trace[1] = rd(0x1295 * 4);
    int go = rn_smu13_send(&gpu, PPSMC_MSG_DisallowGfxOff, 0, &goResult, &goResp, 500000);
    if (go == 0 && goResp == PPSMC_Result_OK) gfxOffAllowed = false;
    IOLog("RedNavi: SDMA test: DisallowGfxOff rc %d response 0x%x\n", go, goResp);
    IOSleep(20);
    trace[2] = rd(0x1295 * 4);
    {
        uint32_t gc0 = 0;
        ipBase(kRNHwIdGc, &gc0, 0);
        uint32_t dn[6] = {static_cast<uint32_t>(go), goResp, rd((gc0 + 0xda4) * 4), rd((gc1 + 0x4e6b) * 4), rd((gc0 + 0xf40) * 4), rd((gc1 + 0x4c00) * 4)};
        const char *dnn[6] = {"gfxoff_rc", "gfxoff_resp", "grbm_status", "rlc_gpm_stat", "cp_stat", "rlc_cntl"};
        rnPublish(this, "sdma-pre", dnn, dn, 6);
    }
    // VRAM offsets: the first ~8 MB hold the firmware boot framebuffer that macOS draws into, the scanout is at 0x08000000, so the
    // engines work at 192 MB: page table 0x0C100000, default and fault pages 0x0C200000/0x0C201000, SDMA ring 0x0C000000, target 0x0C002000.
    // The GART window: 16384 pages (64 MB) at GPU address 0x2000000000 (outside the VRAM aperture), the page table at VRAM 0x0C100000.
    const uint64_t kGartVa = 0x2000000000ull;
    // End of the VRAM aperture: what the VBIOS left in FB_LOCATION_TOP (16 MB units; 0x83ff on the RX 7800 XT, which is base + 16 GB - 1), not a 16 GB constant, so that a board with
    // less memory gets its own end. The 16 GB value stays as the fallback when the register reads back something that cannot be a top for this base.
    uint64_t fbEnd = kRNVramMcBase + 0x3FFFFFFFFull;
    {
        const uint32_t top = RREG32_SOC15(RN_GC, 0, regGCMC_VM_FB_LOCATION_TOP);
        if (top >= (kRNVramMcBase >> 24) && top != 0xFFFFFFFFu && ((static_cast<uint64_t>(top) + 1) << 24) - 1 <= fbEnd) fbEnd = ((static_cast<uint64_t>(top) + 1) << 24) - 1;
    }
    struct rn_gmc gmc = {kRNVramMcBase, fbEnd, kGartVa, kGartVa + 16384ull * 4096 - 1, 0x0C100000, 0x0C200000, 0x0C201000};
    
    // Does CPU access to VRAM through MM_INDEX/MM_DATA survive the memory hub being switched on? Two probe locations, read right
    // after writing and again 50 ms later, before and after rn_gfxhub_enable.
    uint32_t pt[8] = {};
    rn_vram_wr32(&gpu, 0x0C000000, 0xA1A1A1A1u); rn_vram_wr32(&gpu, 0x0C002000, 0xB2B2B2B2u);
    pt[0] = rn_vram_rd32(&gpu, 0x0C000000); pt[1] = rn_vram_rd32(&gpu, 0x0C002000);
    IOSleep(50);
    pt[2] = rn_vram_rd32(&gpu, 0x0C000000); pt[3] = rn_vram_rd32(&gpu, 0x0C002000);
    trace[3] = rd(0x1295 * 4);
    // Proof that the 11.0.3 hub offsets are right: before we write anything, FB_LOCATION_BASE/TOP should hold what the VBIOS left (0x8000/0x83ff).
    const uint32_t fbBefore = RREG32_SOC15(RN_GC, 0, regGCMC_VM_FB_LOCATION_BASE), fbTopBefore = RREG32_SOC15(RN_GC, 0, regGCMC_VM_FB_LOCATION_TOP);
    rn_gart_clear(&gpu, &gmc);
    // Opt-in (rednavi_gart_test=1): four pages of host memory, mapped into the GART before the hub is switched on.
    uint32_t gartArg = 0;
    const bool gartTest = bootArg("rednavi_gart_test", &gartArg, sizeof(gartArg)) && gartArg == 1;
    if (gartTest && !hostBuf) {
        hostBuf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 4 * 4096, 4096);
        if (hostBuf) {
            hostBuf->prepare();
            memset(hostBuf->getBytesNoCopy(), 0, 4 * 4096);
            hostDma = IODMACommand::withSpecification(kIODMACommandOutputHost64, 64, 0, IODMACommand::kMapped, 0, 1, nullptr, 0);
            if (hostDma && hostDma->setMemoryDescriptor(hostBuf) == kIOReturnSuccess) {
                IODMACommand::Segment64 seg = {};
                UInt64 off = 0;
                UInt32 nseg = 1;
                if (hostDma->genIOVMSegments(&off, &seg, &nseg) == kIOReturnSuccess && nseg == 1) {
                    hostBus = seg.fIOVMAddr;
                    hostBusLen = static_cast<uint32_t>(seg.fLength);
                }
            }
            const char *hn[5] = {"buf_ok", "dma_ok", "bus_lo", "bus_hi", "seg_len"};
            uint32_t hv[5] = {1, hostDma != nullptr, static_cast<uint32_t>(hostBus), static_cast<uint32_t>(hostBus >> 32), hostBusLen};
            rnPublish(this, "gart-info", hn, hv, 5);
        }
        for (uint32_t pg = 0; hostBus && pg < 4 && (pg + 1) * 4096u <= hostBusLen; pg++) rn_gart_map_page(&gpu, &gmc, pg, hostBus + pg * 4096ull);
    }
    this->trace("sdma: gfxhub enable");
    rn_gfxhub_enable(&gpu, &gmc);
    this->trace("sdma: mmhub");
    {   // mmhub_v3_0_gart_enable after the gfxhub, as gmc_v11_0_gart_enable does; before/after of its main registers go to "mmhub-gart". rednavi_mmhub=1, or rednavi_vcn > 0
        // (the VCN reaches memory through the MMHUB).
        uint32_t mm = 0, vcnArg = 0;
        const bool wantMm = (bootArg("rednavi_mmhub", &mm, sizeof(mm)) && mm == 1) || (bootArg("rednavi_vcn", &vcnArg, sizeof(vcnArg)) && vcnArg > 0);
        if (wantMm) {
            uint32_t before[8], after[8], all[16];
            rn_mmhub_state(&gpu, before);
            rn_mmhub_enable(&gpu, &gmc);
            rn_mmhub_state(&gpu, after);
            for (int i = 0; i < 8; i++) { all[i] = before[i]; all[8 + i] = after[i]; }
            static const char *mn[16] = {"b_ctx0", "b_tlb", "b_l2", "b_ptb", "b_start", "b_end", "b_fault", "b_faddr", "a_ctx0", "a_tlb", "a_l2", "a_ptb", "a_start", "a_end", "a_fault", "a_faddr"};
            rnPublish(this, "mmhub-gart", mn, all, 16);
        }
    }
    gmcLive = gmc;
    {   // the VRAM the allocator hands out (docs/COMPAT.md, "VRAM buffers"). Device-local: above the user page-table pools (kVmTables + 7 x 16 MB) to 15.25 GB, below the PSP
        // TMR at 15.5 GB and the discovery table at the end. CPU-visible: the free parts of the PCI aperture, between the scanout (4K fits in 34 MB from 0x08000000) and the
        // kernel tables at 0x0C000000, and above those (the MES area and the GART table end well before 0x0D000000) and the 38 MB kept for display surfaces 1 and 2 of large modes
        // (rn_scanout_layout.h) up to the aperture's end.
        bar0Mem = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNVramBar * 4);
        const uint64_t apLen = bar0Mem ? static_cast<uint64_t>(bar0Mem->getLength()) : 0;
        // The pool ends 256 MB below the PSP TMR (the 7800 XT: TMR at 15.5 GB, pool end 0x3D0000000); a board without a known TMR offset keeps 768 MB free at the top.
        const uint64_t devTop = (board && board->psp_tmr_mb ? static_cast<uint64_t>(board->psp_tmr_mb) << 20 : (static_cast<uint64_t>(vramMbytes) << 20) - 0x20000000ull) - 0x10000000ull;
        const uint64_t devBase = kVmTables + static_cast<uint64_t>(kVmPoolTotal) * 4096;
        VramPool *const pools[] = {&devPool, &visPool};
        for (VramPool *p : pools)
            if (!p->seg) p->seg = static_cast<VramPool::Seg *>(IOMalloc(sizeof(VramPool::Seg) * VramPool::kMax));   // null: the pool stays empty and buffers go to host memory
        if (devTop > devBase) devPool.add(devBase, devTop - devBase);
        if (apLen >= 0x10000000ull) {
            if (inheritPipe) {     // a Navi 33 board on the GOP's pipe: Pipe 1's cursor and flip surfaces sit behind Pipe 0's cursor, and no high display surfaces are kept
                visPool.add(kRNPipe1FlipVramEnd, kRNKernelVramOff - kRNPipe1FlipVramEnd);
                visPool.add(kRNHighVramOff, kRNApertureEnd - kRNHighVramOff);
            } else {
                visPool.add(kRNCursorVramOff + kRNCursorVramSize, kRNKernelVramOff - (kRNCursorVramOff + kRNCursorVramSize));
                visPool.add(kRNVisPoolHighOff, kRNApertureEnd - kRNVisPoolHighOff);
            }
        }
        IOLog("RedNavi: VRAM allocator: %llu MB device-local, %llu MB CPU-visible\n", (uint64_t)(devPool.totalPages >> 8), (uint64_t)(visPool.totalPages >> 8));
    }
    gpuLive = true;
    trace[4] = rd(0x1295 * 4);
    {   // do the GCVM writes stick? (they read 0 on a healthy Linux system too, so this may tell nothing)
        const char *gn[10] = {"l2_cntl", "ctx0_cntl", "aperture_low", "aperture_high", "l1_tlb", "pt_base_lo", "pt_end_lo", "fb_base", "fb_base_before", "fb_top_before"};
        uint32_t gv[10] = {RREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL), RREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_CNTL),
                          RREG32_SOC15(RN_GC, 0, regGCMC_VM_SYSTEM_APERTURE_LOW_ADDR), RREG32_SOC15(RN_GC, 0, regGCMC_VM_SYSTEM_APERTURE_HIGH_ADDR),
                          RREG32_SOC15(RN_GC, 0, regGCMC_VM_MX_L1_TLB_CNTL), RREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32),
                          RREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32), RREG32_SOC15(RN_GC, 0, regGCMC_VM_FB_LOCATION_BASE), fbBefore, fbTopBefore};
        rnPublish(this, "gcvm-readback", gn, gv, 10);
    }
    rn_vram_wr32(&gpu, 0x0C000000, 0xC3C3C3C3u); rn_vram_wr32(&gpu, 0x0C002000, 0xD4D4D4D4u);
    pt[4] = rn_vram_rd32(&gpu, 0x0C000000); pt[5] = rn_vram_rd32(&gpu, 0x0C002000);
    IOSleep(50);
    pt[6] = rn_vram_rd32(&gpu, 0x0C000000); pt[7] = rn_vram_rd32(&gpu, 0x0C002000);
    {
        const char *pn[8] = {"before_now_0", "before_now_2", "before_50ms_0", "before_50ms_2", "after_now_0", "after_now_2", "after_50ms_0", "after_50ms_2"};
        rnPublish(this, "vram-persist", pn, pt, 8);
    }
    IOLog("RedNavi: SDMA test: GFXHUB enabled, starting SDMA0\n");
    static struct rn_sdma_result res;   // static: sdmaTest runs once, and a 16 KB kernel stack cannot be widened
    rn_sdma0_test(&gpu, kRNVramMcBase, 0x0C000000, 4096, 0x0C002000, &res);   // MC addresses, through the system aperture
    trace[5] = rd(0x1295 * 4);
    {   // Did the write land somewhere else (fault default pages, an offset by the FB base)? Look for it in the whole work area.
        uint32_t hits[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}, n = 0;
        for (uint64_t o = 0x0C000000ull; o < RN_SMU_DRIVER_TABLE_OFF && n < 4; o += 4)
            if (rn_vram_rd32(&gpu, o) == 0xDEADBEEFu) hits[n++] = static_cast<uint32_t>(o);
        const char *hn[5] = {"hit0", "hit1", "hit2", "hit3", "target_after"};
        uint32_t hv[5] = {hits[0], hits[1], hits[2], hits[3], rn_vram_rd32(&gpu, 0x0C002000)};
        rnPublish(this, "sdma-scan", hn, hv, 5);
    }
    {
        const char *tn[10] = {"start", "after_version_msg", "after_gfxoff_msg", "after_vram", "after_gfxhub", "after_test",
                              "gc_base0", "gc_base1", "gc_base2", "macro_version"};
        uint32_t tv[10] = {trace[0], trace[1], trace[2], trace[3], trace[4], trace[5], gpu.reg_offset[RN_GC_HWIP][0][0],
                           gpu.reg_offset[RN_GC_HWIP][0][1], gpu.reg_offset[RN_GC_HWIP][0][2],
                           rn_rreg32(&gpu, gpu.reg_offset[RN_GC_HWIP][0][0] + 0x35)};
        rnPublish(this, "sdma-trace", tn, tv, 10);
    }
    IOLog("RedNavi: SDMA test: step %u, value 0x%08x, RPTR 0x%x WPTR 0x%x F32_CNTL 0x%08x RB_CNTL 0x%08x -> %s\n", res.step, res.value, res.rptr, res.wptr, res.f32_cntl, res.rb_cntl, res.ok ? "OK" : "FAILED");
    const char *n[25] = {"ok", "step", "value", "pre_value", "rptr", "wptr", "f32_cntl", "rb_cntl", "fault_status", "fault_addr_lo", "fault_addr_hi", "sdma_status", "sdma_status1", "ctx_status",
                         "version", "cntl", "power_cntl", "checksum", "freeze", "chicken", "program", "ring0", "ring3", "rptr_shadow", "wptr_shadow"};
    uint32_t v[25] = {static_cast<uint32_t>(res.ok), res.step, res.value, res.pre_value, res.rptr, res.wptr, res.f32_cntl, res.rb_cntl, res.fault_status, res.fault_addr_lo, res.fault_addr_hi, res.sdma_status, res.sdma_status1, res.ctx_status,
                      res.version, res.cntl, res.power_cntl, res.checksum, res.freeze, res.chicken, res.program, res.ring0, res.ring3, res.rptr_shadow, res.wptr_shadow};
    rnPublish(this, "sdma-test", n, v, 25);

    if (gartTest && hostBus) {
        // System memory through the GART: SDMA writes a dword into the host page, and copies another one from it into VRAM.
        volatile uint32_t *host = static_cast<volatile uint32_t *>(hostBuf->getBytesNoCopy());
        host[0] = 0xAAAA0000u; host[1] = 0x55667788u;
        const uint64_t vramDst = 0x0C0A0000;
        rn_vram_wr32(&gpu, vramDst, 0);
        const uint64_t dstMc = kRNVramMcBase + vramDst;
        const uint32_t pkt[12] = {
            2u, lower_32_bits(kGartVa), upper_32_bits(kGartVa), 0u, 0x11223344u,                       // WRITE_LINEAR one dword to host[0]
            1u, 3u, 0u, lower_32_bits(kGartVa + 4), upper_32_bits(kGartVa + 4), lower_32_bits(dstMc), upper_32_bits(dstMc),   // COPY_LINEAR 4 bytes host[1] to VRAM
        };
        static struct rn_sdma_run_result sr;   // static: sdmaTest runs once, and a 16 KB kernel stack cannot be widened
        rn_sdma0_run(&gpu, kRNVramMcBase, 0x0C0B0000, 4096, pkt, 12, &sr);
        const char *gn2[12] = {"run_ok", "rptr", "wptr", "host0", "host1", "vram_dst", "fault_status", "fault_addr_lo", "fault_addr_hi", "write_ok", "copy_ok", "rptr_shadow"};
        uint32_t gv2[12] = {static_cast<uint32_t>(sr.ok), sr.rptr, sr.wptr, host[0], host[1], rn_vram_rd32(&gpu, vramDst), sr.fault_status, sr.fault_addr_lo,
                            sr.fault_addr_hi, host[0] == 0x11223344u, rn_vram_rd32(&gpu, vramDst) == 0x55667788u, sr.rptr_shadow};
        rnPublish(this, "gart-test", gn2, gv2, 12);

        // The hub is on: a page is mapped at run time, used, then pointed at another host page and flushed. The second write must land
        // in the new page; a stale translation would put it in the old one. Finally the PTE is removed again.
        {
            volatile uint32_t *h = static_cast<volatile uint32_t *>(hostBuf->getBytesNoCopy());   // 1024 dwords per page
            h[3 * 1024] = 0x0; h[2 * 1024 + 1] = 0x0;
            const uint64_t va = kGartVa + 8 * 4096;
            int f1 = rn_gart_update_page(&gpu, &gmc, 8, hostBus + 3 * 4096ull);                    // page 8 -> host page 3
            const uint32_t pk1[5] = {2u, lower_32_bits(va), upper_32_bits(va), 0u, 0x99887766u};
            struct rn_sdma_run_result r1, r2;
            rn_sdma0_run(&gpu, kRNVramMcBase, 0x0C0B0000, 4096, pk1, 5, &r1);
            const uint32_t w1 = h[3 * 1024];
            int f2 = rn_gart_update_page(&gpu, &gmc, 8, hostBus + 2 * 4096ull);                    // page 8 -> host page 2
            const uint32_t pk2[5] = {2u, lower_32_bits(va + 4), upper_32_bits(va + 4), 0u, 0xAABBCCDDu};
            rn_sdma0_run(&gpu, kRNVramMcBase, 0x0C0B0000, 4096, pk2, 5, &r2);
            const uint32_t w2 = h[2 * 1024 + 1], stale = h[3 * 1024 + 1];
            int f3 = rn_gart_update_page(&gpu, &gmc, 8, 0);                                        // unmapped again
            const char *dn2[10] = {"flush1", "flush2", "flush3", "first_in_page3", "second_in_page2", "second_in_old_page", "run1_ok", "run2_ok", "fault_status", "fault_addr_lo"};
            uint32_t dv2[10] = {static_cast<uint32_t>(f1), static_cast<uint32_t>(f2), static_cast<uint32_t>(f3), w1, w2, stale,
                                static_cast<uint32_t>(r1.ok), static_cast<uint32_t>(r2.ok), r2.fault_status, r2.fault_addr_lo};
            rnPublish(this, "gart-dynamic", dn2, dv2, 10);

            // More data on why the remapped page kept its old translation: what the page table holds after an update, whether a page that
            // was never used before is mapped correctly after the hub is on, and a remap with a long pause before the flush.
            const uint64_t pteBase = gmc.pt_vram_offset;
            h[1024 + 2] = 0; h[5] = 0; h[1024 + 5] = 0;
            rn_gart_update_page(&gpu, &gmc, 9, hostBus + 1 * 4096ull);                               // fresh page 9 -> host page 1
            const uint32_t pteLo9 = rn_vram_rd32(&gpu, pteBase + 9 * 8), pteHi9 = rn_vram_rd32(&gpu, pteBase + 9 * 8 + 4);
            const uint64_t va9 = kGartVa + 9 * 4096;
            const uint32_t pk3[5] = {2u, lower_32_bits(va9 + 8), upper_32_bits(va9 + 8), 0u, 0xC0FFEE00u};
            struct rn_sdma_run_result r3, r4;
            rn_sdma0_run(&gpu, kRNVramMcBase, 0x0C0B0000, 4096, pk3, 5, &r3);
            const uint32_t fresh = h[1024 + 2];                                                      // lands in host page 1 if the new mapping works
            rn_gart_map_page(&gpu, &gmc, 9, hostBus + 0 * 4096ull);                                 // remap 9 -> host page 0, only the PTE
            const uint32_t pteLo9b = rn_vram_rd32(&gpu, pteBase + 9 * 8);
            IOSleep(50);
            rn_gart_flush(&gpu);
            IOSleep(50);
            const uint32_t pk4[5] = {2u, lower_32_bits(va9 + 20), upper_32_bits(va9 + 20), 0u, 0xC0FFEE11u};
            rn_sdma0_run(&gpu, kRNVramMcBase, 0x0C0B0000, 4096, pk4, 5, &r4);
            const char *d3n[10] = {"pte9_lo", "pte9_hi", "pte9_lo_after_remap", "fresh_in_page1", "remap_in_page0", "remap_in_old_page1", "run3_ok", "run4_ok", "fault_status", "fault_addr_lo"};
            uint32_t d3v[10] = {pteLo9, pteHi9, pteLo9b, fresh, h[5], h[1024 + 5], static_cast<uint32_t>(r3.ok), static_cast<uint32_t>(r4.ok), r4.fault_status, r4.fault_addr_lo};
            rnPublish(this, "gart-dynamic2", d3n, d3v, 10);
        }
    }

    if (!fw->gc) return;
    uint32_t gcInit = 0, gfx = 0;
    const bool init = bootArg("rednavi_gc_init", &gcInit, sizeof(gcInit)) && gcInit == 1;
    const bool test = bootArg("rednavi_gfx_test", &gfx, sizeof(gfx)) && gfx == 1;
    // Profiles opting into RN_CP_INIT_HALTED_RS64 keep CPs halted until RS64 entries and HQD verify.
    const bool init33 = rn_asic_uses_halted_rs64(asic) && init && test;
    this->trace("sdma: gc init");
    if (init33 && (!res.ok || res.fault_status || res.version != 0x600u)) {
        setProperty("gfx-init-error", "SDMA preflight failed");
        return;
    }
    if (init && !init33) rn_gfx_constants_init(&gpu);
    this->trace("sdma: gfx test");
    // Opt-in (rednavi_gfx_test=1, on top of rednavi_sdma_test=1, which turns the memory hub on): a first command on the graphics ring.
    if (test) {
        struct rn_cp_start pc = {fw->pfp_start[0], fw->pfp_start[1], fw->me_start[0], fw->me_start[1], fw->mec_start[0], fw->mec_start[1]};
        static struct rn_gfx_result gr;   // static: sdmaTest runs once, and a 16 KB kernel stack cannot be widened
        rn_gfx_ring_test(&gpu, kRNVramMcBase, 0x0C010000, 4096, &pc, &gr, init33);
        if (init33) {
            static const char *const fields[] = {"halted_me", "halted_mec", "verified_entries", "mec_running", "pre_submit_stat"};
            const uint32_t values[] = {gr.halted_me, gr.halted_mec, gr.verified_entries, gr.mec_running, gr.pre_submit_stat};
            rnPublish(this, "gfx-init-rs64", fields, values, ARRAY_SIZE(values));
            if (gr.init_error) setProperty("gfx-init-error", gr.init_error);
        }
        const char *gn[21] = {"step", "me_cntl_before", "cp_stat_before", "me_cntl", "cp_stat", "rptr", "wptr", "scratch", "rptr_shadow", "ring0", "ok",
                              "me_cntl_imm", "me_cntl_10ms", "rb0_cntl_rd", "rb0_base_rd", "rb0_base_hi_rd", "rb_active_rd", "max_ctx_rd",
                              "device_id_rd", "pfp_pc_rd", "me_pc_rd"};
        uint32_t gv[21] = {gr.step, gr.me_cntl_before, gr.cp_stat_before, gr.me_cntl, gr.cp_stat, gr.rptr, gr.wptr, gr.scratch,
                           gr.rptr_shadow, gr.ring0, static_cast<uint32_t>(gr.ok), gr.me_cntl_imm, gr.me_cntl_10ms, gr.rb0_cntl_rd,
                           gr.rb0_base_rd, gr.rb0_base_hi_rd, gr.rb_active_rd, gr.max_ctx_rd, gr.device_id_rd, gr.pfp_pc_rd, gr.me_pc_rd};
        rnPublish(this, "gfx-test", gn, gv, 21);
        const char *tn[27] = {"t0_me", "t0_stat", "t0_rptr", "t1_me", "t1_stat", "t1_rptr", "t2_me", "t2_stat", "t2_rptr", "t5_me", "t5_stat", "t5_rptr",
                              "t10_me", "t10_stat", "t10_rptr", "t20_me", "t20_stat", "t20_rptr", "t50_me", "t50_stat", "t50_rptr",
                              "t100_me", "t100_stat", "t100_rptr", "fault_status", "fault_addr_lo", "fault_addr_hi"};
        uint32_t tv[27];
        for (int i = 0; i < 8; i++) for (int j = 0; j < 3; j++) tv[i * 3 + j] = gr.trace[i][j];
        tv[24] = gr.fault_status; tv[25] = gr.fault_addr_lo; tv[26] = gr.fault_addr_hi;
        rnPublish(this, "gfx-trace", tn, tv, 27);
        // Do not repurpose a failed direct ring or share its scratch word with the KIQ tests.
        if (init33 && (!gr.ok || gr.init_error)) return;

        this->trace("sdma: compute test");
        // Opt-in (rednavi_compute_test=1, after the gfx test, which sets the MEC entry points): a first command on a compute queue.
        uint32_t comp = 0;
        if (bootArg("rednavi_compute_test", &comp, sizeof(comp)) && comp == 1) {
            // Opt-in (rednavi_doorbell_test=1): the queue is woken by a doorbell write to BAR2 instead of by registers.
            uint32_t dbArg = 0;
            IOMemoryMap *doorbellMap = nullptr;
            if (bootArg("rednavi_doorbell_test", &dbArg, sizeof(dbArg)) && dbArg == 1) {
                doorbellMap = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + 2 * 4);
                if (doorbellMap) {
                    uint32_t s2a = 0, before[3] = {};
                    bootArg("rednavi_doorbell_s2a", &s2a, sizeof(s2a));   // 1: also write the two S2A doorbell entries
                    rn_doorbell_aperture_enable(&gpu, s2a == 1, before);
                    rn_set_doorbell(reinterpret_cast<volatile void *>(doorbellMap->getVirtualAddress()), 6);   // mec_ring0 (3) << 1
                    const char *bn[5] = {"length_kb", "doorbell_dword", "aper_en_before", "s2a0_before", "s2a3_before"};
                    uint32_t bv[5] = {static_cast<uint32_t>(doorbellMap->getLength() >> 10), 6, before[0], before[1], before[2]};
                    rnPublish(this, "doorbell-info", bn, bv, 5);
                } else {
                    IOLog("RedNavi: doorbell test: could not map BAR2\n");
                }
            }
            static struct rn_compute_result cr;   // static: sdmaTest runs once, and a 16 KB kernel stack cannot be widened
            uint32_t gcAwake = 0;     // rednavi_gc_awake=1: hold the RLC safe mode (the GC cannot enter GFXOFF) for the rest of the session; queues set up by hand
            bootArg("rednavi_gc_awake", &gcAwake, sizeof(gcAwake));      // are lost when the GC powers down
            if (gcAwake == 1) rn_gc_safe_mode(&gpu, 1);
            uint32_t mesClean = 0;    // rednavi_mes_clean=1: no hand-programmed queue at all, only the MEC running and the doorbells mapped; the MES maps the queue
            bootArg("rednavi_mes_clean", &mesClean, sizeof(mesClean));
            if (mesClean == 1 || mesClean == 2) {
                memset(&cr, 0, sizeof(cr));
                if (!init33) rn_mec_enable(&gpu);
            } else {
                rn_compute_ring_test(&gpu, kRNVramMcBase, 0x0C020000, 4096, &cr);
            }
            const char *cn[33] = {"step", "ok", "scratch", "active_rd", "pq_control_rd", "mqd_base_rd", "rptr", "wptr", "rptr_shadow", "ring0",
                                  "fault_status", "fault_addr_lo", "fault_addr_hi",
                                  "t0_cntl", "t0_active", "t0_rptr", "t1_cntl", "t1_active", "t1_rptr", "t2_cntl", "t2_active", "t2_rptr",
                                  "t5_cntl", "t5_active", "t5_rptr", "t10_cntl", "t10_active", "t10_rptr", "t20_cntl", "t20_active", "t20_rptr",
                                  "t50_cntl", "t100_cntl"};
            uint32_t cv[33] = {cr.step, static_cast<uint32_t>(cr.ok), cr.scratch, cr.active_rd, cr.pq_control_rd, cr.mqd_base_rd, cr.rptr, cr.wptr,
                               cr.rptr_shadow, cr.ring0, cr.fault_status, cr.fault_addr_lo, cr.fault_addr_hi,
                               cr.trace[0][0], cr.trace[0][1], cr.trace[0][2], cr.trace[1][0], cr.trace[1][1], cr.trace[1][2],
                               cr.trace[2][0], cr.trace[2][1], cr.trace[2][2], cr.trace[3][0], cr.trace[3][1], cr.trace[3][2],
                               cr.trace[4][0], cr.trace[4][1], cr.trace[4][2], cr.trace[5][0], cr.trace[5][1], cr.trace[5][2],
                               cr.trace[6][0], cr.trace[7][0]};
            rnPublish(this, "compute-test", cn, cv, 33);

            // Opt-in (rednavi_dispatch_test=1, after the compute test, whose queue it reuses): a first shader dispatch, an s_endpgm,
            // finished by a RELEASE_MEM fence. Written from the Linux headers, not yet run on hardware.
            uint32_t disp = 0;
            if (cr.ok && bootArg("rednavi_dispatch_test", &disp, sizeof(disp)) && disp == 1) {
                static struct rn_dispatch_result dr;   // static: sdmaTest runs once, and a 16 KB kernel stack cannot be widened
                // Opt-in (rednavi_ih_test=1): an interrupt ring in VRAM, and the fence packet asks the CP for an interrupt.
                uint32_t ihTest = 0;
                const bool ih = bootArg("rednavi_ih_test", &ihTest, sizeof(ihTest)) && ihTest == 1;
                // Opt-in (rednavi_msi_test=1, with the IH test): the interrupt vector is delivered to the CPU as a message-signalled interrupt.
                uint32_t msiArg = 0;
                bool msi = false;
                if (ih && bootArg("rednavi_msi_test", &msiArg, sizeof(msiArg)) && msiArg == 1) {
                    int types[8], chosen = -1;
                    for (int i = 0; i < 8; i++) {
                        int type = -1;
                        types[i] = pci->getInterruptType(i, &type) == kIOReturnSuccess ? type : -1;   // 0x10000 PCI messaged (MSI), 1 level (legacy INTx), -1 none
                        if (chosen < 0 && types[i] >= 0 && (types[i] & kIOInterruptTypePCIMessaged)) chosen = i;   // MSI: type 0x10000
                    }
                    IOWorkLoop *wl = getWorkLoop();
                    if (chosen >= 0 && wl) {
                        msiSrc = IOInterruptEventSource::interruptEventSource(this, &RedNaviProbe::msiHandler, pci, chosen);
                        if (msiSrc && wl->addEventSource(msiSrc) == kIOReturnSuccess) { msiSrc->enable(); msi = true; }
                    }
                    const char *mn[10] = {"type0", "type1", "type2", "type3", "type4", "type5", "type6", "type7", "chosen", "enabled"};
                    uint32_t mv[10];
                    for (int i = 0; i < 8; i++) mv[i] = static_cast<uint32_t>(types[i]);
                    mv[8] = static_cast<uint32_t>(chosen);
                    mv[9] = msi;
                    rnPublish(this, "msi-info", mn, mv, 10);
                }
                if (ih) rn_ih_enable(&gpu, kRNVramMcBase, 0x0C040000, 4096, 0x0C041000, msi);
                uint32_t store = 0;
                bootArg("rednavi_dispatch_store", &store, sizeof(store));   // 1: the shader stores a dword, 0: s_endpgm only
                uint32_t dispGart = 0;
                const bool toHost = gartTest && hostBus && bootArg("rednavi_dispatch_gart", &dispGart, sizeof(dispGart)) && dispGart == 1;
                volatile uint32_t *hostWord = toHost ? static_cast<volatile uint32_t *>(hostBuf->getBytesNoCopy()) + 2 : nullptr;   // dword 2 of the host page
                rn_compute_dispatch_test(&gpu, kRNVramMcBase, 0x0C020000, 0x0C030000, 0x0C031000, store == 1 ? 0x0C032000 : 0,
                                         toHost ? kGartVa + 8 : 0, hostWord, ih ? 2 : 0, msi ? &RedNaviProbe::waitMsi : nullptr, this, &dr);
                const char *dn[26] = {"step", "ok", "fence", "fence_before", "rptr", "wptr", "active", "scratch", "fault_status", "fault_addr_lo", "fault_addr_hi",
                                      "t0_rptr", "t0_fence", "t1_rptr", "t1_fence", "t5_rptr", "t5_fence", "t20_rptr", "t20_fence",
                                      "t100_rptr", "t100_fence", "t500_rptr", "t500_fence", "target", "target_before"};
                uint32_t dv[26] = {dr.step, static_cast<uint32_t>(dr.ok), dr.fence, dr.fence_before, dr.rptr, dr.wptr, dr.active, dr.scratch,
                                   dr.fault_status, dr.fault_addr_lo, dr.fault_addr_hi,
                                   dr.trace[0][0], dr.trace[0][1], dr.trace[1][0], dr.trace[1][1], dr.trace[2][0], dr.trace[2][1],
                                   dr.trace[3][0], dr.trace[3][1], dr.trace[4][0], dr.trace[4][1], dr.trace[5][0], dr.trace[5][1], dr.target, dr.target_before};
                rnPublish(this, "dispatch-test", dn, dv, 25);
                if (ih) {
                    static struct rn_ih_result ir;   // static: sdmaTest runs once, and a 16 KB kernel stack cannot be widened
                    rn_ih_read(&gpu, 0x0C040000, 0x0C041000, &ir);
                    const char *in[23] = {"rb_cntl", "wptr_reg", "wptr_shadow", "rptr_reg", "base", "cp_int", "e0", "e1", "e2", "e3", "e4", "e5", "e6", "e7",
                                          "f0", "f1", "f2", "f3", "f4", "f5", "f6", "f7", "ok"};
                    uint32_t iv[23] = {ir.rb_cntl_rd, ir.wptr_reg, ir.wptr_shadow, ir.rptr_reg, ir.base_rd, ir.cp_int_rd};
                    for (int i = 0; i < 16; i++) iv[6 + i] = ir.entry[i];
                    iv[22] = ir.wptr_reg != 0 || ir.wptr_shadow != 0;
                    rnPublish(this, "ih-test", in, iv, 23);
                    if (msi) {
                        const char *cn2[3] = {"msi_count", "msi_last_wptr", "fence_ok"};
                        uint32_t cv2[3] = {msiCount, msiLastWptr, static_cast<uint32_t>(dr.ok)};
                        rnPublish(this, "msi-test", cn2, cv2, 3);
                    }
                }
            }
            // Opt-in (rednavi_mes_probe=1): read-only state of the MES (is it running?). Published as "mes-state".
            uint32_t mesProbe = 0;
            if (bootArg("rednavi_mes_probe", &mesProbe, sizeof(mesProbe)) && mesProbe == 1) {
                uint32_t m[15];
                rn_mes_state(&gpu, m);
                const char *mn[15] = {"cntl", "p0_pc", "p0_pc_10ms", "p0_mepc", "p0_mcause", "p0_mbadaddr", "p0_gp0", "p0_gp3",
                                      "p1_pc", "p1_pc_10ms", "p1_mepc", "p1_mcause", "p1_mbadaddr", "p1_gp0", "p1_gp3"};
                rnPublish(this, "mes-state", mn, m, 15);
            }
            // Opt-in (rednavi_mes_step=N, 1..5): bring up the MES in stages (docs/COMPAT.md); "mes-progress" names the stage about to run.
            uint32_t mesStep = 0;
            if (bootArg("rednavi_mes_step", &mesStep, sizeof(mesStep)) && mesStep >= 1) {
                static struct rn_mes_result mr;      // static: the kernel stack of sdmaTest is nearly full
                const uint32_t start[4] = {fw->mes0_start[0], fw->mes0_start[1], fw->mes1_start[0], fw->mes1_start[1]};
                uint64_t mesBase = 0x0C400000;   // VRAM mode: above the SMU tables (0x0C300000) and well clear of the GART page table at 0x0C100000
                gMesHostMem = nullptr; gMesHostSize = 0; gMesHostLogBase = 0;
                {   // The MES working memory lives in host memory behind the GART, as in Linux (see gfx11.cpp); rednavi_mes_host=0 puts it in VRAM instead.
                    uint32_t mh = 1;
                    bootArg("rednavi_mes_host", &mh, sizeof(mh));
                    if (mh != 0) {
                        const int hb = createHostBo(0xB0000, true);   // write-combined: the CPU's stores go to memory without waiting in a cache line the GPU would have to snoop
                        if (hb >= 0) {
                            gMesHostMem = static_cast<volatile uint8_t *>(bos[hb].md->getBytesNoCopy());
                            gMesHostSize = 0xB0000;
                            gMesHostLogBase = bos[hb].gpuVa - kRNVramMcBase;
                            mesBase = gMesHostLogBase;
                        }
                    }
                }
                gMesBaseUsed = mesBase;
                if (!doorbellMap) setProperty("mes-skip", "no doorbell map: rn_mes_start does nothing without it, add rednavi_doorbell_test=1 rednavi_doorbell_s2a=1");
                rn_mes_start(&gpu, kRNVramMcBase, mesBase, &gmc, start, mesStep,
                                 [](void *ctx, uint32_t step) {
                                     RedNaviProbe *self = static_cast<RedNaviProbe *>(ctx);
                                     const char *pn[1] = {"about_to_run"};
                                     uint32_t pv[1] = {step};
                                     rnPublish(self, "mes-progress", pn, pv, 1);
                                     IOLog("RedNavi: MES step %u\n", step);
                                     IOSleep(100);
                                 }, this, &mr);
                publishMes(mr);
                {   // Opt-in (rednavi_gfx_queue=1): the graphics queue through the MES, and a self test on it (docs/COMPAT.md, "Graphics queue")
                    uint32_t gq = 0;
                    const bool wantGfx = bootArg("rednavi_gfx_queue", &gq, sizeof(gq)) && gq == 1;
                    const bool mesReady = init33 ? mr.step >= 5 && mr.hw_res_ok && mr.add_ok && (mr.q_active & 1u) && !mr.fault_status
                                                 : (mr.q_active & 1u) || mr.add_ok;
                    if (init33 && wantGfx && !mesReady) setProperty("gfx-init-error", "MES startup failed");
                    if (wantGfx && mesReady) {
                        static struct rn_gfxq_result gr;
                        rn_gfx_queue_map(&gpu, &gr, init33);
                        static const char *const gn[] = {"step", "add_status", "add_ok", "hqd_active_before", "hqd_active", "hqd_cntl", "hqd_base", "mqd_base", "doorbell_ctl", "rptr", "wptr",
                                                         "cp_stat", "me_cntl", "scratch", "write_data", "fence", "rptr_word", "fault_status", "fault_lo", "fault_hi", "csb_dwords"};
                        const uint32_t gv[] = {gr.step, gr.add_status, gr.add_ok, gr.hqd_active_before, gr.hqd_active, gr.hqd_cntl, gr.hqd_base, gr.mqd_base, gr.doorbell_ctl, gr.rptr, gr.wptr,
                                               gr.cp_stat, gr.me_cntl, gr.scratch, gr.write_data, gr.fence, gr.rptr_word, gr.fault_status, gr.fault_lo, gr.fault_hi, gr.csb_dwords};
                        rnPublish(this, "gfx-queue", gn, gv, sizeof(gv) / sizeof(gv[0]));
                        gfxQueueOk = gr.step >= 7;
                        if (init33) {
                            gfxQueueOk = gfxQueueOk && gr.add_ok && (gr.hqd_active & 1u) &&
                                         gr.fence == 0x77u && !gr.fault_status;
                            if (!gfxQueueOk) setProperty("gfx-init-error", "MES graphics queue test failed");
                        }
                    }
                    // Opt-in (rednavi_gfx_cg=1, on top of a working graphics queue): clock gating of the graphics block and the idle interrupts, as Linux sets them after init.
                    // Without them the SMU reads the block as 100 % busy and holds the top clock (180 W at an idle desktop, 2026-11-29).
                    uint32_t cg = 0;
                    if (gfxQueueOk && bootArg("rednavi_gfx_cg", &cg, sizeof(cg)) && cg == 1) {
                        uint32_t cv[5] = {};
                        rn_gfx_clock_gating(&gpu, cv);
                        static const char *const cn[] = {"cgtt_override", "cgcg_cgls_ctrl", "cp_int_cntl", "cp_int_cntl_ring0", "sdma1_f32_cntl"};
                        rnPublish(this, "gfx-cg", cn, cv, 5);
                    }
                }
                if ((mr.q_active & 1u) || mr.add_ok) computeRingOff = gMesBaseUsed + 0x40000;   // the queue the MES mapped
                if (mesClean == 1 && ((mr.q_active & 1u) || mr.add_ok)) cr.ok = 1;
                if (mesClean == 2) {      // the MES is up (step 4): now a hand-programmed queue, to see whether it survives with the MES running
                    rn_compute_ring_test(&gpu, kRNVramMcBase, 0x0C020000, 4096, &cr);
                }   // lets the tests that use the queue run on the MES-mapped one
            }
            // Opt-in (rednavi_kiq_test=1): the way Linux runs compute queues. The queue programmed by hand above is reset by the
            // firmware on the next doorbell after the boot-time tests; a queue mapped through the KIQ is the firmware's own.
            uint32_t kiqArg = 0;
            if (cr.ok && bootArg("rednavi_kiq_test", &kiqArg, sizeof(kiqArg)) && kiqArg == 1) {
                static struct rn_kiq_result kr;   // static: sdmaTest runs once, and a 16 KB kernel stack cannot be widened
                uint32_t kiqStep = 4;
                bootArg("rednavi_kiq_step", &kiqStep, sizeof(kiqStep));
                uint32_t kiqPipe = 3, kiqQueue = 0;
                bootArg("rednavi_kiq_pipe", &kiqPipe, sizeof(kiqPipe));
                bootArg("rednavi_kiq_queue", &kiqQueue, sizeof(kiqQueue));
                uint32_t kiqRlc = 0;
                bootArg("rednavi_kiq_rlc", &kiqRlc, sizeof(kiqRlc));   // 1: also write RLC_CP_SCHEDULERS (hung the machine)
                rn_kiq_map_compute(&gpu, kRNVramMcBase, 0x0C080000, 0x0C090000, kiqStep,
                                   [](void *ctx, uint32_t step) {
                                       // the step about to run, published first: if the machine stops here, this is the last one that said so
                                       RedNaviProbe *self = static_cast<RedNaviProbe *>(ctx);
                                       const char *pn[1] = {"about_to_run"};
                                       uint32_t pv[1] = {step};
                                       rnPublish(self, "kiq-progress", pn, pv, 1);
                                       IOLog("RedNavi: KIQ step %u\n", step);
                                       IOSleep(100);
                                   }, this, kiqRlc == 1, kiqPipe, kiqQueue, &kr);
                if (kr.ok) computeRingOff = 0x0C090000;
                const char *kn[19] = {"step", "ok", "kiq_active", "kiq_rptr", "kiq_wptr", "map_active", "map_pq_control", "map_doorbell_ctl", "map_rptr", "map_wptr", "fault_status",
                                      "kiq_doorbell_ctl", "kiq_pq_control", "kiq_pq_base", "kiq_pq_status", "cp_stat", "kiq_rptr_late", "ring_dw0", "ring_dw1"};
                uint32_t kv[19] = {kr.step, static_cast<uint32_t>(kr.ok), kr.kiq_active, kr.kiq_rptr, kr.kiq_wptr, kr.map_active, kr.map_pq_control,
                                   kr.map_doorbell_ctl, kr.map_rptr, kr.map_wptr, kr.fault_status,
                                   kr.kiq_doorbell_ctl, kr.kiq_pq_control, kr.kiq_pq_base, kr.kiq_pq_status, kr.cp_stat, kr.kiq_rptr_late, kr.ring_dw0, kr.ring_dw1};
                rnPublish(this, "kiq-test", kn, kv, 19);
            }
            // Opt-in (rednavi_bo_test=1): two buffers in host memory, a shader and its command buffer in the first, the result and the fence in
            // the second; the command buffer is submitted through an INDIRECT_BUFFER packet and the fence is read from host memory.
            uint32_t boArg = 0;
            if (cr.ok && gartTest && hostBus && bootArg("rednavi_bo_test", &boArg, sizeof(boArg)) && boArg == 1) {
                const int a = createHostBo(4096), b = createHostBo(4096);
                uint32_t r[8] = {static_cast<uint32_t>(a), static_cast<uint32_t>(b), 0, 0, 0, 0, 0, 0};
                if (a >= 0 && b >= 0) {
                    volatile uint32_t *A = static_cast<volatile uint32_t *>(bos[a].md->getBytesNoCopy());
                    volatile uint32_t *B = static_cast<volatile uint32_t *>(bos[b].md->getBytesNoCopy());
                    const uint64_t bva = bos[b].gpuVa;
                    const uint32_t code[11] = {0xBE8000FFu, lower_32_bits(bva), 0xBE8100FFu, upper_32_bits(bva), 0x7E020280u, 0x7E0402FFu, 0x600DC0DEu,
                                               0xDC6A0000u, 0x00000201u, 0xBC7C0000u, 0xBFB00000u};
                    for (int i = 0; i < 64; i++) A[0x100 / 4 + i] = i < 11 ? code[i] : 0xBF9F0000u;
                    uint32_t ib[48];
                    const uint32_t nib = rn_build_dispatch_ib(&gpu, ib, bos[a].gpuVa + 0x100);
                    for (uint32_t i = 0; i < nib; i++) A[i] = ib[i];
                    B[0] = 0xDEAD0000u; B[1] = 0;
                    const int sub = rn_compute_submit_ib(&gpu, kRNVramMcBase, computeRingOff, 4096, bos[a].gpuVa, nib, bos[b].gpuVa + 4, 0xFEEDFACEu, 0);
                    for (int ms = 0; ms < 1500 && B[1] != 0xFEEDFACEu; ms++) IOSleep(1);
                    r[2] = static_cast<uint32_t>(sub); r[3] = B[0]; r[4] = B[1]; r[5] = lower_32_bits(bos[a].gpuVa); r[6] = lower_32_bits(bva);
                    r[7] = B[0] == 0x600DC0DEu && B[1] == 0xFEEDFACEu;
                    {
                        uint32_t h[33];
                        rn_scan_hqds(&gpu, h);
                        char hn[33][8];
                        const char *hp[33];
                        for (int i = 0; i < 32; i++) { snprintf(hn[i], 8, "%c%d", "qdrw"[i % 4], i / 4); hp[i] = hn[i]; }
                        snprintf(hn[32], 8, "count"); hp[32] = hn[32];
                        rnPublish(this, "hqd-scan", hp, h, 33);
                        uint32_t md[12];
                        rn_mes_doorbell_regs(&gpu, md);
                        const char *mdn[12] = {"p0c1", "p0c2", "p0c3", "p0c4", "p0c5", "p0c6", "p1c1", "p1c2", "p1c3", "p1c4", "p1c5", "p1c6"};
                        rnPublish(this, "mes-db-after", mdn, md, 12);
                    }
                    watchBoA = a; watchBoB = b; watchIbDwords = nib;
                }
                const char *bn[8] = {"bo_a", "bo_b", "submit_rc", "result", "fence", "a_va_lo", "b_va_lo", "ok"};
                rnPublish(this, "bo-test", bn, r, 8);
                uint32_t dg[11];
                rn_compute_diag(&gpu, dg);
                const char *dgn[11] = {"hqd_rptr", "hqd_wptr", "hqd_active", "cp_stat", "fault_status", "fault_addr_lo", "fault_addr_hi", "ring_wptr", "sdma_version", "grbm_status", "rlc_gpm_stat"};
                rnPublish(this, "bo-diag", dgn, dg, 11);
                uint32_t d2[8];
                rn_compute_diag2(&gpu, d2);
                const char *d2n[8] = {"doorbell_ctl", "pq_status", "range_lo", "range_hi", "aper_en", "pq_base", "pq_control", "mqd_base"};
                rnPublish(this, "bo-diag2", d2n, d2, 8);
            }
            uint32_t kaArg = 0;
            keepAlive = bootArg("rednavi_keepalive", &kaArg, sizeof(kaArg)) && kaArg == 1;
            uint32_t watchArg = 0;
            if (cr.ok && bootArg("rednavi_queue_watch", &watchArg, sizeof(watchArg)) && watchArg == 1) {
                IOWorkLoop *wl = getWorkLoop();
                if (wl) {
                    watchTimer = IOTimerEventSource::timerEventSource(this, [](OSObject *o, IOTimerEventSource *) {
                        RedNaviProbe *self = OSDynamicCast(RedNaviProbe, o);
                        if (self) self->watchStep();
                    });
                    if (watchTimer && wl->addEventSource(watchTimer) == kIOReturnSuccess) watchTimer->setTimeoutMS(250);
                }
            }
            if (doorbellMap && !doorbellKeep) { doorbellKeep = doorbellMap; doorbellMap = nullptr; }   // kept for later submissions (the user client)
            if (doorbellMap) { rn_set_doorbell(nullptr, 0); doorbellMap->release(); }
        }
    }
}

void RedNaviProbe::hpdStart() {
    uint32_t arg = 0;
    bootArg("rednavi_hpd_watch", &arg, sizeof(arg));
    if (arg != 1 && !hdmiModeset) return;
    IOWorkLoop *wl = getWorkLoop();
    if (!wl) return;
    hpdTimer = IOTimerEventSource::timerEventSource(this, [](OSObject *o, IOTimerEventSource *) {
        RedNaviProbe *self = OSDynamicCast(RedNaviProbe, o);
        if (self) self->hpdStep();
    });
    if (hpdTimer && wl->addEventSource(hpdTimer) == kIOReturnSuccess) { hpdStep(); IOLog("RedNavi: HPD watch running\n"); }
}

void RedNaviProbe::powerStart() {
    if (powerTimer) return;
    const bool ladderMode = asic && asic->ladder_bringup != 0;
    uint32_t monArg = 0, thermalArg = 0, allowUnverified = 0, fanArg = 0;
    bootArg("rednavi_smu_monitor", &monArg, sizeof(monArg));
    bootArg("rednavi_thermal_mode", &thermalArg, sizeof(thermalArg));
    bootArg("rednavi_thermal_allow_unverified", &allowUnverified, sizeof(allowUnverified));
    bootArg("rednavi_fan_mode", &fanArg, sizeof(fanArg));
    managedPower = ladderMode || monArg == 2 || thermalArg != 0 || fanArg != 0;

    uint32_t arg = ladderMode ? 0 : 1;  // ladder profiles opt in explicitly via rednavi_power_watch=1
    bootArg("rednavi_power_watch", &arg, sizeof(arg));
    if (!smuEnabled || (managedPower && !smuLock) || arg == 0 || (managedPower && arg != 1)) {
        if (managedPower) powerStatus(arg != 1 ? "disabled" : "SMU unavailable");
        return;
    }
    if (managedPower) {
        auto read = [this](const char *group, const char *key) -> uint32_t {
            OSObject *gobj = copyProperty(group);
            OSDictionary *dict = OSDynamicCast(OSDictionary, gobj);
            OSNumber *value = dict ? OSDynamicCast(OSNumber, dict->getObject(key)) : nullptr;
            const uint32_t out = value ? value->unsigned32BitValue() : ~0u;
            if (gobj) gobj->release();
            return out;
        };
        removeProperty("smu-power-diagnostic");
        removeProperty("smu-power-errno");
        removeProperty("smu-policy-status");
        removeProperty("smu-fan-status");
        removeProperty("smu-fan-errno");
        ipBase(RN_HWID_THM, &gpu.reg_offset[RN_THM_HWIP][0][0]);
        if (const char *reason = smuMonitor.start(gpu, kRNVramMcBase, asic ? asic->smu_ref_driver_if : 0, read)) {
            powerStatus(reason);
            return;
        }
        jobLoad = {};
        thermalGov = {};
        __atomic_store_n(&govFastBoostable, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&govInIdle, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&submitBurstHint, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&burstWakePending, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&burstWakeOpen, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&prevComputeSubmitNs, 0ull, __ATOMIC_RELAXED);
        __atomic_store_n(&prevGfxSubmitNs, 0ull, __ATOMIC_RELAXED);
        __atomic_store_n(&prevNonCompSubmitNs, 0ull, __ATOMIC_RELAXED);
        __atomic_store_n(&rapidComputeSubmits, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&rapidGfxSubmits, 0u, __ATOMIC_RELAXED);
        burstWakeCount = 0;
        fanCtrl.configure(fanArg);
        smuRunningLow = read("smu-info", "running_lo_arg");
        if (thermalArg && asic != &kRNAsicNavi33) {
            IOLog("RedNavi: SMU13 4-band governor currently supports Navi 33 (SMU 13.0.7) only; staying off on this ASIC\n");
            thermalGov.mode = rn_smu13::ControlMode::Off;
            setProperty("smu-policy-status", "blocked: Navi 33 (SMU 13.0.7) only");
        } else {
            thermalGov.mode = rn_smu13::selectControlMode(
                thermalArg, gfxPinRequested, smuRunningLow,
                smuMonitor.provisional, allowUnverified == 1);
            if (thermalArg && thermalGov.mode == rn_smu13::ControlMode::Off) {
                setProperty("smu-policy-status",
                            smuMonitor.provisional && !allowUnverified
                                ? "blocked: unverified driver_if_version (pmfw auto stays active)"
                                : "blocked: check mode, DPM, throttlers and static pin");
            }
        }
        if (fanCtrl.enabled)
            setProperty("smu-fan-status", "armed: thm-manual-curve");
        setProperty("smu-telemetry-provisional", smuMonitor.provisional ? kOSBooleanTrue : kOSBooleanFalse);
        powerStatus("priming");
        powerLoop = IOWorkLoop::workLoop();
    }
    IOWorkLoop *wl = managedPower ? powerLoop : getWorkLoop();
    if (managedPower && wl && asic == &kRNAsicNavi33) {
        IOInterruptEventSource *bsrc = IOInterruptEventSource::interruptEventSource(this, &RedNaviProbe::powerBurstAction);
        if (bsrc && wl->addEventSource(bsrc) == kIOReturnSuccess) {
            bsrc->enable();
            __atomic_store_n(&powerBurstSrc, bsrc, __ATOMIC_RELEASE);
            __atomic_store_n(&burstWakeOpen, 1u, __ATOMIC_SEQ_CST);
        } else {
            OSSafeReleaseNULL(bsrc);
        }
    }
    if (wl) powerTimer = IOTimerEventSource::timerEventSource(this, [](OSObject *o, IOTimerEventSource *) {
        RedNaviProbe *self = OSDynamicCast(RedNaviProbe, o);
        if (!self || self->isInactive()) return;
        if (self->managedPower) self->powerStepManaged();
        else self->powerStep();
    });
    if (powerTimer && wl->addEventSource(powerTimer) == kIOReturnSuccess) {
        if (powerTimer->setTimeoutMS(rn_smu13::kSamplePeriodMs) == kIOReturnSuccess) return;
        wl->removeEventSource(powerTimer);
    }
    __atomic_exchange_n(&burstWakeOpen, 0u, __ATOMIC_SEQ_CST);
    for (uint32_t sp = 0; __atomic_load_n(&burstWakeRefs, __ATOMIC_SEQ_CST) != 0; ++sp) {
        if (sp < 50u) IODelay(1);
        else IOSleep(1);
    }
    if (IOInterruptEventSource *bsrc = __atomic_exchange_n(&powerBurstSrc, nullptr, __ATOMIC_ACQ_REL)) {
        bsrc->disable();
        if (wl) wl->removeEventSource(bsrc);
        bsrc->release();
    }
    OSSafeReleaseNULL(powerTimer);
    OSSafeReleaseNULL(powerLoop);
    if (managedPower) powerStatus("timer unavailable");
}

void RedNaviProbe::powerStop() {
    __atomic_store_n(&govFastBoostable, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&govInIdle, 0u, __ATOMIC_RELAXED);
    __atomic_exchange_n(&burstWakeOpen, 0u, __ATOMIC_SEQ_CST);
    for (uint32_t sp = 0; __atomic_load_n(&burstWakeRefs, __ATOMIC_SEQ_CST) != 0; ++sp) {
        if (sp < 50u) IODelay(1);
        else IOSleep(1);
    }
    IOWorkLoop *wl = powerLoop ? powerLoop : getWorkLoop();
    if (IOInterruptEventSource *bsrc = __atomic_exchange_n(&powerBurstSrc, nullptr, __ATOMIC_ACQ_REL)) {
        bsrc->disable();
        if (wl) wl->removeEventSource(bsrc);
        bsrc->release();
    }
    if (powerTimer) {
        powerTimer->disable();
        powerTimer->cancelTimeout();
        if (wl) wl->removeEventSource(powerTimer);  // drain before freeing smuLock
        OSSafeReleaseNULL(powerTimer);
    }
    if (managedPower && pci && regs && gpuLive && smuLock) {
        const uint16_t required = kIOPCICommandMemorySpace | kIOPCICommandBusMaster;
        const uint16_t command = pci->configRead16(kIOPCIConfigCommand);
        if (command != 0xffff && (command & required) == required) {
            IOLockLock(smuLock);
            auto send = [this](uint32_t msg, uint32_t arg, uint32_t *out) {
                return rn_smu13_send(&gpu, msg, arg, out, nullptr, 100000);
            };
            fanCtrl.restoreOdAuto([this](const rn_smu13_0_7_od_table *in) {
                return rn_smu13_write_od_table(&gpu, RN_SMU_DRIVER_TABLE_OFF, in);
            });
            fanCtrl.restoreAuto(&gpu, send);
            thermalGov.restoreAuto(send);
            IOLockUnlock(smuLock);
        }
    }
    OSSafeReleaseNULL(powerLoop);
}

void RedNaviProbe::powerStatus(const char *status) {
    removeProperty("smu-power");
    setProperty("smu-power-status", status);
}

void RedNaviProbe::notifySubmitBurst(bool isCompositorClient, bool gfx, uint32_t ibDwords, uint64_t nowNs) {
    __atomic_store_n(&lastAnySubmitNs, nowNs, __ATOMIC_RELAXED);
    if (isCompositorClient) return;
    const uint64_t prevNonComp = __atomic_exchange_n(&prevNonCompSubmitNs, nowNs, __ATOMIC_RELAXED);
    const bool fastBoostable = __atomic_load_n(&govFastBoostable, __ATOMIC_RELAXED) != 0;
    const bool inIdle = __atomic_load_n(&govInIdle, __ATOMIC_RELAXED) != 0;
    bool isBurst = rn_smu13::shouldIdleFastWake(fastBoostable, inIdle, gfx, ibDwords, prevNonComp, nowNs);
    if (!gfx) {
        // Require >= 4 consecutive non-GFX compute submits each within dt <= 8 ms.
        const uint64_t prev = __atomic_exchange_n(&prevComputeSubmitNs, nowNs, __ATOMIC_RELAXED);
        if (prev != 0 && nowNs >= prev && (nowNs - prev) <= 8000000ull) {
            const uint32_t n = __atomic_add_fetch(&rapidComputeSubmits, 1u, __ATOMIC_RELAXED);
            if (n >= 3u) isBurst = true;
        } else {
            __atomic_store_n(&rapidComputeSubmits, 0u, __ATOMIC_RELAXED);
        }
    } else {
        // Require >= 10 consecutive non-compositor GFX submits each within dt <= 4 ms.
        const uint64_t prev = __atomic_exchange_n(&prevGfxSubmitNs, nowNs, __ATOMIC_RELAXED);
        if (prev != 0 && nowNs >= prev && (nowNs - prev) <= 4000000ull) {
            const uint32_t n = __atomic_add_fetch(&rapidGfxSubmits, 1u, __ATOMIC_RELAXED);
            if (n >= 9u) isBurst = true;
        } else {
            __atomic_store_n(&rapidGfxSubmits, 0u, __ATOMIC_RELAXED);
        }
    }
    if (!isBurst) return;
    __atomic_store_n(&submitBurstHint, 1u, __ATOMIC_RELAXED);
    if (!fastBoostable) return;
    __atomic_add_fetch(&burstWakeRefs, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&burstWakeOpen, __ATOMIC_SEQ_CST) != 0) {
        IOInterruptEventSource *src = __atomic_load_n(&powerBurstSrc, __ATOMIC_ACQUIRE);
        if (src && !__atomic_exchange_n(&burstWakePending, 1u, __ATOMIC_ACQ_REL)) {
            src->interruptOccurred(nullptr, nullptr, 0);
        }
    }
    __atomic_sub_fetch(&burstWakeRefs, 1u, __ATOMIC_SEQ_CST);
}

void RedNaviProbe::boostStart() {
    // The RX 7600 has the governor of rednavi_thermal_mode for this, and a fixed clock needs none of it.
    if (boostTimer || asic != &kRNAsicNavi32 || !board || !smuEnabled || !smuLock || !queueLock || gfxPinRequested) return;
    uint32_t arg = 1;
    bootArg("rednavi_boost", &arg, sizeof(arg));
    if (arg != 1) return;
    boostLoop = IOWorkLoop::workLoop();
    boostTimer = IOTimerEventSource::timerEventSource(this, [](OSObject *o, IOTimerEventSource *) {
        if (RedNaviProbe *self = OSDynamicCast(RedNaviProbe, o)) self->boostStep();
    });
    boostWake = IOInterruptEventSource::interruptEventSource(this, [](OSObject *o, IOInterruptEventSource *, int) {
        if (RedNaviProbe *self = OSDynamicCast(RedNaviProbe, o)) self->boostStep();
    });
    if (!boostLoop || !boostTimer || !boostWake || boostLoop->addEventSource(boostTimer) != kIOReturnSuccess || boostLoop->addEventSource(boostWake) != kIOReturnSuccess) {
        boostStop();
        return;
    }
    boostWake->enable();
    boostPublish("ready");
    __atomic_store_n(&boostAsleep, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&boostOpen, 1u, __ATOMIC_SEQ_CST);
}

void RedNaviProbe::boostStop() {
    __atomic_store_n(&boostOpen, 0u, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&boostRefs, __ATOMIC_SEQ_CST)) IOSleep(1);      // a submit that is waking the loop
    if (boostWake) { boostWake->disable(); if (boostLoop) boostLoop->removeEventSource(boostWake); OSSafeReleaseNULL(boostWake); }
    if (boostTimer) { boostTimer->cancelTimeout(); if (boostLoop) boostLoop->removeEventSource(boostTimer); OSSafeReleaseNULL(boostTimer); }
    OSSafeReleaseNULL(boostLoop);
    if (boost.on) (void)boostSend(rn_boost::Profile::Automatic, true);
}

// From the submit path, without its locks. One atomic read while the loop runs.
void RedNaviProbe::boostNotify() {
    if (!__atomic_load_n(&boostAsleep, __ATOMIC_SEQ_CST)) return;
    __atomic_add_fetch(&boostRefs, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&boostOpen, __ATOMIC_SEQ_CST) && __atomic_exchange_n(&boostAsleep, 0u, __ATOMIC_SEQ_CST)) boostWake->interruptOccurred(nullptr, nullptr, 0);
    __atomic_sub_fetch(&boostRefs, 1u, __ATOMIC_SEQ_CST);
}

bool RedNaviProbe::shadersBusy() {
    if (!IOLockTryLock(queueLock)) return true;      // somebody is submitting
    bool busy = false;
    for (uint32_t v = 1; v <= kVmSpaces && !busy; v++) busy = vmClient[v] && !vmClient[v]->shadersIdle();
    IOLockUnlock(queueLock);
    return busy;
}

// False: the SMU did not take the message, and it gets no other from here. A mailbox in use is no failure: boost.on stays as it was and the next sample tries again.
bool RedNaviProbe::boostSend(rn_boost::Profile p, bool wait) {
    const uint16_t command = pci && regs && gpuLive ? pci->configRead16(kIOPCIConfigCommand) : 0xffff;
    if (command == 0xffff || !(command & kIOPCICommandMemorySpace)) return false;
    if (wait) IOLockLock(smuLock);
    else if (!IOLockTryLock(smuLock)) return true;
    uint32_t result = 0, resp = 0;
    const uint64_t t0 = uptimeNs();
    const int rc = rn_smu13_send(&gpu, PPSMC_MSG_SetWorkloadMask, static_cast<uint32_t>(p), &result, &resp, 100000);
    const uint64_t t1 = uptimeNs();
    IOLockUnlock(smuLock);
    if (rc) { IOLog("RedNavi: clock boost: workload profile 0x%x: %d (response 0x%x), it stays off\n", static_cast<uint32_t>(p), rc, resp); return false; }
    if ((t1 - t0) / 1000 > boostWorstUs) boostWorstUs = static_cast<uint32_t>((t1 - t0) / 1000);
    boost.sent(p, t1);
    if (boost.on) { boostCount++; boostSinceNs = t1; }
    else boostTotalNs += t1 - boostSinceNs;
    return true;
}

void RedNaviProbe::boostStep() {
    if (isInactive() || !__atomic_load_n(&boostOpen, __ATOMIC_SEQ_CST)) return;
    const rn_boost::Profile want = boost.sample(shadersBusy(), uptimeNs());
    if ((want == rn_boost::Profile::Compute) != boost.on) {
        const bool was = boost.on;
        if (!boostSend(want, false)) { boostPublish("failed"); __atomic_store_n(&boostOpen, 0u, __ATOMIC_SEQ_CST); return; }
        if (was != boost.on) boostPublish(boost.on ? "on" : "off");
    }
    if (boost.done()) {
        __atomic_store_n(&boostAsleep, 1u, __ATOMIC_SEQ_CST);
        // A job that came between the sample and that line woke nobody.
        if (!shadersBusy() || !__atomic_exchange_n(&boostAsleep, 0u, __ATOMIC_SEQ_CST)) return;
    }
    boostTimer->setTimeoutUS(rn_boost::kSampleUs);
}

void RedNaviProbe::boostPublish(const char *state) {
    OSDictionary *d = OSDictionary::withCapacity(4);
    if (!d) return;
    if (OSString *s = OSString::withCString(state)) { d->setObject("state", s); s->release(); }
    rnPublishOne(d, "count", boostCount);
    rnPublishOne(d, "total_ms", boostTotalNs / 1000000);
    rnPublishOne(d, "slowest_message_us", boostWorstUs);
    setProperty("clock-boost", d);
    d->release();
}

void RedNaviProbe::powerBurstAction(OSObject *owner, IOInterruptEventSource *, int) {
    RedNaviProbe *self = OSDynamicCast(RedNaviProbe, owner);
    if (!self || self->isInactive()) return;
    self->powerBurstStep();
}

void RedNaviProbe::powerBurstStep() {
    // Clear govFastBoostable/govInIdle before SMU mailbox I/O and keep burstWakePending set until
    // govFastBoostable is finalized so rapid submits during smu13_send do not queue redundant wakeups.
    __atomic_store_n(&govFastBoostable, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&govInIdle, 0u, __ATOMIC_RELAXED);
    if (!managedPower || !pci || !regs || !gpuLive || !smuLock) {
        __atomic_store_n(&burstWakePending, 0u, __ATOMIC_RELEASE);
        return;
    }
    const uint16_t required = kIOPCICommandMemorySpace | kIOPCICommandBusMaster;
    const uint16_t command = pci->configRead16(kIOPCIConfigCommand);
    if (command == 0xffff || (command & required) != required) {
        __atomic_store_n(&burstWakePending, 0u, __ATOMIC_RELEASE);
        return;
    }
    auto sendFn = [this](uint32_t msg, uint32_t arg, uint32_t *out) {
        return rn_smu13_send(&gpu, msg, arg, out, nullptr, 100000);
    };
    IOLockLock(smuLock);
    const bool wasBurst = thermalGov.band == rn_smu13::ThermalBand::Burst;
    const bool ok = thermalGov.boostNow(sendFn);
    if (!ok) {
        thermalGov.restoreAuto(sendFn);
    }
    IOLockUnlock(smuLock);
    const bool fastOk = ok && thermalGov.canFastBoost();
    __atomic_store_n(&govInIdle, (fastOk && thermalGov.band == rn_smu13::ThermalBand::Idle) ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&govFastBoostable, fastOk ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&burstWakePending, 0u, __ATOMIC_RELEASE);
    if (!ok) {
        setProperty("smu-power-errno", static_cast<uint64_t>(-thermalGov.error), 32);
        setProperty("smu-policy-status", "policy failed (clock control disabled; fan/telemetry active)");
        thermalGov.mode = rn_smu13::ControlMode::Off;
        return;
    }
    if (!wasBurst && thermalGov.band == rn_smu13::ThermalBand::Burst) {
        ++burstWakeCount;
    }
}

void RedNaviProbe::powerStepManaged() {
    using namespace rn_smu13;
    const uint16_t required = kIOPCICommandMemorySpace | kIOPCICommandBusMaster;
    const uint16_t command = pci->configRead16(kIOPCIConfigCommand);
    if (command == 0xffff || (command & required) != required || !regs || !gpuLive || !smuLock) {
        powerStatus("device unavailable");
        return;
    }
    rn_smu13_metrics m {};
    IOLockLock(smuLock);
    const SampleResult result = smuMonitor.sample(&gpu, m);
    IOLockUnlock(smuLock);
    if (result != SampleResult::Fresh && result != SampleResult::Priming) {
        thermalGov.pause();
        __atomic_store_n(&govFastBoostable, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&govInIdle, 0u, __ATOMIC_RELAXED);
        jobLoad = {};
        if (result != SampleResult::Stale) {
            IOLockLock(smuLock);
            auto restoreSend = [this](uint32_t msg, uint32_t arg, uint32_t *out) {
                return rn_smu13_send(&gpu, msg, arg, out, nullptr, 100000);
            };
            const bool wasOd = fanCtrl.odActive;
            fanCtrl.restoreOdAuto([this](const rn_smu13_0_7_od_table *in) {
                return rn_smu13_write_od_table(&gpu, RN_SMU_DRIVER_TABLE_OFF, in);
            });
            if (wasOd) (void)uclkReassertLocked("od-restore");
            fanCtrl.restoreAuto(&gpu, restoreSend);
            thermalGov.restoreAuto(restoreSend);
            IOLockUnlock(smuLock);
        }
        if (result == SampleResult::Failed)
            setProperty("smu-power-errno", static_cast<uint64_t>(-smuMonitor.error), 32);
        powerStatus(result == SampleResult::Failed ? "transfer failed" :
                    result == SampleResult::Invalid ? "invalid metrics" :
                    result == SampleResult::Stalled ? "counter stalled" : "waiting for new metrics");
        if (OSDictionary *diag = OSDictionary::withCapacity(12)) {
            smuMonitor.diagnostics(m, [diag](const char *key, uint32_t value) { rnPublishOne(diag, key, value); });
            setProperty("smu-power-diagnostic", diag);
            diag->release();
        }
        if (result != SampleResult::Stale) return;
    }
    if (result == SampleResult::Fresh) {
        publishUtilization();
        const uint64_t now = rn_now_ns();
        const auto busy = __atomic_load_n(&gpuBusyTotalNs, __ATOMIC_RELAXED);
        const uint32_t load = jobLoad.update(now, static_cast<uint64_t>(busy));
        auto sendFn = [this](uint32_t msg, uint32_t arg, uint32_t *out) {
            return rn_smu13_send(&gpu, msg, arg, out, nullptr, 100000);
        };
        if (thermalGov.mode != ControlMode::Off) {
            const uint64_t lastSub = __atomic_load_n(&lastAnySubmitNs, __ATOMIC_RELAXED);
            const bool recentSubmit = lastSub != 0 && now >= lastSub && (now - lastSub) < 1500000000ull;
            const bool burstHint = __atomic_exchange_n(&submitBurstHint, 0u, __ATOMIC_RELAXED) != 0;
            bool pending = false;
            if (queueLock) {
                bool locked = false;
                for (int tr = 0; tr < 4; ++tr) {
                    if (IOLockTryLock(queueLock)) { locked = true; break; }
                    IODelay(2);
                }
                if (locked) {
                    for (uint32_t v = 1; v <= kVmSpaces; ++v) {
                        if (vmClient[v] && !vmClient[v]->idle()) { pending = true; break; }
                    }
                    IOLockUnlock(queueLock);
                } else {
                    pending = lastSub != 0 && now >= lastSub && (now - lastSub) < 200000000ull;
                }
            }
            IOLockLock(smuLock);
            const bool ok = thermalGov.tick(m, load, pending, sendFn, recentSubmit, burstHint);
            if (!ok) {
                thermalGov.restoreAuto(sendFn);
            }
            IOLockUnlock(smuLock);
            const bool fastOk = ok && thermalGov.canFastBoost();
            __atomic_store_n(&govInIdle, (fastOk && thermalGov.band == ThermalBand::Idle) ? 1u : 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&govFastBoostable, fastOk ? 1u : 0u, __ATOMIC_RELAXED);
            if (!ok) {
                setProperty("smu-power-errno", static_cast<uint64_t>(-thermalGov.error), 32);
                setProperty("smu-policy-status", "policy failed (clock control disabled; fan/telemetry active)");
                thermalGov.mode = ControlMode::Off;
            }
        }
        auto readOdFn = [this](rn_smu13_0_7_od_table *outOd) {
            return rn_smu13_read_od_table(&gpu, RN_SMU_DRIVER_TABLE_OFF, outOd);
        };
        auto writeOdFn = [this](const rn_smu13_0_7_od_table *inOd) {
            return rn_smu13_write_od_table(&gpu, RN_SMU_DRIVER_TABLE_OFF, inOd);
        };
        const bool isSmu1307 = asic && asic->mp1.major == 13 && asic->mp1.minor == 0 && asic->mp1.rev == 7;
        bool fanOk = true;
        bool publishOd = false;
        IOLockLock(smuLock);
        if (fanCtrl.odActive) {
            fanOk = fanCtrl.applyOdCurve(smuRunningLow, false, readOdFn, writeOdFn);
        } else {
            fanOk = fanCtrl.apply(&gpu, smuRunningLow, m.temperature[1], false, sendFn);
            if (!fanOk && fanCtrl.error == -ERANGE && isSmu1307) {
                fanCtrl.failed = false;
                fanCtrl.error = 0;
                fanOk = fanCtrl.applyOdCurve(smuRunningLow, false, readOdFn, writeOdFn);
                publishOd = true;
                if (fanCtrl.odActive) {
                    (void)uclkReassertLocked("od-fan-curve");
                    thermalGov.resetApplied();  // re-apply GFXCLK soft limits cleanly on next tick if PMFW reset them
                }
            }
        }
        if (uclkLocked && uclkTopMhz >= 200u && m.currClock[2] > 0u && m.currClock[2] + 100u < uclkTopMhz) {
            (void)uclkReassertLocked("watchdog");
        }
        IOLockUnlock(smuLock);
        if (publishOd && fanCtrl.odReadOk) {
            auto pubOd = [this](const char *prop, const rn_smu13_0_7_od_table &od) {
                if (OSDictionary *d = OSDictionary::withCapacity(20)) {
                    rnPublishOne(d, "feature_mask", od.featureCtrlMask);
                    rnPublishOne(d, "fan_mode", od.fanMode);
                    rnPublishOne(d, "zero_rpm", od.fanZeroRpmEnable);
                    rnPublishOne(d, "zero_rpm_stop_c", od.fanZeroRpmStopTemp);
                    rnPublishOne(d, "min_pwm", od.fanMinimumPwm);
                    rnPublishOne(d, "target_temp_c", od.fanTargetTemperature);
                    static const char *const tk[6] = {"t0","t1","t2","t3","t4","t5"};
                    static const char *const pk[6] = {"p0","p1","p2","p3","p4","p5"};
                    for (unsigned i = 0; i < 6; i++) {
                        rnPublishOne(d, tk[i], od.fanLinearTempPoints[i]);
                        rnPublishOne(d, pk[i], od.fanLinearPwmPoints[i]);
                    }
                    setProperty(prop, d);
                    d->release();
                }
            };
            pubOd("smu-od-boot", fanCtrl.bootOd);
            if (fanCtrl.odActive) pubOd("smu-od-active", fanCtrl.activeOd);
        }
        if (!fanOk) {
            setProperty("smu-fan-status", isSmu1307 ? "fallback: pmfw-auto (od fan curve rejected)" : "fallback: pmfw-auto (thm fan control rejected)");
            setProperty("smu-fan-errno", static_cast<uint64_t>(-fanCtrl.error), 32);
        } else if (fanCtrl.odActive) {
            setProperty("smu-fan-status", "active: od-fan-curve");
            removeProperty("smu-fan-errno");
        } else if (fanCtrl.manualActive) {
            setProperty("smu-fan-status", "active: thm-manual-curve");
        }
        const bool fanOverrideAllowed = fanCtrl.enabled ? !fanCtrl.failed
                                                        : canOverrideFan(smuMonitor.driverIf, smuMonitor.refDriverIf, smuRunningLow);

        OSDictionary *out = OSDictionary::withCapacity(36);
        bool complete = out != nullptr;
        auto add = [&](const char *key, uint64_t v) {
            if (!complete) return;
            OSNumber *n = OSNumber::withNumber(v, 64);
            complete = n && out->setObject(key, n);
            OSSafeReleaseNULL(n);
        };
        publishFields(m, now, smuMonitor, add);
        if (load <= 100) add("completed_jobs_pct", load);
        add("policy_mode", static_cast<uint32_t>(thermalGov.mode));
        add("policy_band", static_cast<uint32_t>(thermalGov.band));
        if (thermalGov.floorMhz) add("gfxclk_dpm_min_mhz", thermalGov.floorMhz);
        if (thermalGov.ceilingMhz) add("gfxclk_dpm_max_mhz", thermalGov.ceilingMhz);
        if (thermalGov.appliedMhz) add("gfxclk_requested_max_mhz", thermalGov.appliedMhz);
        if (thermalGov.appliedMinMhz) add("gfxclk_requested_min_mhz", thermalGov.appliedMinMhz);
        if (burstWakeCount) add("burst_wakeups", burstWakeCount);
        add("fan_target_pwm_pct", fanCtrl.lastTargetPwm);
        if (fanCtrl.appliedPwm != kFanAuto) add("fan_applied_pwm_pct", fanCtrl.appliedPwm);
        if (fanCtrl.duty100) add("fan_duty100", fanCtrl.duty100);
        add("uclk_locked", uclkLocked ? 1u : 0u);
        if (uclkReasserts) add("uclk_reasserts", uclkReasserts);
        add("fan_override_allowed", fanOverrideAllowed ? 1u : 0u);
        if (complete) {
            OSString *cm = OSString::withCString(counterModeName(smuMonitor.counterMode));
            OSString *fm = OSString::withCString(fanModeName(fanCtrl.mode()));
            OSString *bn = OSString::withCString(thermalBandName(thermalGov.band));
            complete = cm && fm && bn &&
                       out->setObject("counter_mode", cm) &&
                       out->setObject("fan_mode", fm) &&
                       out->setObject("policy_band_name", bn);
            OSSafeReleaseNULL(cm);
            OSSafeReleaseNULL(fm);
            OSSafeReleaseNULL(bn);
        }
        const bool published = complete && setProperty("smu-power", out);
        OSSafeReleaseNULL(out);
        if (!published) {
            powerStatus("publication failed");
            return;
        }
        removeProperty("smu-power-diagnostic");
        setProperty("smu-power-status", "active");
    }
    if (!isInactive() && powerTimer->setTimeoutMS(kSamplePeriodMs) != kIOReturnSuccess)
        powerStatus("timer unavailable");
}

// "% GPU" of a process in Activity Monitor is the "Device Utilization %" of the accelerator's PerformanceStatistics times the process's share of the GPU time (seen with the
// framework's session on macOS 15.7.3), and the family does not fill that key. It is the finished jobs' GPU time over the last interval, so the two queues together can pass 100
// and are cut there, and a long job counts in the interval it ends in. The SMU's own activity figure is not used: it covers the whole block and it read 100
// on an idle desktop until the second SDMA engine was started (rn_gfx_clock_gating).
void RedNaviProbe::publishUtilization() {
    uint64_t t, now;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &now);
    const uint64_t busy = static_cast<uint64_t>(gpuBusyTotalNs);
    uint64_t pct = utilAtNs && now > utilAtNs ? (busy - utilBusyNs) * 100 / (now - utilAtNs) : 0;
    if (pct > 100) pct = 100;
    utilBusyNs = busy;
    utilAtNs = now;
    OSIterator *it = getProvider() ? getProvider()->getClientIterator() : nullptr;
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        IOService *accel = OSDynamicCast(IOService, o);
        if (!accel || strcmp(accel->getMetaClass()->getClassName(), "RedNaviAccel2")) continue;
        OSObject *had = accel->copyProperty("PerformanceStatistics");
        const OSDictionary *old = OSDynamicCast(OSDictionary, had);
        OSDictionary *stats = old ? OSDictionary::withDictionary(old) : OSDictionary::withCapacity(1);
        if (stats) {
            rnPublishOne(stats, "Device Utilization %", pct);
            accel->setProperty("PerformanceStatistics", stats);
            stats->release();
        }
        OSSafeReleaseNULL(had);
    }
    OSSafeReleaseNULL(it);
}

void RedNaviProbe::powerStep() {
    publishUtilization();
    rn_smu13_metrics m;
    if (smuLock) IOLockLock(smuLock);
    const int rc = rn_smu13_read_metrics(&gpu, RN_SMU_DRIVER_TABLE_OFF, &m);
    if (smuLock) IOLockUnlock(smuLock);
    if (rc) { smuSilent = true; IOLog("RedNavi: SMU metrics: %d, telemetry stops\n", rc); return; }   // an SMU that does not answer is left alone
    if (OSDictionary *out = OSDictionary::withCapacity(16)) {
        rnPublishOne(out, "socket_power_w", m.socketPower);
        rnPublishOne(out, "board_power_w", m.boardPower);
        rnPublishOne(out, "gfxclk_mhz", m.gfxclkPostDs);
        rnPublishOne(out, "uclk_mhz", m.uclkPostDs);
        rnPublishOne(out, "fclk_mhz", m.fclkPostDs);
        rnPublishOne(out, "socclk_mhz", m.currClock[1]);
        rnPublishOne(out, "dispclk_mhz", m.currClock[8]);
        rnPublishOne(out, "dppclk_mhz", m.currClock[9]);
        rnPublishOne(out, "dcfclk_mhz", m.currClock[11]);
        rnPublishOne(out, "soc_mv", m.voltage[1]);
        rnPublishOne(out, "gfx_activity_pct", m.gfxActivity);
        rnPublishOne(out, "uclk_activity_pct", m.uclkActivity);
        rnPublishOne(out, "temp_edge_c", m.temperature[0]);
        rnPublishOne(out, "temp_hotspot_c", m.temperature[1]);
        rnPublishOne(out, "temp_mem_c", m.temperature[4]);
        rnPublishOne(out, "fan_rpm", m.fanRpm);
        rnPublishOne(out, "energy_accumulator", m.energy);
        rnPublishOne(out, "counter", m.metricsCounter);
        setProperty("smu-power", out);
        out->release();
    }
    powerTimer->setTimeoutMS(1000);
}

// The firmware's tables go through the driver table address, as in smu_cmn_update_table: the same VRAM the telemetry is read from, so smuLock is held.
static constexpr uint64_t kSmuTableVram = 0x0C300000ull;

int RedNaviProbe::fanTableRead(rn_fan::table &t) {
    const int rc = rn_smu13_send(&gpu, PPSMC_MSG_TransferTableSmu2Dram, rn_fan::kTableOverdrive, nullptr, nullptr, 100000);
    uint32_t *w = reinterpret_cast<uint32_t *>(&t);
    for (uint32_t i = 0; !rc && i < sizeof(t) / 4; i++) w[i] = rn_vram_rd32(&gpu, kSmuTableVram + i * 4);
    return rc;
}

uint32_t RedNaviProbe::fanUclkNow() {
    rn_smu13_metrics m;
    return rn_smu13_read_metrics(&gpu, kSmuTableVram, &m) ? 0 : m.uclkPostDs;
}

// The soft limits of the clocks once more, with smuLock held. Linux does this after every overdrive table (AMD_PP_TASK_READJUST_POWER_STATE in amdgpu_pm.c). The memory clock comes
// first: with it free the picture flickers at high refresh rates (rnUclkMayChange).
int RedNaviProbe::clocksAgain() {
    int first = 0;
    const auto thrice = [&](auto send) {
        int rc = -EIO;
        for (int i = 0; i < 3 && rc && rc != -ETIMEDOUT && first != -ETIMEDOUT; i++) rc = send();      // an SMU that does not answer is left alone
        if (rc && (!first || rc == -ETIMEDOUT)) first = rc;
    };
    const auto limit = [&](uint32_t msg, uint32_t clock, uint32_t mhz) {
        if (mhz) thrice([&] { return rn_smu13_send(&gpu, msg, (clock << 16) | mhz, nullptr, nullptr, 100000); });
    };
    thrice([&] { return uclkReassertLocked("fan curve"); });
    limit(PPSMC_MSG_SetSoftMaxByFreq, 2, uclkPinMhz);
    limit(PPSMC_MSG_SetSoftMinByFreq, 2, uclkPinMhz);
    limit(PPSMC_MSG_SetSoftMaxByFreq, 0, gfxPinMhz);
    limit(PPSMC_MSG_SetSoftMinByFreq, 0, gfxPinMhz);
    return first;
}

// The table, and right after it the limits of the clocks.
int RedNaviProbe::fanTableSend(const rn_fan::table &t) {
    fanClocksRc = 0;
    fanUclk[0] = fanUclkNow();
    fanUclk[1] = fanUclk[2] = 0;
    const uint32_t *w = reinterpret_cast<const uint32_t *>(&t);
    for (uint32_t i = 0; i < sizeof(t) / 4; i++) rn_vram_wr32(&gpu, kSmuTableVram + i * 4, w[i]);
    for (uint32_t i = 0; i < sizeof(t) / 4; i++) if (rn_vram_rd32(&gpu, kSmuTableVram + i * 4) != w[i]) return -EIO;      // never hand the SMU a table that is not there
    rn_hdp_flush(&gpu);
    const int rc = rn_smu13_send(&gpu, PPSMC_MSG_TransferTableDram2Smu, rn_fan::kTableOverdrive, nullptr, nullptr, 100000);
    if (rc == -ETIMEDOUT) return rc;
    fanUclk[1] = fanUclkNow();
    fanClocksRc = clocksAgain();
    if (fanClocksRc != -ETIMEDOUT) { IOSleep(20); fanUclk[2] = fanUclkNow(); }
    return rc ? rc : fanClocksRc;
}

// The table as the card has it and the limits from its power table. Only the limits are kept: the power table also names the board (serial number), so its copy is cleared.
int RedNaviProbe::fanLearn(const char **why) {
    *why = nullptr;
    if (fanKnown) return 0;
    int rc = fanTableRead(fanBoot);
    if (rc) return rc;
    rc = rn_smu13_send(&gpu, PPSMC_MSG_TransferTableSmu2Dram, rn_fan::kTableComboPptable, nullptr, nullptr, 100000);
    if (rc) return rc;
    uint32_t *lo = reinterpret_cast<uint32_t *>(&fanLow), *hi = reinterpret_cast<uint32_t *>(&fanHigh);
    for (uint32_t i = 0; i < sizeof(rn_fan::limits) / 4; i++) {
        lo[i] = rn_vram_rd32(&gpu, kSmuTableVram + rn_fan::kLimitsMinAt + i * 4);
        hi[i] = rn_vram_rd32(&gpu, kSmuTableVram + rn_fan::kLimitsMaxAt + i * 4);
    }
    for (uint32_t o = 0; o < rn_fan::kPptableBytes; o += 4) rn_vram_wr32(&gpu, kSmuTableVram + o, 0);
    *why = rn_fan::limitsWrong(fanLow, fanHigh);
    fanKnown = !*why;
    return 0;
}

// Sent, read back and compared (rn_fan::give). A card that does not show the curve afterwards gets its factory rules again.
IOReturn RedNaviProbe::fanCommand(const char *what) {
    if (!smuEnabled || !smuLock) return kIOReturnNotReady;
    if (!asic || !rn_fan::known(asic->mp1.major, asic->mp1.minor, asic->mp1.rev)) return kIOReturnUnsupported;
    uint32_t other = 0;
    if (bootArg("rednavi_fan_mode", &other, sizeof(other)) && other) return kIOReturnBusy;     // the managed SMU loop drives the fan
    const bool look = !strcmp(what, "read"), factory = !strcmp(what, "factory");
    rn_fan::curve c;
    if (!look && !factory && !rn_fan::parse(what, c)) return kIOReturnBadArgument;
    IOLockLock(smuLock);
    const char *why = nullptr, *state = nullptr;
    rn_fan::table now = {};
    int rc = fanLearn(&why);
    IOReturn ret = kIOReturnSuccess;
    if (rc) { state = "the SMU does not answer for its table"; ret = kIOReturnIOError; }
    else if (why) { state = why; ret = kIOReturnUnsupported; }
    else if (!look && !factory && (why = rn_fan::curveWrong(c, fanLow, fanHigh))) { state = why; ret = kIOReturnBadArgument; }
    else if (!look) {
        const auto send = [this](const rn_fan::table &t) { return fanTableSend(t); };
        const auto read = [this](rn_fan::table &t) { return fanTableRead(t); };
        rc = factory ? rn_fan::restore(fanBoot, fanLeft, send, read) : rn_fan::give(fanBoot, c, fanLeft, send, read);
        if (!rc) state = factory ? "factory" : "curve";
        else if (fanLeft.curve) state = "failed, and the factory rules are not back: a curve may be in the card";
        else state = rc == rn_fan::kNotTaken ? "the card did not take it, factory rules" : "the SMU refuses the table or the clock limits after it, factory rules";
        if (rc) ret = rc == rn_fan::kNotTaken ? kIOReturnUnsupported : kIOReturnIOError;
    }
    if (fanKnown && rc != -ETIMEDOUT) {
        const int again = fanTableRead(now);
        if (!rc) rc = again;
        if (!state) state = again ? "the SMU does not answer for its table" : now.mode == rn_fan::kManual ? "curve" : "factory";
    }
    fanPublish(state, rc, now);
    IOLockUnlock(smuLock);
    IOLog("RedNavi: fan: %s (%d)\n", state, rc);
    return ret;
}

// rednavi_fan=<curve>: sent before the framebuffer is published, because the memory clock dips for a moment with every table and the picture can flash. Without it nothing is sent.
void RedNaviProbe::fanStart() {
    char text[rn_fan::kBootTextBytes] = {};
    if (!bootArg("rednavi_fan", text, sizeof(text))) return;
    text[sizeof(text) - 1] = 0;
    if (!rn_fan::bootText(text)) { setProperty("fan-boot", "rednavi_fan is not a curve, factory rules"); return; }
    const IOReturn ret = fanCommand(text);
    setProperty("fan-boot", ret == kIOReturnSuccess ? "curve sent" : "curve refused, see fan");
}

// Before the machine goes down and when the kext stops: the factory rules again.
void RedNaviProbe::fanEnd() {
    if (!fanLeft.curve || !smuLock) return;
    bool locked = false;
    for (int i = 0; i < 200 && !(locked = IOLockTryLock(smuLock)); i++) IOSleep(5);
    if (!locked) return;
    int rc = 0;
    if (fanLeft.curve) rc = rn_fan::restore(fanBoot, fanLeft, [this](const rn_fan::table &t) { return fanTableSend(t); }, [this](rn_fan::table &t) { return fanTableRead(t); });
    if (fanLeft.curve) IOLog("RedNavi: fan: the factory rules are not back (%d)\n", rc);
    IOLockUnlock(smuLock);
}

void RedNaviProbe::fanPublish(const char *state, int rc, const rn_fan::table &now) {
    OSDictionary *out = OSDictionary::withCapacity(24);
    if (!out) return;
    if (OSString *s = OSString::withCString(state)) { out->setObject("state", s); s->release(); }
    rnPublishOne(out, "rc", static_cast<uint32_t>(rc));
    rnPublishOne(out, "clocks_rc", static_cast<uint32_t>(fanClocksRc));
    rnPublishOne(out, "restore_at_end", fanLeft.curve);
    rnPublishOne(out, "uclk_before_mhz", fanUclk[0]);
    rnPublishOne(out, "uclk_table_mhz", fanUclk[1]);
    rnPublishOne(out, "uclk_limits_mhz", fanUclk[2]);
    if (fanKnown) {
        char text[96];
        size_t at = 0;
        for (uint32_t i = 0; i < 6; i++) at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "%s%u:%u", i ? " " : "", now.temp[i], now.pwm[i]));
        if (OSString *s = OSString::withCString(text)) { out->setObject("points", s); s->release(); }
        rnPublishOne(out, "manual", now.mode);
        rnPublishOne(out, "zero_rpm", now.zeroRpm);
        rnPublishOne(out, "zero_rpm_stop_c", now.zeroRpmStop);
        rnPublishOne(out, "min_pwm", now.minPwm);
        rnPublishOne(out, "target_c", now.targetTemp);
        rnPublishOne(out, "target_rpm", now.targetRpm);
        rnPublishOne(out, "limit_rpm", now.limitRpm);
        rnPublishOne(out, "pwm_from", fanLow.pwm);
        rnPublishOne(out, "pwm_to", fanHigh.pwm);
        rnPublishOne(out, "temp_from", fanLow.temp);
        rnPublishOne(out, "temp_to", fanHigh.temp);
        rnPublishOne(out, "zero_rpm_settable", (fanHigh.features & rn_fan::kFeatureZeroRpm) != 0);
    }
    setProperty("fan", out);
    out->release();
}

void RedNaviProbe::hpdStep() {
    uint32_t dmu = 0;
    if (!ipBase(kRNHwIdDmu, &dmu, 2)) return;
    if (uint32_t quick = 1; !stepsShort && modeLock) {                      // the poll runs, so DP-1 has been brought up as always
        bootArg("rednavi_dp_replug", &quick, sizeof(quick));
        IOLockLock(modeLock);
        stepsShort = quick != 0;
        IOLockUnlock(modeLock);
    }
    static const uint32_t off[5] = {0x1f14, 0x1f1c, 0x1f24, 0x1f2c, 0x1f34};
    uint32_t live = 0;
    for (uint32_t i = 0; i < 5; i++) if ((rd((dmu + off[i]) * 4) & 0x12) == 0x12) live |= 1u << i;   // DC_HPD_SENSE and DC_HPD_SENSE_DELAYED, the upper bits read as noise
    if (live != hpdLive) {
        IOLog("RedNavi: HPD sense 0x%02x -> 0x%02x (bit n = HPDn; HPD4 DisplayPort, HPD2 HDMI-A-3, HPD0 HDMI-A-4)\n", hpdLive, live);
        hpdLive = live;
        hpdChanges++;
        if (modeLock) { IOLockLock(modeLock); mark("cables", live); IOLockUnlock(modeLock); }
        setProperty("hpd-live", static_cast<uint64_t>(live), 32);
        setProperty("hpd-changes", static_cast<uint64_t>(hpdChanges), 32);
    }
    if (hdmiModeset) hdmiHotplug(live);
    dualAuto(live);
    // Read-only look for display underflow (the black top third under GPU load, 2026-11-29): ODM0_OPTC_INPUT_GLOBAL_CONTROL (0x1aca) holds the sticky OPTC underflow flag on
    // Linux (OPTC_UNDERFLOW_OCCURRED_STATUS; the bit position is not checked on this card, so the raw value is published). Nothing is written, so a flag that was set stays set:
    // 'optc-ctl-seen' is the OR of every value read, 'optc-ctl-now' the last one. Compare both before and after a flash.
    static uint32_t optcSeen;
    const uint32_t optc = rd((dmu + 0x1aca) * 4);
    optcSeen |= optc;
    setProperty("optc-ctl-now", static_cast<uint64_t>(optc), 32);
    uint32_t dccg = 0;
    if (ipBase(kRNHwIdDmu, &dccg, 1)) setProperty("disp-divider", static_cast<uint64_t>(rd((dccg + 0x64) * 4)), 32);     // whether the divider set for a mode stays
    setProperty("optc-ctl-seen", static_cast<uint64_t>(optcSeen), 32);
    if (hpdTimer) hpdTimer->setTimeoutMS(500);
}

// One load of the driver's DMCUB. 0: it runs (dmubUp, its mailbox); 1: it failed before the running firmware was touched (with
// rednavi_hdmi=1 the firmware's DMCUB and its mailbox are still in use); 2: it failed after the running firmware was stopped, so no DMCUB runs;
// 3: rednavi_dmub_min=1: released and running, but with no mailbox (a debugging stage; not usable for mode sets).
int RedNaviProbe::loadDmcubOnce() {
    uint32_t mode = 0;
    bootArg("rednavi_dmub_mode", &mode, sizeof(mode));
    uint32_t viaPsp = 0;
    bootArg("rednavi_dmub_psp", &viaPsp, sizeof(viaPsp));
    // Checked before the PSP is asked for anything: the firmware's DMCUB must keep running when this image cannot take over.
    if (!vbiosCopy || vbiosCopy->getLength() != fw->dmub_vbios_size) {
        IOLog("RedNavi: DMUB: VBIOS size %u does not match the firmware header (%u)\n", vbiosCopy ? vbiosCopy->getLength() : 0, fw->dmub_vbios_size);
        setProperty("dmub-skip", "the VBIOS size is not the one dmub_fw.h was generated for");
        setProperty("dmub-vbios-size", static_cast<uint64_t>(vbiosCopy ? vbiosCopy->getLength() : 0), 32);
        return 1;
    }
    if (viaPsp) {
        // psp_load_non_psp_fw: stage the signed image in the 1 MB buffer and ask the sOS to load it.
        for (uint32_t off = 0; off < kRNPspBufSize; off += 4) vramWrite(kRNPspBufVramOffset + off, 0);
        for (uint32_t off = 0; off < fw->dmub_signed_size; off += 4) {
            uint32_t v = 0;
            for (uint32_t k = 0; k < 4 && off + k < fw->dmub_signed_size; k++) v |= static_cast<uint32_t>(fw->dmub_signed[off + k]) << (8 * k);
            vramWrite(kRNPspBufVramOffset + off, v);
        }
        uint64_t mc = kRNVramMcBase + kRNPspBufVramOffset;
        uint32_t args[4] = {static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32), fw->dmub_signed_size, kRNPspFwTypeDmub};
        uint32_t resp[4] = {};
        bool ok = pspSubmit(kRNPspCmdLoadIpFw, args, 4, resp, 4);
        IOLog("RedNavi: PSP LOAD_IP_FW DMUB (%u bytes): fence %s, status = 0x%08x, fw_addr = 0x%08x%08x\n", fw->dmub_signed_size, ok ? "ok" : "missing", resp[0], resp[3], resp[2]);
        const char *pn[4] = {"fence_ok", "status", "fw_addr_lo", "fw_addr_hi"};
        uint32_t pv[4] = {ok, resp[0], resp[2], resp[3]};
        rnPublish(this, "psp-load-dmub", pn, pv, 4);
        dmcubSnapshot("dmcub-snap-after-psp");
        if (!ok || resp[0] != 0) return 1;
        // The sOS has replaced the firmware's DMCUB: the mailbox adopted from it (rednavi_hdmi=1) is gone, and any failure from here is "no DMCUB".
        dmubUp = false;
    }
    const int afterStop = viaPsp ? 2 : 1;
    uint32_t dmu = 0;
    if (!ipBase(kRNHwIdDmu, &dmu, 2)) { IOLog("RedNavi: DMUB: no DMU base 2\n"); return afterStop; }
    uint32_t regLen = static_cast<uint32_t>(regs->getLength());
    if ((dmu + 0x21a) * 4 + 4 > regLen) { IOLog("RedNavi: DMUB: registers outside BAR\n"); return afterStop; }

    auto R = [&](uint32_t dword) { return rd((dmu + dword) * 4); };
    auto W = [&](uint32_t dword, uint32_t v) { wr((dmu + dword) * 4, v); };
    auto U = [&](uint32_t dword, uint32_t mask, uint32_t v) { W(dword, (R(dword) & ~mask) | (v & mask)); };
    // dword offsets from dcn_3_2_0_offset.h, all at DMU base index 2
    const uint32_t CNTL = 0x1f6, CNTL2 = 0x200, SEC = 0x1ce, S0 = 0x1e3, S7 = 0x1ea, S14 = 0x1f1, S15 = 0x1f2;
    const uint32_t GPINT1 = 0x1f8, RST = 0x342;
    const uint32_t IN_BASE = 0x1d4, IN_SIZE = 0x1d5, IN_WP = 0x1d6, IN_RP = 0x1d7;
    const uint32_t O0_BASE = 0x1d8, O0_SIZE = 0x1d9, O0_WP = 0x1da, O0_RP = 0x1db;
    const uint32_t O1_BASE = 0x1dc, O1_SIZE = 0x1dd, O1_WP = 0x1de, O1_RP = 0x1df;
    auto CWOFF = [](uint32_t n) { return 0x1b5 + 2 * n; };   // REGIONx_CWn_OFFSET (+1 is _HIGH)
    auto CWBASE = [](uint32_t n) { return 0x1a5 + n; };
    auto CWTOP = [](uint32_t n) { return 0x1ad + n; };
    const uint32_t EN = 0x80000000u, ADDR_MASK = 0x1FFFFFFFu;

    IOLog("RedNavi: DMUB: before: CNTL=0x%08x CNTL2=0x%08x SEC=0x%08x SCRATCH0=0x%08x\n", R(CNTL), R(CNTL2), R(SEC), R(S0));

    uint32_t minimal = 0;                       // rednavi_dmub_min=1: after the PSP load, only release the reset
    bootArg("rednavi_dmub_min", &minimal, sizeof(minimal));
    if (viaPsp && minimal) {
        U(RST, 1u << 8, 0);
        U(CNTL, (1u << 16) | (1u << 19), (1u << 16) | (1u << 19));
        U(CNTL2, 1, 0);
        uint32_t st = 0, ms = 0;
        for (; ms < 3000; ms++) { st = R(S0); if ((st & 3) == 3) break; IOSleep(1); }
        IOLog("RedNavi: DMUB minimal release: after %u ms SCRATCH0=0x%08x\n", ms, st);
        dmcubSnapshot("dmcub-snap-end");
        return (st & 3) == 3 ? 3 : 2;       // 3: running, but no windows or mailbox were set up: dmubUp stays false, nothing can send it a command
    }

    // dmub_dcn32_reset: ask the running firmware to stop, then hold the DMCUB in reset.
    dmubUp = false;                             // the mailbox adopted from the firmware of the machine (rednavi_hdmi=1) ends here
    bool enabled = (R(CNTL) >> 16) & 1, inReset = R(CNTL2) & 1;
    if (enabled && !inReset) {
        W(GPINT1, kRNDmubGpintStopFw);
        uint32_t i = 0;
        for (; i < 1000; i++) { if (R(S7) == kRNDmubStopResponse) break; IOSleep(1); }
        IOLog("RedNavi: DMUB: STOP_FW response %s after %u ms (SCRATCH7=0x%08x)\n", R(S7) == kRNDmubStopResponse ? "received" : "NOT received", i, R(S7));
        for (; i < 1000; i++) { if ((R(CNTL) >> 20) & 1) break; IOSleep(1); }
    }
    if (enabled) {
        U(CNTL2, 1, 1);
        IODelay(1);
        U(CNTL, 1u << 16, 0);
    }
    RN_STEP("RedNavi: DMUB step: clearing windows CW2-CW7\n");
    for (uint32_t n = 2; n <= 7; n++) U(CWTOP(n), EN, 0);
    RN_STEP("RedNavi: DMUB step: clearing ring pointers\n");
    W(IN_RP, 0); W(IN_WP, 0); W(O1_RP, 0); W(O1_WP, 0); W(O0_RP, 0); W(O0_WP, 0);
    W(S0, 0);
    W(GPINT1, 0);
    RN_STEP("RedNavi: DMUB step: building the block in VRAM (zeroing %u bytes)\n", fw->dmub_block_size);

    // Build the memory block (the windows of tools/dmub_layout.py) in VRAM.
    const uint64_t blockOff = kRNDmubBlockVramOff;
    for (uint32_t off = 0; off < fw->dmub_block_size; off += 4) vramWrite(blockOff + off, 0);
    for (uint32_t off = 0; off < fw->dmub_inst_size; off += 4) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < 4 && off + k < fw->dmub_inst_size; k++) v |= static_cast<uint32_t>(fw->dmub_inst[off + k]) << (8 * k);
        vramWrite(blockOff + fw->dmub_win[RN_DMUB_INST_CONST].off + off, v);
    }
    RN_STEP("RedNavi: DMUB step: zeroed, copying code (%u bytes)\n", fw->dmub_inst_size);
    const uint8_t *vb = static_cast<const uint8_t *>(vbiosCopy->getBytesNoCopy());
    for (uint32_t off = 0; off < fw->dmub_vbios_size; off += 4) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < 4 && off + k < fw->dmub_vbios_size; k++) v |= static_cast<uint32_t>(vb[off + k]) << (8 * k);
        vramWrite(blockOff + fw->dmub_win[RN_DMUB_VBIOS].off + off, v);
    }
    RN_STEP("RedNavi: DMUB step: copied VBIOS, verifying code\n");
    uint32_t bad = 0;
    for (uint32_t off = 0; off < fw->dmub_inst_size; off += 4) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < 4 && off + k < fw->dmub_inst_size; k++) v |= static_cast<uint32_t>(fw->dmub_inst[off + k]) << (8 * k);
        if (vramRead(blockOff + fw->dmub_win[RN_DMUB_INST_CONST].off + off) != v) bad++;
    }
    IOLog("RedNavi: DMUB: block of %u bytes built at VRAM +0x%llx, %u mismatching code dwords\n", fw->dmub_block_size, blockOff, bad);
    if (bad) return 2;

    auto addr = [&](uint32_t winOff) -> uint64_t { return mode ? blockOff + winOff : kRNVramMcBase + blockOff + winOff; };
    auto window = [&](uint32_t n, uint64_t offset, uint32_t base, uint32_t top) {
        W(CWOFF(n), static_cast<uint32_t>(offset));
        W(CWOFF(n) + 1, static_cast<uint32_t>(offset >> 32));
        W(CWBASE(n), base & ADDR_MASK);
        W(CWTOP(n), (top & ADDR_MASK) | EN);
    };

    // dmub_dcn32_backdoor_load: code and stack windows, addressed as VRAM offsets (fb_base removed).
    if (!viaPsp) {
    U(SEC, 1u << 16, 1u << 16);                 // DMCUB_SEC_RESET = 1
    U(CNTL, 1u << 16, 0);
    window(0, blockOff + fw->dmub_win[RN_DMUB_INST_CONST].off, kRNDmubCw0Base, kRNDmubCw0Base + fw->dmub_win[RN_DMUB_INST_CONST].size - 1);
    window(1, blockOff + fw->dmub_win[RN_DMUB_STACK].off, kRNDmubCw1Base, kRNDmubCw1Base + fw->dmub_win[RN_DMUB_STACK].size - 1);
    U(SEC, (1u << 16) | (0xFFu << 8), 0x20u << 8);   // DMCUB_SEC_RESET = 0, DMCUB_MEM_UNIT_ID = 0x20
    }

    RN_STEP("RedNavi: DMUB step: block verified, programming windows\n");
    // dmub_dcn32_enable_dmub_boot_options and setup_windows: VBIOS, mailbox, trace, firmware state.
    W(S14, 0);
    window(3, addr(fw->dmub_win[RN_DMUB_VBIOS].off), kRNDmubCw3Base, kRNDmubCw3Base + fw->dmub_win[RN_DMUB_VBIOS].size);
    window(4, addr(fw->dmub_win[RN_DMUB_MAILBOX].off), kRNDmubCw4Base, kRNDmubCw4Base + fw->dmub_win[RN_DMUB_MAILBOX].size);
    window(5, addr(fw->dmub_win[RN_DMUB_TRACEBUFF].off), kRNDmubCw5Base, kRNDmubCw5Base + fw->dmub_win[RN_DMUB_TRACEBUFF].size);
    uint64_t t = addr(fw->dmub_win[RN_DMUB_TRACEBUFF].off);   // REGION5 aliases the trace buffer
    W(0x198, static_cast<uint32_t>(t));
    W(0x199, static_cast<uint32_t>(t >> 32));
    W(0x1a2, ((fw->dmub_win[RN_DMUB_TRACEBUFF].size - 1) & ADDR_MASK) | EN);
    window(6, addr(fw->dmub_win[RN_DMUB_FW_STATE].off), kRNDmubCw6Base, kRNDmubCw6Base + fw->dmub_win[RN_DMUB_FW_STATE].size);
    W(O0_BASE, kRNDmubRegion5Base + kRNDmubTraceEntryOff);
    W(O0_SIZE, fw->dmub_win[RN_DMUB_TRACEBUFF].size - kRNDmubTraceEntryOff);
    W(IN_BASE, kRNDmubCw4Base);
    W(IN_SIZE, kRNDmubRbSize);
    W(O1_BASE, kRNDmubCw4Base + kRNDmubRbSize);
    W(O1_SIZE, kRNDmubRbSize);

    RN_STEP("RedNavi: DMUB step: windows set, releasing reset\n");
    // dmub_dcn32_reset_release
    U(RST, 1u << 8, 0);                         // DMUIF_SOFT_RESET = 0
    W(S15, 0);
    U(CNTL, (1u << 16) | (1u << 19), (1u << 16) | (1u << 19));   // DMCUB_ENABLE, DMCUB_TRACEPORT_EN
    U(CNTL2, 1, 0);                             // DMCUB_SOFT_RESET = 0

    uint32_t st = 0, ms = 0;
    for (; ms < 3000; ms++) { st = R(S0); if ((st & 3) == 3) break; IOSleep(1); }
    IOLog("RedNavi: DMUB: after %u ms SCRATCH0=0x%08x (bit0 dal_fw, bit1 mailbox_rdy) CNTL=0x%08x CNTL2=0x%08x SEC=0x%08x\n", ms, st, R(CNTL), R(CNTL2), R(SEC));
    if ((st & 3) == 3) {
        dmubUp = true; dmubDmu = dmu; dmubMailbox = blockOff + fw->dmub_win[RN_DMUB_MAILBOX].off;
        uint32_t cmdArg = 0;
        bootArg("rednavi_dmub_cmd", &cmdArg, sizeof(cmdArg));
        if (cmdArg == 1) {
            // dmub_srv_fb_cmd_queue + dmub_srv_fb_cmd_execute: copy the command into the ring at the
            // write pointer, then move the write pointer; the firmware advances the read pointer.
            uint32_t wp = R(IN_WP), slot = wp % kRNDmubRbSize;
            uint64_t slotAddr = blockOff + fw->dmub_win[RN_DMUB_MAILBOX].off + slot;
            for (uint32_t i = 0; i < 64; i += 4) vramWrite(slotAddr + i, 0);
            vramWrite(slotAddr, 6u | (14u << 24));    // header: type QUERY_FEATURE_CAPS (6), payload 14 bytes
            uint32_t newWp = (wp + 64) % kRNDmubRbSize;
            W(IN_WP, newWp);
            uint32_t rp = 0, waited = 0;
            for (; waited < 1000; waited++) { rp = R(IN_RP); if (rp == newWp) break; IOSleep(1); }
            uint32_t reply[5];
            for (uint32_t i = 0; i < 5; i++) reply[i] = vramRead(slotAddr + i * 4);
            IOLog("RedNavi: DMUB cmd QUERY_FEATURE_CAPS: wptr 0x%x -> 0x%x, rptr 0x%x after %u ms, slot %08x %08x %08x %08x %08x\n", wp, newWp, rp, waited, reply[0], reply[1], reply[2], reply[3], reply[4]);
            const char *cn[9] = {"rptr_reached", "wptr", "rptr", "slot0", "slot1", "slot2", "slot3", "slot4", "outbox1_wptr"};
            uint32_t cv[9] = {rp == newWp, newWp, rp, reply[0], reply[1], reply[2], reply[3], reply[4], R(O1_WP)};
            rnPublish(this, "dmub-cmd", cn, cv, 9);
        }
    }
    const char *names[12] = {"scratch0", "scratch1", "scratch2", "cntl", "cntl2", "inbox_wptr", "inbox_rptr", "mode", "sec_cntl", "fault_addr", "timer", "scratch14"};
    uint32_t vals[12] = {st, R(0x1e4), R(0x1e5), R(CNTL), R(CNTL2), R(IN_WP), R(IN_RP), mode, R(SEC), R(0x1fa), R(0x1fd), R(S14)};
    rnPublish(this, "dmub-load", names, vals, 12);
    dmcubSnapshot("dmcub-snap-end");
    return (st & 3) == 3 ? 0 : 2;
}

// The driver's DMCUB, tried twice: once it has stopped the firmware's, a load that does not come up leaves the card with no DMCUB at all
// (every mode set and transmitter command then fails). The result of each try is the NVRAM variable rednavi-trace-dmcub. Whether a second
// PSP LOAD_IP_FW in the same boot works is not verified on hardware.
void RedNaviProbe::loadDmcub() {
    if (!fw->dmub_signed) { IOLog("RedNavi: built without dmub_fw.h of this die, DMUB load not available\n"); return; }
    uint32_t arg = 0;
    if (!bootArg("rednavi_dmub_load", &arg, sizeof(arg)) || arg != 1) {
        IOLog("RedNavi: DMUB load not requested (boot-arg rednavi_dmub_load=1)\n");
        return;
    }
    char t[192] = "";                                   // both attempts, so that a retry does not hide the failure of the first
    for (int attempt = 1; attempt <= 2; attempt++) {
        uint64_t t0, t1, ns = 0;
        clock_get_uptime(&t0);
        const int rc = loadDmcubOnce();
        clock_get_uptime(&t1);
        absolutetime_to_nanoseconds(t1 - t0, &ns);
        const size_t len = strlen(t);
        snprintf(t + len, sizeof(t) - len, "%sattempt %d: %s after %llu ms", len ? "; " : "", attempt,
                 rc == 0 ? "running" : rc == 1 ? "failed, firmware's DMCUB kept" : rc == 3 ? "running without a mailbox (rednavi_dmub_min)" : "failed, no DMCUB",
                 ns / 1000000ull);
        traceKey("rednavi-trace-dmcub", t);
        setProperty("dmub-load-result", t);
        IOLog("RedNavi: DMUB load %s\n", t);
        if (rc == 0 || rc == 3) return;
    }
}

bool RedNaviProbe::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return false;
    {   // Keep the last stage of the previous boot: a boot that stopped on the splash is overwritten by the next boot that works. `nvram rednavi-trace-prev` after any boot.
        IORegistryEntry *opt = IORegistryEntry::fromPath("/options", gIODTPlane);
        if (opt) {
            auto savePrev = [&](const char *srcKey, const char *dstKey) {
                OSObject *obj = opt->copyProperty(srcKey);
                if (!obj) return;
                if (OSString *s = OSDynamicCast(OSString, obj)) {
                    opt->setProperty(dstKey, s);
                } else if (OSData *d = OSDynamicCast(OSData, obj)) {
                    // IODTNVRAM often exposes persisted NVRAM strings as OSData on reload.
                    const uint32_t len = d->getLength();
                    if (len > 0 && len < 256) {
                        char buf[256];
                        memcpy(buf, d->getBytesNoCopy(), len);
                        buf[len] = '\0';
                        if (OSString *s = OSString::withCString(buf)) { opt->setProperty(dstKey, s); s->release(); }
                    }
                }
                obj->release();
            };
            savePrev("rednavi-trace", "rednavi-trace-prev");
            savePrev("rednavi-trace-accel", "rednavi-trace-accel-prev");
            savePrev("rednavi-trace-dmcub", "rednavi-trace-dmcub-prev");
            savePrev("rednavi-trace-modeset", "rednavi-trace-modeset-prev");
            savePrev("rednavi-trace-gpu", "rednavi-trace-gpu-prev");
            savePrev("rednavi-trace-beat", "rednavi-trace-beat-prev");
            opt->release();
        }
    }
    {
        uint32_t v = 0;                                                     // before the first step
        bootArg("rednavi_progress", &v, sizeof(v));
        if (v == 1) progressLock = IOLockAlloc();
        keepConsole = v == 2;
    }
    trace("start: enter");

    modeLock = IOLockAlloc();
    displayAdd();
    powerNote = registerPrioritySleepWakeInterest(&RedNaviProbe::powerChange, this, nullptr);
    uint32_t dualHz = 0; bootArg("rednavi_dual_hz", &dualHz, sizeof(dualHz));
    uint32_t pair = 0; dualHdmi = bootArg("rednavi_dual_hdmi", &pair, sizeof(pair)) && pair == 1;
    uint32_t dp2 = 0; dualDp2 = bootArg("rednavi_dual_dp2", &dp2, sizeof(dp2)) && dp2 == 1;
    headMenu = rn_dual::has_rate(~0u, dualHz);
    hdmiFast = dualHdmi && headMenu;
    { uint32_t first = 0; dpFirstAsk = bootArg("rednavi_dp_first", &first, sizeof(first)) && first == 1; }
    if (headMenu) dpFirstWant = dualHz;
    if (const rn_dual::Rate *r = rn_dual::rate(dualHz)) { head2Mode = r->mode; head2Capture = &r->capture; }
    smuLock = IOLockAlloc();
    boLock = IOLockAlloc();
    vmPtLock = IOLockAlloc();
    bos = static_cast<RNBo *>(IOMalloc(sizeof(RNBo) * kBoCap));
    if (!bos) return false;
    memset(bos, 0, sizeof(RNBo) * kBoCap);
    {
        uint32_t mb = 0;
        if (bootArg("rednavi_bo_budget_mb", &mb, sizeof(mb)) && mb >= 16 && mb <= 16384) boBudget = static_cast<uint64_t>(mb) << 20;
        IOLog("RedNavi: host BO budget %llu MB (512 MB reserved for compositor)\n", (unsigned long long)(boBudget >> 20));
    }
    queueLock = IOLockAlloc();
    { uint32_t v = 0; if (bootArg("rednavi_hang_ms", &v, sizeof(v)) && v >= 100 && v <= 9000) hangMs = v; }
    rn_compute_lock_init();
    pci->setMemoryEnable(true);
    dumpPci();
    // PCIe AtomicOps are switched on only on the paths that write to the card (below), not before the board is known: a read-only board gets no config write.

    regs = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + kRNRegBar * 4);
    if (!regs) {
        IOLog("RedNavi: could not map register BAR%u\n", kRNRegBar);
        return false;
    }
    IOLog("RedNavi: registers mapped, %llu KB\n", (uint64_t)regs->getLength() >> 10);
    rn_device_init(&gpu, "RedNavi", reinterpret_cast<volatile void *>(regs->getVirtualAddress()), regs->getLength());
    for (uint32_t i = 0; i < 4; i++) ipBase(kRNHwIdGc, &gpu.reg_offset[RN_GC_HWIP][0][i], i);
    ipBase(kRNHwIdMp1, &gpu.reg_offset[RN_MP1_HWIP][0][0]);

    // The card is looked up once in the ASIC table (RedNavi/asic.cpp) by the versions in its IP discovery table and its PCI device ID.
    // Anything that is not in the table (the RX 7600, 1002:7480, for example) only gets the table and the VBIOS dumped: every register
    // number and firmware below belongs to the ASICs of the table, and nothing here has been checked on another die.
    trace("start: discovery");
    dumpDiscovery();
    uint16_t pciDevice = pci->configRead16(kIOPCIConfigDeviceID);
    // The memory size picks the board among boards that share a device ID (the RX 7800 XT and the RX 7700 XT are both 1002:747E): the register says 16368 MB on the
    // first and about 12272 MB on the second. A card whose size matches no board of its ID is not in the table.
    asic = disc ? rn_asic_lookup(static_cast<const uint8_t *>(disc->getBytesNoCopy()), disc->getLength(), pciDevice, &board, vramMbytes) : nullptr;
    if (!asic) board = nullptr;
    // probe() went by the PCI ID and the memory size; the IP versions have the last word. The RX 7600 has no write_ok, and its defaults run its bring-up ladder.
    if (!board || (!board->write_ok && !(bootDefaults == RN_BOOT_NAVI33 && asic == &kRNAsicNavi33 && board->inherit_gop))) {
        bootDefaults = RN_BOOT_NONE;
        pci->setProperty(kRNDefaultsKey, kOSBooleanFalse);
        setProperty(kRNDefaultsKey, kOSBooleanFalse);
    }
    if (asic) rn_gc_select(asic->gc);                 // the GC register offsets of this ASIC's GC version (gc_regs.h)
    publishAsic();
    trace("start: asic");
    {   // probe() put this instance in the IOFramebuffer slot when the board's row says the kext drives its display (rn_board_display). A board that does it by
        // inheriting the GOP's pipe gets that here, before any stage writes to the card; when the table and the card disagree or the pipe cannot be inherited, the
        // slot goes back to the boot framebuffer (IOKit starts the next candidate of the category).
        OSString *category = OSDynamicCast(OSString, getProperty(gIOMatchCategoryKey));
        const bool fbSlot = category && category->isEqualTo("IOFramebuffer");
        const bool ownPath = board && board->write_ok && board->replay;
        if (fbSlot && !ownPath && (!board || !board->inherit_gop || !inheritGopPipe())) {
            IOLog("RedNavi: no display for device 0x%04x, leaving the IOFramebuffer slot to the boot framebuffer\n", pciDevice);
            stop(provider);
            return false;
        }
        if (!fbSlot && board && board->inherit_gop) {   // probe() found the boot console outside this card's BAR0: say where it was, for the report
            PE_Video v {};
            if (IOPlatformExpert *pe = getPlatform()) if (pe->getConsoleInfo(&v) == kIOReturnSuccess) setProperty("boot-console-phys", static_cast<uint64_t>(v.v_baseAddr), 64);
            setProperty("fb-inherit", "boot console is not on this card: the boot framebuffer stays");
        }
    }
    if (!asic) {
        IOLog("RedNavi: device 0x%04x with %u MB of VRAM is not in the ASIC table, read-only: IP discovery and VBIOS only\n", pciDevice, vramMbytes);
        dumpVbios();
        registerService();
        return true;
    }
    // System Information reads the GPU name and VRAM size from these properties of the PCI node. Published for every known board, before the read-only and
    // RX 7600 ladder paths return: on the RX 7600 they were never set and System Information showed the 7 MB of the firmware framebuffer and no chipset.
    {
        uint32_t vramMb = board->vram_mb;
        OSData *m = OSData::withBytes(board->model, static_cast<unsigned int>(strlen(board->model) + 1));
        OSData *v = OSData::withBytes(&vramMb, sizeof(vramMb));
        if (m) { pci->setProperty("model", m); m->release(); }
        if (v) { pci->setProperty("VRAM,totalMB", v); v->release(); }
    }

    fw = !strcmp(asic->name, kRNFirmwareNavi32.asic) ? &kRNFirmwareNavi32 : !strcmp(asic->name, kRNFirmwareNavi33.asic) ? &kRNFirmwareNavi33 : nullptr;
    if (!fw || (!fw->psp && !board->write_ok)) {
        IOLog("RedNavi: this build has no firmware for a %s: no write stages\n", asic->name);
        setProperty("fw-die-mismatch", asic->name);
        if (inheritFbPending) {
            pci->setProperty("rednavi-fb-inherit", "no firmware for this die: keeping boot framebuffer");
            stop(provider);
            return false;
        }
        dumpVbios();
        registerService();
        return true;
    }
    // The bring-up ladder of a board without write_ok, opt-in: rednavi_ladder33 for the RX 7600, rednavi_ladder32 for the RX 7700 XT. A name per die, so that boot-args left from one card do nothing on another.
    uint32_t ladder = 0;
    if (!board->write_ok && (asic == &kRNAsicNavi33 ? bootArg("rednavi_ladder33", &ladder, sizeof(ladder)) && ladder <= 4 : bootArg("rednavi_ladder32", &ladder, sizeof(ladder)) && ladder <= 5) && ladder >= 1) {
        enableAtomicOps();
        if (inheritFbPending) dcn321ProbeDp();
        runLadder(ladder, asic == &kRNAsicNavi33 ? "ladder33" : "ladder32");   // no display block is read or written, except at rung 5 (Navi 32 only)
        const bool queuesReady = gpuLive && doorbellKeep && gfxQueueOk;
        uint32_t noAccel = 0;
        bootArg("rednavi_gop_noaccel", &noAccel, sizeof(noAccel));
        if (inheritFbPending) {
            if (queuesReady || noAccel == 1) {
                setProperty("head-index", static_cast<uint64_t>(0u), 32);
                publishSecondaryHead(queuesReady);
                setProperty("fb-head-count", static_cast<uint64_t>(headNub1 ? 2u : 1u), 32);
                setProperty("rednavi-fb-ready", kOSBooleanTrue);
            } else {
                IOLog("RedNavi: GOP inherit deferred because GPU queues did not come up; keeping boot framebuffer\n");
                pci->setProperty("rednavi-fb-inherit", "GPU queues not ready: keeping boot framebuffer");
                fbReady = false;
                inheritPipe = false;
                stop(provider);
                return false;
            }
        }
        // Publish observed readiness separately from framebuffer ownership and service registration.
        if (!fbReady) setProperty("display-mode", rn_display_mode_name(RN_DISPLAY_NONE));
        setProperty("uapi-version", static_cast<uint64_t>(RN_UAPI_VERSION), 32);
        setProperty("gfx-queue-ready", queuesReady ? kOSBooleanTrue : kOSBooleanFalse);
        // Keep UCLK locked on GOP-inherit (GOP static watermarks glitch on UCLK P-state switches).
        if (dcn321DmubUp) {
            const uint32_t dmu = dcn321DmubDmu;
            const char *const dn[] = {"cntl", "scratch0", "wptr", "rptr"};
            const uint32_t dv[] = {
                rd((dmu + rn_navi33::modeset::reg::kDmubCntl) * 4u),
                rd((dmu + rn_navi33::modeset::reg::kDmubScratch0) * 4u),
                rd((dmu + rn_navi33::modeset::reg::kDmubInbox1Wptr) * 4u),
                rd((dmu + rn_navi33::modeset::reg::kDmubInbox1Rptr) * 4u)
            };
            rnPublish(this, "dcn321-dmub-post", dn, dv, 4);
        }
        if (!inheritFbPending) dcn321ProbeDp();
        registerService();
        if (headNub1) headNub1->registerService();
        if (gpuLive && smuEnabled && !getProperty("gfx-init-error") && !getProperty("sdma-skip") && !getProperty("mes-skip"))
            powerStart();
        return true;
    }
    if (!board->write_ok) {      // a board known from a Linux capture: named and published, but the constants below are those of another board
        uint32_t noAccel = 0;
        bootArg("rednavi_gop_noaccel", &noAccel, sizeof(noAccel));
        if (inheritFbPending) {
            if (noAccel == 1) {
                setProperty("rednavi-fb-ready", kOSBooleanTrue);
            } else {
                IOLog("RedNavi: rednavi_ladder33 not set; keeping boot framebuffer\n");
                pci->setProperty("rednavi-fb-inherit", "rednavi_ladder33 not set: keeping boot framebuffer");
                fbReady = false;
                inheritPipe = false;
                stop(provider);
                return false;
            }
        }
        IOLog("RedNavi: %s (%s) is in the ASIC table without write stages: read-only, IP discovery and VBIOS only\n", board->model, asic->name);
        trace("start: read-only vbios");
        dumpVbios();
        trace("start: read-only done");
        registerService();
        return true;
    }

    trace("start: atomics");
    enableAtomicOps();
    trace("start: vbios");
    dumpVbios();
    trace("start: reg dumps");
    dumpRegs(kRNMailboxRegs, sizeof(kRNMailboxRegs) / sizeof(kRNMailboxRegs[0]), "mailbox-regs");
    if (disc && rn_mmhub_is_302(static_cast<const uint8_t *>(disc->getBytesNoCopy()), disc->getLength()))
        dumpRegs(kRNMmhubRegs302, sizeof(kRNMmhubRegs302) / sizeof(kRNMmhubRegs302[0]), "mmhub-regs");
    else
        dumpRegs(kRNMmhubRegs, sizeof(kRNMmhubRegs) / sizeof(kRNMmhubRegs[0]), "mmhub-regs");
    dumpRegs(kRNDmcubRegs, sizeof(kRNDmcubRegs) / sizeof(kRNDmcubRegs[0]), "dmcub-regs");
    dumpRegs(kRNHpdRegs, sizeof(kRNHpdRegs) / sizeof(kRNHpdRegs[0]), "hpd-regs");
    smuProbe("smu-info-early", false);   // registers only, before any stage that writes to the card
    dmcubSnapshot("dmcub-snap-boot");
    uint32_t survey = 0;
    if (bootArg("rednavi_hdmi_survey", &survey, sizeof(survey)) && survey == 1) {     // nothing below this point runs: the firmware's pipe stays as it is
        trace("start: hdmi survey");
        hdmiSurvey();
        registerService();
        return true;
    }
    trace("start: psp chain");
    loadPspChain();
    trace("start: psp ring");
    if (createPspRing()) {
        sendPspBootCfgGet();
        sendPspLoadToc();
        sendPspSetupTmr();
        trace("start: smu fw");
        loadSmuFw();
        trace("start: gc fw");
        loadGcFw();
    }
    uint32_t hdmi = 0;
    if (bootArg("rednavi_hdmi", &hdmi, sizeof(hdmi)) && hdmi == 1) {     // the display is the firmware's HDMI pipe: no DisplayPort boot stage runs
        trace("start: hdmi");
        dmubDumpBootRing();
        publishBootPipe();
        // With rednavi_dmub_load=1 the driver's DMCUB then replaces the firmware's and takes the mode and DisplayPort
        // commands: the firmware's never finished the transmitter ENABLE of PHY 0 (the second DisplayPort connector).
        if (hdmiInherit()) {
            progressStart();
            trace("start: dmcub");
            loadDmcub();
            // No DMCUB runs (the driver's did not come up after the firmware's was stopped): every mode set would fail and leave the pipe
            // half programmed, so the pipe stays as the firmware lit it and nothing reprograms it (no mode change, no hot plug).
            if (!dmubUp && hdmiModeset) {
                hdmiModeset = false;
                setProperty("hdmi-modeset-off", "no DMCUB after the load: modes and hot plug disabled");
                traceKey("rednavi-trace-modeset", "disabled: no DMCUB");
            }
        }
    } else {
        trace("start: dmcub");
        loadDmcub();
        trace("start: dp init");
        dpInit();
        trace("start: aux");
        probeAux();
        selectMode();
        trace("start: dp train");
        dpTrain();
        trace("start: dcn replay");
        dcnReplay();
    }
    trace("start: dcn dump");
    dcnDump();
    trace("start: smu probe");
    smuProbe("smu-info", true);          // messages, once the PSP and the display are up
    {
        struct rn_device *adev = &gpu;
        const char *hn[3] = {"c2pmsg_90", "sdma_version", "ms_uptime"};
        uint32_t hv[3] = {RREG32_SOC15(RN_MP1, 0, mmMP1_SMN_C2PMSG_90), rd(0x1295 * 4), 0};
        rnPublish(this, "after-smu-probe", hn, hv, 3);
    }
    trace("start: sdma test");
    sdmaTest();
    trace("start: vcn");
    vcnInit();
    trace("start: fan curve");
    fanStart();
    trace("start: both cables");
    dualBoot();
    trace("start: publish fb");
    publishFramebuffer();
    trace("start: hpd");
    hpdStart();
    trace("start: power watch");
    powerStart();
    boostStart();
    trace("start: memory clock");
    if (fbReady && modeLock) { IOLockLock(modeLock); uclkApply(uclkMustLock(selMode)); IOLockUnlock(modeLock); }     // the firmware's watermarks are not known to survive a memory clock change
    if (!fbReady) setProperty("display-mode", rn_display_mode_name(RN_DISPLAY_NONE));
    setProperty("uapi-version", static_cast<uint64_t>(RN_UAPI_VERSION), 32);
    setProperty("gfx-queue-ready", (gpuLive && doorbellKeep && gfxQueueOk) ? kOSBooleanTrue : kOSBooleanFalse);
    uint32_t brightness = 0;
    if (bootArg("rednavi_brightness", &brightness, sizeof(brightness)) && brightness == 1) {
        trace("start: monitor");
        char result[32] = "started";
        if (const auto r = monitorStart(); !r) snprintf(result, sizeof(result), "not started: 0x%08x", static_cast<unsigned>(r.error()));
        setProperty("monitor-hid", result);
    }
    trace("start: second desktop");
    dualEarly();
    trace("start: register service");
    registerService();
    trace("start: done");
    if (!bootMarkLock) bootMarkLock = IOLockAlloc();
    bootMark("start done");
    if (!bootBeatCall) bootBeatCall = thread_call_allocate([](thread_call_param_t self, thread_call_param_t) { static_cast<RedNaviProbe *>(self)->bootBeat(); }, this);
    if (bootBeatCall) thread_call_enter(bootBeatCall);
    return true;
}

// Bring-up ladder of a board without write_ok. `key` is "ladder33" (RX 7600, docs/NAVI33_LADDER.md, where the rungs have run) or "ladder32" (RX 7700 XT, docs/NAVI32_7700XT_LADDER.md, rungs 1 to 4 have run):
// it names the boot-arg, the result property and the trace steps. On the RX 7700 XT the die, the firmware and the register tables are those of the RX 7800 XT and the card is also the boot display,
// which keeps showing the firmware's picture: rungs 1 to 4 touch no display block, and rung 5 (Navi 32 only) looks at the lit
// pipe the way the takeover would, reads the EDID over AUX or DDC, and leaves the picture alone.
// First rung of the RX 7600 (Navi 33) bring-up, opt-in with rednavi_ladder33=1 on top of the stage boot-args (rednavi_psp_load, rednavi_psp_ring, rednavi_psp_cmd, rednavi_psp_toc,
// rednavi_psp_tmr=2, rednavi_smu_load, rednavi_smu). It is the start() sequence of the verified boards cut after the SMU: no DCN register is read or written (the display of the tester is on
// another GPU, so the display blocks of this card are gated and reading them hangs it), and no GC, SDMA, MES or compute stage runs. Every step is written to the NVRAM variable
// rednavi-trace first, so after a hang and a power cycle `nvram rednavi-trace` names the last step reached. It is the Navi 32 sequence with the row's
// TMR offset and the 13.0.7 firmware (docs/NAVI33_LADDER.md).
void RedNaviProbe::runLadder(uint32_t rung, const char *key) {
    auto step = [&](const char *what) { char t[64]; snprintf(t, sizeof(t), "%s: %s", key, what); trace(t); };
    auto result = [&](const char *what) { setProperty(key, what); };
    IOLog("RedNavi: %s, rung %u: %s\n", key, rung, rung == 5 ? "rung 4 and a look at the lit display pipe" : rung == 4 ? "PSP, SMU, GC firmware, GFXHUB, SDMA0, the graphics and compute ring tests and the MES" : rung == 3 ? "PSP, SMU, GC firmware, GFXHUB and an SDMA0 write test" : rung == 2 ? "PSP, SMU, GC firmware and RLC autoload" : "PSP and SMU only");
    result(rung == 5 ? "rung5-start" : rung == 4 ? "rung4-start" : rung == 3 ? "rung3-start" : rung == 2 ? "rung2-start" : "rung1-start");
    step("vbios");
    dumpVbios();
    step("mailbox-regs");
    dumpRegs(kRNMailboxRegs, sizeof(kRNMailboxRegs) / sizeof(kRNMailboxRegs[0]), "mailbox-regs");
    step("mmhub-regs");
    if (disc && rn_mmhub_is_302(static_cast<const uint8_t *>(disc->getBytesNoCopy()), disc->getLength()))
        dumpRegs(kRNMmhubRegs302, sizeof(kRNMmhubRegs302) / sizeof(kRNMmhubRegs302[0]), "mmhub-regs");
    else
        dumpRegs(kRNMmhubRegs, sizeof(kRNMmhubRegs) / sizeof(kRNMmhubRegs[0]), "mmhub-regs");
    step("smu-info-early");
    smuProbe("smu-info-early", false);
    step("psp chain");
    loadPspChain();
    step("psp ring");
    if (createPspRing()) {
        step("psp boot cfg");
        sendPspBootCfgGet();
        step("psp toc");
        sendPspLoadToc();
        step("psp tmr");
        sendPspSetupTmr();
        step("smu firmware");
        loadSmuFw();
        if (rung >= 2) {
            // Rung 2 (opt-in with rednavi_ladder33=2, rednavi_gc_load=1 and rednavi_smu_enable=1, a build with the gc_11_0_2 firmware headers): the GC firmware goes in through the PSP and
            // the RLC autoload is asked for, then the SMU features are enabled (the RLC boot waits for them on the 7800 XT) and the GC is only read: CP_STAT, RLC_RLCS_BOOTLOAD_STATUS, SDMA0_VERSION.
            // No SDMA, MES, ring or memory hub register is written. Not run on a Navi 33 yet.
            step("gc firmware");
            loadGcFw();
            step("smu messages");
            smuProbe("smu-info", true);
            step("gc status");
            OSDictionary *gs = OSDictionary::withCapacity(16);
            if (gs) { gcStatus(gs, "", 3000); setProperty("gc-status-late", gs); gs->release(); }
            result("rung2-done");
            if (rung >= 3) {
                // Rung 4 (rednavi_ladder33=4) is rung 3 with the later stages that sdmaTest() chains on their own boot-args: rednavi_gc_init, rednavi_gfx_test, rednavi_compute_test,
                // rednavi_gc_awake, rednavi_mes_clean and rednavi_mes_step=5 (the 7800 XT order). "ladder33-args" publishes what the kernel parsed of them, so a typo in a name shows up as unset.
                {
                    static const char *const an[] = {"sdma_test", "gc_init", "gfx_test", "compute_test", "gc_awake", "mes_clean", "mes_step", "mmhub", "mes_host", "gfx_queue"};
                    static const char *const bn[] = {"rednavi_sdma_test", "rednavi_gc_init", "rednavi_gfx_test", "rednavi_compute_test", "rednavi_gc_awake", "rednavi_mes_clean", "rednavi_mes_step", "rednavi_mmhub", "rednavi_mes_host", "rednavi_gfx_queue"};
                    uint32_t av[10];
                    for (int i = 0; i < 10; i++) { uint32_t x = 0; av[i] = bootArg(bn[i], &x, sizeof(x)) ? x : 0xffffffffu; }   // 0xffffffff: not set
                    char argsKey[24];
                    snprintf(argsKey, sizeof(argsKey), "%s-args", key);
                    rnPublish(this, argsKey, an, av, 10);
                }
                // Rung 3 (rednavi_ladder33=3 and rednavi_sdma_test=1): sdmaTest() as on the 7800 XT, without the MMHUB stage (rednavi_mmhub must stay unset: its register table is that of MMHUB 3.0.0,
                // the Navi 33 one is MMHUB 3.0.2, kRNMmhubRegs302): the GC memory hub (GFXHUB) is switched on with the 11.0.0 offsets, SDMA0 gets a ring in VRAM and writes a magic value that the CPU reads.
                // The device-local VRAM pool now ends 256 MB below the PSP TMR of the board (7.69 GB on the RX 7600).
                step("sdma test");
                sdmaTest();
                if (rung == 5) {
                    step("display registers");
                    dumpRegs(kRNDmcubRegs, sizeof(kRNDmcubRegs) / sizeof(kRNDmcubRegs[0]), "dmcub-regs");
                    dumpRegs(kRNHpdRegs, sizeof(kRNHpdRegs) / sizeof(kRNHpdRegs[0]), "hpd-regs");
                    step("display survey");
                    hdmiSurvey();
                    publishBootPipe();
                    step("display takeover check");
                    hdmiInherit(true);              // "hdmi-inherit": ok 1 when the takeover of the default boot would accept this pipe, else the step that refused it
                }
                if (rung == 4 && asic == &kRNAsicNavi33) { step("vcn"); vcnInit(); }   // the RX 7600's VCN 4.0.4 (rednavi_vcn); the RX 7700 XT ladder leaves the VCN alone
                result(getProperty("sdma-skip") ? "rung3-skipped: see sdma-skip" : getProperty("gfx-init-error") ? "stopped: see gfx-init-error" :
                       rung == 5 ? "rung5-done" : rung == 4 ? "rung4-done" : "rung3-done");
            }
        } else {
            step("smu messages");
            smuProbe("smu-info", true);
            result("rung1-done");
        }
    } else {
        result("rung1-stopped: no PSP ring");
    }
    // rednavi_gfx_cg=1 on the ladder: the clock gating sdmaTest() sets only after the graphics queue, which the ladder does not map. Without it the SMU reads an idle GC as 100 % busy
    // and holds the top clock: 208 W socket power on the RX 7700 XT at an idle desktop (rung 3, 2026-12-22). Last, so that no test runs with it on; only with the RLC up.
    uint32_t cg = 0;
    if (smuEnabled && !getProperty("gfx-cg") && bootArg("rednavi_gfx_cg", &cg, sizeof(cg)) && cg == 1) {
        step("gfx clock gating");
        if (rd((gpu.reg_offset[RN_GC_HWIP][0][1] + 0x4e82) * 4) & 0x80000000u) {   // regRLC_RLCS_BOOTLOAD_STATUS: boot complete
            uint32_t cv[5] = {};
            rn_gfx_clock_gating(&gpu, cv);
            static const char *const cn[] = {"cgtt_override", "cgcg_cgls_ctrl", "cp_int_cntl", "cp_int_cntl_ring0", "sdma1_f32_cntl"};
            rnPublish(this, "gfx-cg", cn, cv, 5);
        }
    }
    powerStart();   // from rung 2 on: "smu-power", with the temperatures, the clocks and the fan. Returns at once when the SMU features are off
    step("done");
}

void RedNaviProbe::stop(IOService *provider) {
    displayRemove();
    if (powerNote) { powerNote->remove(); powerNote = nullptr; }
    if (hpdTimer) {
        hpdTimer->disable();
        if (getWorkLoop()) getWorkLoop()->removeEventSource(hpdTimer);
        hpdTimer->cancelTimeout();
        hpdTimer->release();
        hpdTimer = nullptr;
    }
    headAuto.want = false;
    if (headCall) { thread_call_cancel_wait(headCall); thread_call_free(headCall); headCall = nullptr; }
    if (headObj) headObj->probe = nullptr;
    progressStop = true;
    if (progressCall) { thread_call_cancel_wait(progressCall); thread_call_cancel(progressCall); thread_call_free(progressCall); progressCall = nullptr; }
    if (bootBeatCall) { bootBeats = 36; thread_call_cancel_wait(bootBeatCall); }
    if (progressLock) IOLockLock(progressLock);
    OSSafeReleaseNULL(progressMap);
    OSSafeReleaseNULL(progressMd);
    if (progressLock) { IOLockUnlock(progressLock); IOLockFree(progressLock); progressLock = nullptr; }
    if (headNub1) {
        headNub1->terminate();
        if (pci) headNub1->detach(pci);
        headNub1->release();
        headNub1 = nullptr;
    }
    boostStop();
    powerStop();
    fanEnd();
    if (watchTimer) { watchTimer->cancelTimeout(); if (getWorkLoop()) getWorkLoop()->removeEventSource(watchTimer); watchTimer->release(); watchTimer = nullptr; }
    if (msiSrc) { msiSrc->disable(); if (getWorkLoop()) getWorkLoop()->removeEventSource(msiSrc); msiSrc->release(); msiSrc = nullptr; }
    if (modeLock) { IOLockFree(modeLock); modeLock = nullptr; }
    if (smuLock) { IOLockFree(smuLock); smuLock = nullptr; }
    rn_compute_lock_free();
    if (disc) { disc->release(); disc = nullptr; }
    if (vbiosCopy) { vbiosCopy->release(); vbiosCopy = nullptr; }
    for (uint32_t i = 0; bos && i < boCount; i++) {
        if (bos[i].dma) { bos[i].dma->complete(); bos[i].dma->clearMemoryDescriptor(); bos[i].dma->release(); }
        if (bos[i].md) bos[i].md->release();
        if (bos[i].umd) { bos[i].umd->complete(); bos[i].umd->release(); }
        if (bos[i].vmd) bos[i].vmd->release();
        if (bos[i].bus) IOFree(bos[i].bus, sizeof(uint64_t) * (bos[i].size / 4096));
    }
    boCount = 0;
    VramPool *const pools[] = {&devPool, &visPool};
    for (VramPool *p : pools) { if (p->seg) IOFree(p->seg, sizeof(VramPool::Seg) * VramPool::kMax); *p = {}; }
    if (bos) { IOFree(bos, sizeof(RNBo) * kBoCap); bos = nullptr; }
    if (boLock) { IOLockFree(boLock); boLock = nullptr; }
    if (vmPtLock) { IOLockFree(vmPtLock); vmPtLock = nullptr; }
    if (queueLock) { IOLockFree(queueLock); queueLock = nullptr; }
    if (doorbellKeep) { rn_set_doorbell(nullptr, 0); doorbellKeep->release(); doorbellKeep = nullptr; }
    if (hostDma) { hostDma->complete(); hostDma->clearMemoryDescriptor(); hostDma->release(); hostDma = nullptr; }
    if (hostBuf) { hostBuf->release(); hostBuf = nullptr; }
    if (regs) { regs->release(); regs = nullptr; }
    IOService::stop(provider);
}
