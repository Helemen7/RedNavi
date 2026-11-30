// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Navi 31 profile data (RX 7900 XTX, GC 11.0.0). Local, experimental: the read-only probe matched this card on macOS (docs/logs/navi31/rx7900xtx-macos,
// SAME in 61 blocks). The display path of the board (VBIOS display object table of the tester's card: DisplayPort on UNIPHY2 / transmitter E, HPD pin 5,
// DDC/AUX 4) is the one the RX 7800 XT row drives, and DCN 3.2.0, MMHUB 3.0.0, NBIO 4.3.0 and OSSSYS 6.0.0 are the Navi 32 versions, so the display stages use the
// Navi 32 replay table and register offsets. What differs: PSP/SMU 13.0.0 (psp_13_0_0_sos.bin, a build with RN_FW_ASIC "Navi 31"), 24 GB of VRAM and the TMR offset.
// write_ok is 1 so the opt-in rednavi_* stages can be tried one at a time; none of them has been verified on a Navi 31.
#include "asic.h"
#include "dcn_replay.h"
#include "linux_info_navi31.h"

static const struct rn_asic_board kNavi31Boards[] = {
    // TMR: "reserve 0x1300000 from 0x85fc000000 for PSP TMR" in docs/logs/navi31/amdgpu_boot.log (another RX 7900 XTX, 24560M of VRAM): VRAM offset 0x5fc000000 = 24512 MB.
    {0x744C, "AMD Radeon RX 7900 XTX", 24576, kRNReplay, sizeof(kRNReplay) / sizeof(kRNReplay[0]), {4, 4, 5, 19, 4, 4}, 24512, 1},
    {0, nullptr, 0, nullptr, 0, {0, 0, 0, 0, 0, 0}, 0, 0},
};

extern const struct rn_asic kRNAsicNavi31 = {
        "Navi 31",
        {11, 0, 0}, {3, 2, 0}, {13, 0, 0}, {13, 0, 0}, {6, 0, 0},
        kNavi31Boards,
        &kRNLinuxInfo_navi31,
        "psp_13_0_0_sos.bin dcn_3_2_0_dmcub.bin",
        "gc_regs.h (gc_11_0_0 alt table) mmhub_regs.h (mmhub_3_0_0) osssys_regs.h (osssys_6_0_0) nbio_regs.h (nbio_4_3_0) dcn_reglist.h (dcn_3_2_0)",
        "none",
        "dcn_replay.h (the RX 7800 XT capture, same DCN 3.2.0 and the same DIG4 / UNIPHY2 path)",
};
