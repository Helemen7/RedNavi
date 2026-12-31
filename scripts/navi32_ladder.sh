#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# One script for the RX 7700 XT ladder (docs/NAVI32_7700XT_LADDER.md).
#   sh scripts/navi32_ladder.sh build        fetch the firmware, generate the headers, build the kext
#   sh scripts/navi32_ladder.sh args N       print the boot-args of rung N (1 to 5)
#   sh scripts/navi32_ladder.sh collect N    after booting rung N: write rednavi-rungN.txt to send back
# It changes nothing on the machine: installing the kext and the boot-args in the OpenCore folder is done by hand.
set -eu
cd "$(dirname "$0")/.."
# The linux-firmware tag whose files are those the RX 7800 XT runs with. Newer ones exist and have not been tried here.
FW_REF=${FW_REF:-20260309}
FW_DIR=build/fw32-$FW_REF
FW_URL="https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$FW_REF/amdgpu"
FILES="psp_13_0_10_sos.bin smu_13_0_10.bin gc_11_0_3_pfp.bin gc_11_0_3_me.bin gc_11_0_3_mec.bin gc_11_0_3_rlc.bin gc_11_0_3_imu.bin gc_11_0_3_mes_2.bin gc_11_0_3_mes1.bin sdma_6_0_3.bin"

usage() { sed -n '3,7s/^# *//p' "$0"; exit 1; }
rung() { case "${1:-}" in 1|2|3|4|5) ;; *) usage ;; esac; }

args() {
    a="rednavi_ladder32=$1 rednavi_psp_load=1 rednavi_psp_ring=1 rednavi_psp_cmd=1 rednavi_psp_toc=1 rednavi_psp_tmr=2 rednavi_smu_load=1 rednavi_smu=1"
    [ "$1" -lt 2 ] || a="$a rednavi_smu_enable=1 rednavi_gc_load=1 rednavi_gfx_cg=1"
    [ "$1" -lt 3 ] || a="$a rednavi_sdma_test=1"
    [ "$1" -lt 4 ] || a="$a rednavi_gc_init=1 rednavi_gfx_test=1 rednavi_compute_test=1 rednavi_gc_awake=1 rednavi_doorbell_test=1 rednavi_doorbell_s2a=1 rednavi_mes_clean=1 rednavi_mes_step=5"
    [ "$1" -lt 5 ] || a="$a rednavi_mmhub=1 rednavi_gfx_queue=1 rednavi_dp_switch=3"
    echo "$a"
}

case "${1:-}" in
build)
    # The firmware stays in build/ (git-ignored): it is AMD's, under LICENSE.amdgpu, and is not part of this repository.
    mkdir -p "$FW_DIR"
    for f in $FILES; do
        [ -s "$FW_DIR/$f" ] || { echo "fetching $f"; curl -fsSL --retry 5 --retry-delay 10 -o "$FW_DIR/$f.part" "$FW_URL/$f"; mv "$FW_DIR/$f.part" "$FW_DIR/$f"; }
    done
    python3 tools/gen_psp_fw_header.py "$FW_DIR/psp_13_0_10_sos.bin" RedNavi/psp_fw.h
    python3 tools/gen_smu_fw_header.py "$FW_DIR/smu_13_0_10.bin" RedNavi/smu_fw.h
    python3 tools/gen_gc_fw_header.py "$FW_DIR" RedNavi/gc_fw.h
    sh scripts/bootstrap.sh
    make DEBUG=1 build/Debug/RedNavi.kext
    echo "Kext: $PWD/build/Debug/RedNavi.kext"
    ;;
args)
    rung "${2:-}"
    args "$2"
    ;;
collect)
    rung "${2:-}"
    out="$PWD/rednavi-rung$2.txt"
    {
        echo "== rung $2, $(sw_vers -productVersion), $(date -u +%Y-%m-%dT%H:%MZ)"
        echo "== boot-args"; sysctl -n kern.bootargs
        echo "== trace"; nvram rednavi-trace 2>&1 || true; nvram rednavi-trace-prev 2>&1 || true
        # The VBIOS image is vendor firmware and an EDID carries the monitor's serial number: both stay out.
        echo "== probe"; ioreg -rn RedNaviProbe -l -x -w 0 | grep -viE '"[^"]*(vbios|edid)[^"]*" = ' || true
    } > "$out"
    if [ "$2" -ge 4 ]; then
        # The first shader: through the compute queue the MES mapped. The report above is on disk before it runs.
        sync
        mkdir -p build
        clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation tools/rn_test.c -o build/rn_test
        echo "rn_test needs administrator rights to open the GPU: macOS asks for your password"
        tests="none vm info"
        [ "$2" -lt 5 ] || tests="$tests gfx"
        for t in $tests; do
            [ "$t" != none ] || t=
            echo "== rn_test $t" >> "$out"
            sudo ./build/rn_test $t >> "$out" 2>&1 || echo "exit status $?" >> "$out"
        done
        grep -E '^== rn_test|PASS|FAIL|exit status' "$out" || true
    fi
    grep -E '"(model|write-stages|ladder32|smu-info|gc-load|gc-status-late|smu-power|gfx-cg|ladder32-args|sdma-skip|sdma-test|gfx-test|compute-test|compute-test-skip|mes-start|mes-skip|gfx-queue|hdmi-inherit)" = ' "$out" || echo "no RedNaviProbe result: the kext did not load"
    echo "Send this file: $out"
    ;;
*) usage ;;
esac
