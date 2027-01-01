// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Navi 32 profile data. Keep ASIC-specific board, replay, DRM snapshot, firmware
// and register provenance out of the generic discovery/lookup implementation.
#include "asic.h"
#include "dcn_replay.h"
#include "dcn_replay_navi32_747e_7700xt.h"
#include "linux_info_navi32.h"
#include "linux_info_rx7700xt.h"

// Verified on the RX 7800 XT (docs/TEST_MACHINES.md). The RX 7700 XT is the same die and reports the same PCI device ID; it has 12 GB, which tells the two
// apart (rn_asic_lookup). All rungs of its ladder have passed on macOS (docs/NAVI32_7700XT_LADDER.md), so its
// write_ok is 1 and it starts like the RX 7800 XT. The start hung on one tester's board on 2026-12-23, so this board
// waited 30 s (accel2_delay_s) until the same board started 10 times out of 10 without the wait on 2027-01-01.
static const struct rn_asic_board kNavi32Boards[] = {
    // VBIOS path: DisplayPort on UNIPHY2 (transmitter E, phy id 4), HPD pin 5, AUX 4, 4 lanes. The second DisplayPort path is
    // UNIPHY (transmitter A, phy id 0), HPD pin 4, AUX 3, DIG 0, as in the Linux hot-plug trace of this card.
    {0x747E, "AMD Radeon RX 7800 XT", 16384, kRNReplay, sizeof(kRNReplay) / sizeof(kRNReplay[0]), {4, 4, 5, 19, 4, 4}, 15872, 1, {3, 0, 4, 19, 4, 0},
     nullptr, 0, {{1, 1, 2}, {3, 3, 0}}},
    // HDMI from its VBIOS display objects (docs/DC_PLAN.md) and what the firmware does when it lights them (seen on hardware): HDMI-A-3 is UNIPHY B, stream encoder 1, HPD2; HDMI-A-4 is
    // UNIPHY D, stream encoder 3, HPD0. On the RX 7700 XT the object table gives UNIPHY E with HPD pin 5 and UNIPHY D with HPD pin 1; the stream encoder (the PHY's number) is assumed.
    // Nominal 12 GB (the Linux log says 12272M, the register 16 MB under the nominal size like on the 7800 XT). The TMR offset is from the Linux log of the board ("reserve 0xa700000 from 0x82e0000000").
    // The replay table is the whole pipe (test pattern and linear plane) of the 1920x1080 at 60 Hz capture with the monitor's own EDID, made with tools/gen_dcn_replay.py --dig 0; its hubbub
    // registers come from a second boot of the same setup. DisplayPort paths from the VBIOS object table (vbios_objects.txt): DP-1 is UNIPHY (transmitter A, phy id 0), HPD pin 4, DDC 0x93 (AUX 3), DIG 0
    // in the capture, the same as the second DisplayPort path of the RX 7800 XT; DP-2 is the second UNIPHY (transmitter B, phy id 1), HPD pin 3, DDC 0x92 (AUX 2), DIG 1. On macOS DP-1 was recognised as in this row (rung 5); DP-2 and HDMI are unverified.
    {0x747E, "AMD Radeon RX 7700 XT", 12288, kRNReplay_navi32_747e_7700xt, sizeof(kRNReplay_navi32_747e_7700xt) / sizeof(kRNReplay_navi32_747e_7700xt[0]), {3, 0, 4, 19, 4, 0}, 11776, 1, {2, 1, 3, 19, 4, 1},
     kRNLinuxDevInfo_rx7700xt, sizeof(kRNLinuxDevInfo_rx7700xt), {{4, 4, 4}, {3, 3, 0}}},
    {0, nullptr, 0, nullptr, 0, {0, 0, 0, 0, 0, 0}, 0, 0},
};

extern const struct rn_asic kRNAsicNavi32 = {
        "Navi 32",
        {11, 0, 3}, {3, 2, 0}, {13, 0, 10}, {13, 0, 10}, {6, 0, 3},
        kNavi32Boards,
        &kRNLinuxInfo_navi32,
        "psp_13_0_10_sos.bin smu_13_0_10.bin dcn_3_2_0_dmcub.bin gc_11_0_3_pfp.bin gc_11_0_3_me.bin gc_11_0_3_mec.bin "
        "gc_11_0_3_rlc.bin gc_11_0_3_imu.bin gc_11_0_3_mes_2.bin gc_11_0_3_mes1.bin sdma_6_0_3.bin",
        "gc_regs.h (gc_11_0_3) mmhub_regs.h (mmhub_3_0_0) osssys_regs.h (osssys_6_0_0) nbio_regs.h (nbio_4_3_0) dcn_reglist.h (dcn_3_2_0)",
        "linux_info_navi32.h",
        "dcn_replay.h (docs/logs/linux-reference/dcn_pipe_linux.txt, 1920x1080 at 60 Hz on DP)",
        RN_CP_INIT_LEGACY,
        0,
        0,
};
