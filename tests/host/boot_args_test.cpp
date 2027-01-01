// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Host tests for RedNavi/rn_boot_args.h. Run with `make test`.
#include <cstdio>
#include <map>
#include <string>
#include "rn_boot_args.h"

static std::map<std::string, uint32_t> given;      // the boot-args of the test
extern "C" int PE_parse_boot_argn(const char *name, void *value, int) {
    const auto it = given.find(name);
    if (it == given.end()) return 0;
    memcpy(value, &it->second, sizeof(uint32_t));
    return 1;
}

static int failures;
static void check(const char *what, bool ok) { if (!ok) { printf("FAIL %s\n", what); failures++; } }

int main() {
    uint32_t v = 77;
    check("a board without defaults leaves the value alone", !rn_boot_arg(RN_BOOT_NONE, "rednavi_psp_tmr", &v, sizeof(v)) && v == 77);
    check("a verified board takes the table", rn_boot_arg(RN_BOOT_NAVI32, "rednavi_psp_tmr", &v, sizeof(v)) && v == 2);
    v = 77;
    check("a name outside the table stays unset", !rn_boot_arg(RN_BOOT_NAVI32, "rednavi_dcn_dump_unsafe", &v, sizeof(v)) && v == 77);
    given["rednavi_dp_switch"] = 0;
    check("0 turns a default off", rn_boot_arg(RN_BOOT_NAVI32, "rednavi_dp_switch", &v, sizeof(v)) && v == 0);
    given["rednavi_ladder33"] = 4;
    check("an explicit boot-arg works without defaults", rn_boot_arg(RN_BOOT_NONE, "rednavi_ladder33", &v, sizeof(v)) && v == 4);
    given["rednavi_safe"] = 0;
    check("rednavi_safe=0 is not safe mode", rn_boot_arg(RN_BOOT_NAVI32, "rednavi_psp_load", &v, sizeof(v)) && v == 1);
    given["rednavi_safe"] = 1;
    given["rednavi_psp_load"] = 1;
    v = 77;
    check("safe mode ignores the defaults", !rn_boot_arg(RN_BOOT_NAVI32, "rednavi_fb", &v, sizeof(v)) && v == 77);
    check("safe mode ignores explicit boot-args", !rn_boot_arg(RN_BOOT_NAVI32, "rednavi_psp_load", &v, sizeof(v)) && v == 77);
    given.clear();
    char text[32] = "x";
    check("a string boot-arg has no default", !rn_boot_arg(RN_BOOT_NAVI32, "rednavi_mode", text, sizeof(text)) && text[0] == 'x');
    // The RX 7600 table
    check("a table this kext does not know gives nothing", !rn_boot_arg(static_cast<rn_boot_set>(3), "rednavi_psp_tmr", &v, sizeof(v)));
    check("RX 7600: the whole ladder", rn_boot_arg(RN_BOOT_NAVI33, "rednavi_ladder33", &v, sizeof(v)) && v == 4);
    check("RX 7600: ordered bring-up", rn_boot_arg(RN_BOOT_NAVI33, "rednavi_gop_ordered", &v, sizeof(v)) && v == 1);
    check("RX 7600: clock gating", rn_boot_arg(RN_BOOT_NAVI33, "rednavi_gfx_cg", &v, sizeof(v)) && v == 1);
    check("RX 7600: SMU readings", rn_boot_arg(RN_BOOT_NAVI33, "rednavi_power_watch", &v, sizeof(v)) && v == 1);
    check("RX 7600: video decoding", rn_boot_arg(RN_BOOT_NAVI33, "rednavi_vcn", &v, sizeof(v)) && v == 3);
    check("RX 7600: vblank interrupts only", rn_boot_arg(RN_BOOT_NAVI33, "rednavi_fb_exp", &v, sizeof(v)) && v == 16);
    v = 77;
    check("RX 7600: no rednavi_fb (it forces the legacy bring-up)", !rn_boot_arg(RN_BOOT_NAVI33, "rednavi_fb", &v, sizeof(v)) && v == 77);
    check("RX 7600: of rednavi_accel2_exp only the OpenGL renderer", rn_boot_arg(RN_BOOT_NAVI33, "rednavi_accel2_exp", &v, sizeof(v)) && v == 64);
    v = 77;
    check("RX 7600: no rednavi_mmhub", !rn_boot_arg(RN_BOOT_NAVI33, "rednavi_mmhub", &v, sizeof(v)) && v == 77);
    check("RX 7600: no defaults off the board", !rn_boot_arg(RN_BOOT_NONE, "rednavi_ladder33", &v, sizeof(v)) && v == 77);
    check("Navi 32: no ladder33", !rn_boot_arg(RN_BOOT_NAVI32, "rednavi_ladder33", &v, sizeof(v)) && v == 77);
    check("Navi 32: rednavi_fb", rn_boot_arg(RN_BOOT_NAVI32, "rednavi_fb", &v, sizeof(v)) && v == 1);
    check("Navi 32: rednavi_vm_fragments", rn_boot_arg(RN_BOOT_NAVI32, "rednavi_vm_fragments", &v, sizeof(v)) && v == 1);
    given["rednavi_vm_fragments"] = 0;
    check("Navi 32: rednavi_vm_fragments=0 turns it off", rn_boot_arg(RN_BOOT_NAVI32, "rednavi_vm_fragments", &v, sizeof(v)) && v == 0);
    given.clear();
    v = 77;
    check("RX 7600: rednavi_vm_fragments stays opt-in", !rn_boot_arg(RN_BOOT_NAVI33, "rednavi_vm_fragments", &v, sizeof(v)) && v == 77);
    for (const auto &a : kRNBootDefaultsNavi33)
        for (const auto &b : kRNBootDefaultsNavi33)
            if (&a != &b && !strcmp(a.name, b.name)) check(a.name, false);
    for (const auto &a : kRNBootDefaults)
        for (const auto &b : kRNBootDefaults)
            if (&a != &b && !strcmp(a.name, b.name)) check(a.name, false);
    printf(failures ? "boot_args_test: %d failure(s)\n" : "boot_args_test: ok\n", failures);
    return failures != 0;
}
