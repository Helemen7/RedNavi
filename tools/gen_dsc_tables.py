#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors

"""Calculate the DSC registers and picture parameter sets of RedNavi/rn_dsc_tables.h with the code of the Linux driver.

The rate control of Display Stream Compression uses floating point, which the kext does not. This script takes the functions
from a Linux source tree the user has (amdgpu and drm_dsc_helper.c, both MIT), compiles them on the host in a temporary
directory with stand-ins for the kernel headers, and prints the numbers. Nothing of the tree is copied into the repository. DSC 1.2, RGB, block
prediction, DSC engine 0 of DCN 3.2.

    python3 tools/gen_dsc_tables.py <linux tree, v6.12> > RedNavi/rn_dsc_tables.h
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

# width, height, slices across, slices down, bits per colour, bits per pixel * 16, line buffer bits of the monitor
MODES = [(3440, 1440, 4, 12, 10, 256, 13), (3440, 1440, 4, 12, 8, 256, 13)]

DC = "drivers/gpu/drm/amd/display/dc/"
FILES = {name: DC + path for name, path in {
    "dsc.c": "dsc/dcn20/dcn20_dsc.c", "dsc.h": "dsc/dcn20/dcn20_dsc.h", "rc_calc.c": "dsc/rc_calc.c", "rc_calc.h": "dsc/rc_calc.h",
    "rc_calc_dpi.c": "dsc/rc_calc_dpi.c", "dscc_types.h": "dsc/dscc_types.h", "rc_calc_fpu.c": "dml/dsc/rc_calc_fpu.c",
    "dml/dsc/rc_calc_fpu.h": "dml/dsc/rc_calc_fpu.h", "qp_tables.h": "dml/dsc/qp_tables.h"}.items()}
FILES |= {"helper.c": "drivers/gpu/drm/display/drm_dsc_helper.c", "drm/display/drm_dsc.h": "include/drm/display/drm_dsc.h",
          "dcn_3_2_0_offset.h": "drivers/gpu/drm/amd/include/asic_reg/dcn/dcn_3_2_0_offset.h",
          "dcn_3_2_0_sh_mask.h": "drivers/gpu/drm/amd/include/asic_reg/dcn/dcn_3_2_0_sh_mask.h"}

OS_TYPES = r"""
#pragma once
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
typedef uint16_t __be16; typedef uint8_t __u8;
#define __packed __attribute__((packed))
#define EXPORT_SYMBOL(x)
#define cpu_to_be16(x) htons(x)
#define div_u64(a, b) ((uint64_t)(a) / (b))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUILD_BUG_ON(x) _Static_assert(!(x), "size")
#define BIT(n) (1u << (n))
#define WARN_ON_ONCE(x) (x)
#define WARN_ON(x) (x)
#define ASSERT(x) assert(x)
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define swap(a, b) do { __typeof__(a) t_ = (a); (a) = (b); (b) = t_; } while (0)
#define DRM_DEBUG_KMS(...) fprintf(stderr, __VA_ARGS__)
#define dm_output_to_console(...) fprintf(stderr, __VA_ARGS__)
#define dm_error(...) do { fprintf(stderr, __VA_ARGS__); exit(9); } while (0)
#define dc_assert_fp_enabled()
#define DC_FP_START()
#define DC_FP_END()
#define CONFIG_DRM_AMD_DC_FP 1
struct drm_printer; struct drm_dp_aux;
"""
DP = '#pragma once\n#include "os_types.h"\nstruct dp_sdp_header { u8 HB0, HB1, HB2, HB3; } __packed;\n#define DP_SDP_PPS 0x10\n#define DP_SDP_PPS_HEADER_PAYLOAD_BYTES_MINUS_1 127\n'
HELPER = """#pragma once
#include <drm/display/drm_dsc.h>
void drm_dsc_pps_payload_pack(struct drm_dsc_picture_parameter_set *p, const struct drm_dsc_config *c);
int drm_dsc_compute_rc_parameters(struct drm_dsc_config *c);
"""
STUBS = {"os_types.h": OS_TYPES, "amdgpu_dm/dc_fpu.h": '#include "os_types.h"\n', "drm/display/drm_dp.h": DP, "drm/display/drm_dp_helper.h": DP,
         "drm/display/drm_dsc_helper.h": HELPER}

MAIN = r"""
static struct { unsigned offset; uint32_t value; } regs[64];
static int count;
static void emit(unsigned offset, uint32_t value) { regs[count].offset = offset; regs[count++].value = value; }
static uint32_t field(uint32_t mask, unsigned shift, int64_t v) {
    const uint32_t x = (uint32_t)v << shift;
    if ((x & ~mask) || ((x & mask) >> shift) != (uint32_t)v) { fprintf(stderr, "a value does not fit its field\n"); exit(1); }
    return x;
}
WRITE_REGISTERS
// dml32_dscceComputeDelay, dml32_dscComputeDelay and the clock domains of dml32_DSCDelayRequirement for 4:4:4, in pixels, without the blanking.
static unsigned engine_delay(unsigned bpc, double bpp, unsigned width, unsigned slices) {
    const unsigned x = (unsigned)(8192 / 2.0 / bpp + 0.5), d = bpc == 8 ? 81 : 89, ix = x + 45, wx = (width + 2) / 3, p = 3 * wx - width, l0 = ix / width, a = ix + p * l0;
    const unsigned ax = (a + 2) / 3 + d + 7, l = (ax + wx - 1) / wx, stall = ix % width == 0 && p != 0;
    return (l * wx * (slices - 1) + ax + stall + 22) * 3 + (2 + 3 + 12 + 2 + 7 + 1 + 2 + 1);
}
int main(int argc, char **argv) {
    if (argc != 8) return 1;
    const int w = atoi(argv[1]), h = atoi(argv[2]), across = atoi(argv[3]), down = atoi(argv[4]), bpc = atoi(argv[5]), bpp16 = atoi(argv[6]), line = atoi(argv[7]);
    struct dsc_reg_values r;
    struct rc_params rc;
    struct dsc_parameters p;
    struct drm_dsc_picture_parameter_set pps;
    memset(&rc, 0, sizeof(rc));
    memset(&p, 0, sizeof(p));
    if (w % across || h % down) return 2;
    dsc_init_reg_values(&r);                               // from here on as dsc_prepare_config does it
    r.pixel_format = DSC_PIXFMT_RGB;
    r.num_slices_h = across;
    r.num_slices_v = down;
    r.pps.dsc_version_minor = 2;
    r.pps.pic_width = w;
    r.pps.pic_height = h;
    r.pps.slice_width = w / across;
    r.pps.slice_height = h / down;
    r.pps.bits_per_component = bpc;
    r.pps.bits_per_pixel = bpp16;
    r.bpp_x32 = bpp16 << 1;
    r.pps.block_pred_enable = r.pps.convert_rgb = 1;
    r.pps.line_buf_depth = line;
    r.pps.native_422 = r.pps.native_420 = r.pps.simple_422 = 0;
    r.alternate_ich_encoding_en = 1;
    r.ich_reset_at_eol = across > 1 ? 0xF : 0;
    calc_rc_params(&rc, &r.pps);
    if (dscc_compute_dsc_parameters(&r.pps, &rc, &p)) return 3;
    dsc_update_from_dsc_parameters(&r, &p);
    write_registers(&r);
    drm_dsc_pps_payload_pack(&pps, &r.pps);
    if (count != 29 || sizeof(pps) != 128) return 4;
    printf("    // %dx%d, %d by %d slices of %dx%d, %d bits per colour, %g bits per pixel, line buffer %d bits; rate buffer %u bits\n    {%d, %d, %d, %d, %u, 0x%08xu,\n     {",
           w, h, across, down, r.pps.slice_width, r.pps.slice_height, bpc, bpp16 / 16.0, line, p.rc_buffer_model_size, w, h, bpc, r.pps.slice_width,
           engine_delay(bpc, bpp16 / 16.0, w / across, across), p.bytes_per_pixel);
    for (int i = 0; i < count; i++) printf("%s{0x%04x, 0x%08xu}", i ? i % 5 ? ", " : ",\n      " : "", regs[i].offset, regs[i].value);
    printf("},\n     {");
    for (int i = 0; i < 128; i++) printf("%s0x%02x", i ? i % 16 ? ", " : ",\n      " : "", ((const uint8_t *)&pps)[i]);
    printf("}},\n");
    return 0;
}
"""

HEADER = """// Generated by tools/gen_dsc_tables.py from the DSC code of Linux v6.12, do not edit.
// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors
//
// The calculation is that of the amdgpu driver and of drm_dsc_helper.c (Copyright Advanced Micro Devices, Inc. and Intel Corporation, MIT licence, see NOTICE).
#ifndef RN_DSC_TABLES_H
#define RN_DSC_TABLES_H

#include <stdint.h>

namespace rn_dsc {

struct Reg { uint16_t offset; uint32_t value; };                 // base index 2

struct Setup {
    uint16_t width, height;
    uint8_t bpc;
    uint16_t sliceWidth;
    uint16_t delay;              // pixels the engine holds back, without the blanking (dml32_dscceComputeDelay + dml32_dscComputeDelay)
    uint32_t bytesPerPixel;      // OPTC_BYTES_PER_PIXEL, 4.28
    Reg regs[29];                // DSC_DEBUG_CONTROL, DSCCIF_CONFIG0/1, DSCC_CONFIG0/1, DSCC_INTERRUPT_CONTROL_STATUS, DSCC_PPS_CONFIG0..22
    uint8_t pps[128];
};

static const Setup kSetups[] = {
"""


def function(source, name):
    m = re.search(r"^(?:static )?[\w ]+[ *]" + name + r"\([^;{]*\)\n\{.*?^\}\n", source, re.S | re.M)
    if not m:
        sys.exit(f"{name} not found: another version of Linux?")
    return m.group(0)


def arguments(text):
    out, depth, now = [], 0, ""
    for c in text:
        depth += (c in "([") - (c in ")]")
        if c == "," and not depth:
            out.append(now.strip())
            now = ""
        else:
            now += c
    return out + [now.strip()]


def register_write(m):
    a = arguments(m.group(1))
    block = "DSCCIF0" if a[0].startswith("DSCCIF") else "DSCC0" if a[0].startswith("DSCC_") else "DSC_TOP0"
    fields = [f"field({n}_MASK, {n}__SHIFT, {v})" for n, v in ((f"{block}_{a[0]}__{f.split('__')[-1]}", v) for f, v in zip(a[2::2], a[3::2]))]
    return f"emit(reg{block}_{a[0]}, {' | '.join(fields)});"


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    tree = Path(sys.argv[1])
    src = {name: (tree / path).read_text() for name, path in FILES.items()}
    writes = re.sub(r"/\*.*?\*/|//[^\n]*", "", function(src["dsc.c"], "dsc_write_to_registers"), flags=re.S)
    writes = re.sub(r"^static void dsc_write_to_registers\([^)]*\)", "static void write_registers(const struct dsc_reg_values *reg_vals)", writes)
    writes = writes.replace("struct dcn20_dsc *dsc20 = TO_DCN20_DSC(dsc);", "").replace("dsc20->dsc_mask->ICH_RESET_AT_END_OF_LINE == 0", "0")
    writes = re.sub(r"REG_SET(?:_\d+)?\((.*?)\);", register_write, writes, flags=re.S)
    parts = [re.search(p, src["dsc.h"], re.S | re.M).group(0) for p in (r"enum dsc_pixel_format \{.*?\};\n", r"struct dsc_reg_values \{.*?^\};\n")]
    program = "\n".join(['#include "os_types.h"', "#include <drm/display/drm_dsc_helper.h>", '#include "rc_calc.h"', '#include "dscc_types.h"', '#include "dcn_3_2_0_offset.h"',
                         '#include "dcn_3_2_0_sh_mask.h"', *parts, function(src["dsc.c"], "dsc_init_reg_values"), function(src["dsc.c"], "dsc_update_from_dsc_parameters"),
                         MAIN.replace("WRITE_REGISTERS", writes)])
    helper = "\n".join(['#include "os_types.h"', "#include <drm/display/drm_dsc_helper.h>", function(src["helper.c"], "drm_dsc_pps_payload_pack"),
                        *([function(src["helper.c"], "compute_offset")] if "compute_offset(" in src["helper.c"] else []), function(src["helper.c"], "drm_dsc_compute_rc_parameters")])
    with tempfile.TemporaryDirectory() as d:
        for name, text in {**src, **STUBS, "main.c": program, "part.c": helper}.items():
            f = Path(d) / name
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_text(text)
        c = ["main.c", "part.c", "rc_calc.c", "rc_calc_dpi.c", "rc_calc_fpu.c"]
        subprocess.run(["clang", "-std=gnu11", "-w", "-I.", "-Idml/dsc", "-o", "gen", *c, "-lm"], cwd=d, check=True)
        rows = [subprocess.run([str(Path(d) / "gen"), *map(str, m)], check=True, capture_output=True, text=True).stdout for m in MODES]
    print(HEADER + "".join(rows) + "};\n\n}\n\n#endif")


main()
