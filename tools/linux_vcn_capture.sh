#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7 and RedNavi contributors
#
# Run on Linux with the amdgpu driver on the RX 7800 XT. Records what the driver does with the VCN (video engine) so the macOS driver
# can be compared with it: the kernel's own IB test is run again (debugfs amdgpu_test_ib), then the unified ring of instance 0 (it still
# holds the packets of that test), the VCN registers the macOS driver programs (read while a video decodes, so the block is powered),
# the firmware versions and the kernel log lines of the VCN. It changes nothing on the card.
#
# usage: sudo bash linux_vcn_capture.sh [video file]
# With ffmpeg installed, a VA-API decode runs in the background during the register reads. Without a video file the script
# makes a short H.264 test clip with ffmpeg's software encoder first.
# The result is rn_vcn_<time>.tar.gz next to the script.

[ "$(id -u)" = 0 ] || { echo "Run it with sudo: sudo bash $0"; exit 1; }
HERE=$(cd "$(dirname "$0")" && pwd)
[ -d /sys/kernel/debug/dri ] || mount -t debugfs nodev /sys/kernel/debug 2>/dev/null
D=
for d in /sys/kernel/debug/dri/*/; do [ -e "$d/amdgpu_ring_vcn_unified_0" ] && { D=$d; break; }; done
[ -n "$D" ] || { echo "No amdgpu_ring_vcn_unified_0 in debugfs (Secure Boot lockdown?)."; exit 1; }
OUT=$(mktemp -d /tmp/rn_vcn.XXXXXX)

cat "$D/amdgpu_firmware_info" > "$OUT/firmware_info.txt" 2>&1
dmesg | grep -iE 'vcn|uvd|ib test|ring .* test' > "$OUT/dmesg_vcn.txt"

# The kernel's IB tests of every ring, VCN included, then the ring as it is afterwards.
timeout 30 cat "$D/amdgpu_test_ib" > "$OUT/test_ib.txt" 2>&1
dmesg | tail -40 > "$OUT/dmesg_after_test_ib.txt"
cp "$D/amdgpu_ring_vcn_unified_0" "$OUT/ring_vcn_unified_0.bin" 2>/dev/null
[ -e "$D/amdgpu_ring_vcn_unified_1" ] && cp "$D/amdgpu_ring_vcn_unified_1" "$OUT/ring_vcn_unified_1.bin"

command -v vainfo >/dev/null && vainfo > "$OUT/vainfo.txt" 2>&1
VID=$1
if [ -z "$VID" ] && command -v ffmpeg >/dev/null; then
    VID=$OUT/test.mp4
    ffmpeg -nostdin -loglevel error -f lavfi -i testsrc2=size=1920x1080:rate=30 -t 10 -c:v libx264 -pix_fmt yuv420p "$VID" || VID=
fi
DEC=
if [ -n "$VID" ] && command -v ffmpeg >/dev/null; then
    ffmpeg -nostdin -loglevel error -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -stream_loop 20 -i "$VID" -f null - 2> "$OUT/ffmpeg_vaapi.txt" &
    DEC=$!
    sleep 2
fi

# VCN instance 0 registers (dword offsets from the VCN base 0x7E00, segment 1, as in RedNavi/kern_probe.cpp vcnInit), read through amdgpu_regs.
REGS="PGFSM_CONFIG:0x000 PGFSM_STATUS:0x001 POWER_STATUS:0x002 GFX10_ADDR_CONFIG:0x042 RB_ENABLE:0x085 RB_RPTR:0x0ac RB_WPTR:0x0ad
MASTINT_EN:0x0e1 RB_BASE_LO:0x0ea RB_BASE_HI:0x0eb RB_SIZE:0x0ec RB_ARB_CTRL:0x106 STATUS:0x143 SOFT_RESET:0x147
CACHE_OFFSET0:0x180 CACHE_SIZE0:0x181 CACHE_OFFSET1:0x182 CACHE_SIZE1:0x183 CACHE_OFFSET2:0x184 CACHE_SIZE2:0x185
NONCACHE_OFFSET0:0x192 NONCACHE_SIZE0:0x193 VCPU_CNTL:0x196 MPC_CNTL:0x1d4 MPC_SET_MUXA0:0x1d6 MPC_SET_MUXB0:0x1d8 MPC_SET_MUX:0x1da
NC0_BAR_LOW:0x240 NC0_BAR_HIGH:0x241 CACHE_BAR_LOW:0x244 CACHE_BAR_HIGH:0x245 CACHE1_BAR_LOW:0x270 CACHE1_BAR_HIGH:0x271
CACHE2_BAR_LOW:0x274 CACHE2_BAR_HIGH:0x275 LMI_CTRL2:0x2ae LMI_CTRL:0x2b0
CGC_GATE:0x0c1 CGC_CTRL:0x0c2 SUVD_CGC_GATE:0x0c4 SUVD_CGC_CTRL:0x0c6 RB_DB_CTRL:0x072"
# instance 0 at 0x7E00, instance 1 at 0x12000 (segment-1 bases from this card's discovery table)
for pass in 1 2 3; do
    for base in 0x7E00 0x12000; do
        for e in $REGS; do
            n=${e%%:*}; o=$(( base + ${e##*:} ))
            v=$(dd if="$D/amdgpu_regs" bs=4 skip=$o count=1 2>/dev/null | od -An -tx4 | tr -d ' ')
            echo "$pass $base $n 0x$v"
        done
    done
    sleep 1
done > "$OUT/vcn_regs.txt"
[ -n "$DEC" ] && kill $DEC 2>/dev/null
rm -f "$OUT/test.mp4"
cp "$D/amdgpu_ring_vcn_unified_0" "$OUT/ring_vcn_unified_0_after_decode.bin" 2>/dev/null

T=$HERE/rn_vcn_$(date +%Y%m%d_%H%M%S).tar.gz
tar -czf "$T" -C "$OUT" . && echo "Done: $T"
