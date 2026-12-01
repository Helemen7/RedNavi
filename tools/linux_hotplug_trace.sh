#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
#
# Run on Linux with the amdgpu driver while moving a monitor cable between the card's connectors. Records every display register write
# (tracepoint amdgpu_dc_wreg), the commands sent to the display microcontroller (a kprobe on the DMUB queue function), the kernel log and
# the display state after each move. It changes nothing but tracing settings, which it restores. Run on an RX 7800 XT.
#
# usage: sudo bash linux_hotplug_trace.sh          one monitor moved between the connectors
#        sudo bash linux_hotplug_trace.sh dual     two monitors: the second one coming up, going away and moving
# The result is rn_hotplug_<single or dual>_<time>.tar.gz next to the script. It can contain monitor serial numbers (kernel log): do not publish it as is.

[ "$(id -u)" = 0 ] || { echo "Run it with sudo: sudo bash $0"; exit 1; }
HERE=$(cd "$(dirname "$0")" && pwd)
MODE=${1:-single}
[ "$MODE" = single ] || [ "$MODE" = dual ] || { echo "usage: sudo bash $0 [dual]"; exit 1; }
T=/sys/kernel/tracing
[ -d "$T/events" ] || mount -t tracefs nodev "$T" 2>/dev/null
[ -d "$T/events" ] || T=/sys/kernel/debug/tracing
[ -d /sys/kernel/debug/dri ] || mount -t debugfs nodev /sys/kernel/debug 2>/dev/null

CARD=
for c in /sys/class/drm/card[0-9] /sys/class/drm/card[0-9][0-9]; do
    [ "$(basename "$(readlink -f "$c/device/driver" 2>/dev/null)")" = amdgpu ] && { CARD=$(basename "$c"); break; }
done
[ -n "$CARD" ] || { echo "No card driven by amdgpu found."; exit 1; }
WREG=$(find "$T/events" -type d -name amdgpu_dc_wreg 2>/dev/null | head -1)
[ -n "$WREG" ] || { echo "No amdgpu_dc_wreg tracepoint (tracefs blocked, for example by Secure Boot lockdown?)."; exit 1; }

OUT=$(mktemp -d /tmp/rn_hotplug.XXXXXX)
LOG=$OUT/steps.txt
say() { printf '\n=== %s\n' "$*"; echo "$(date +%T.%N) $*" >> "$LOG"; echo "RN: $*" > "$T/trace_marker" 2>/dev/null; printf '\a'; }

status() { for s in /sys/class/drm/"$CARD"-*/status; do [ "$(cat "$s")" = connected ] && basename "$(dirname "$s")"; done | tr '\n' ' '; }

snapshot() {
    {
        echo "connected: $(status)"
        for d in /sys/kernel/debug/dri/*/; do
            [ -r "$d/amdgpu_dm_dtn_log" ] || continue
            echo "--- dtn log $d"; cat "$d/amdgpu_dm_dtn_log"
            echo "--- state $d"; cat "$d/state"
        done
    } > "$OUT/state_$1.txt" 2>&1
}

OLD_DEBUG=$(cat /sys/module/drm/parameters/debug)
OLD_SIZE=$(cat "$T/buffer_size_kb" | awk '{print $1}')
PIPE=
KMSG=
cleanup() {
    echo 0 > "$WREG/enable"
    [ -d "$T/events/kprobes" ] && echo 0 > "$T/events/kprobes/enable"
    echo > "$T/kprobe_events" 2>/dev/null
    [ -n "$PIPE" ] && kill "$PIPE" 2>/dev/null
    [ -n "$KMSG" ] && kill "$KMSG" 2>/dev/null
    echo "$OLD_DEBUG" > /sys/module/drm/parameters/debug
    echo "$OLD_SIZE" > "$T/buffer_size_kb"
}
trap cleanup EXIT INT TERM

{ uname -a; cat /proc/cmdline; echo "card: $CARD"; lspci -nn -d 1002: 2>/dev/null; ls -d /sys/class/drm/"$CARD"-*; } > "$OUT/system.txt" 2>&1

# The DMUB queue function has had two names; the second argument points to the 64-byte command.
echo > "$T/kprobe_events" 2>/dev/null
PROBES=0
for f in dmub_srv_cmd_queue dmub_srv_fb_cmd_queue; do
    grep -qw "$f" /proc/kallsyms || continue
    args=
    for i in 0 1 2 3 4 5 6 7; do args="$args q$i=+$((i * 8))(\$arg2):x64"; done
    echo "p:rn_$f $f$args" >> "$T/kprobe_events" 2>> "$LOG" && PROBES=$((PROBES + 1))
done
echo "DMUB command probes: $PROBES" | tee -a "$LOG"
[ "$PROBES" -gt 0 ] || grep -i "dmub.*cmd\|dmub_cmd" /proc/kallsyms > "$OUT/dmub_symbols.txt"

echo 65536 > "$T/buffer_size_kb"
echo > "$T/trace"
cat "$T/trace_pipe" > "$OUT/trace.txt" &
PIPE=$!
dmesg > "$OUT/dmesg_before.txt"
dmesg --follow-new > "$OUT/dmesg_during.txt" 2>/dev/null &
KMSG=$!
echo 0x1e > /sys/module/drm/parameters/debug
echo 1 > "$WREG/enable"
[ -d "$T/events/kprobes" ] && echo 1 > "$T/events/kprobes/enable"

if [ "$MODE" = dual ]; then
    steps=("plug the second monitor into DP-1" "unplug the second monitor" "plug the second monitor into DP-1 again"
        "move the second monitor to HDMI-2" "unplug the first monitor (HDMI-1), keep the second" "plug the first monitor back into HDMI-1"
        "move the second monitor to DP-2")
    printf '\nStart with only the first monitor connected, on the HDMI port you are using now (HDMI-1).'
else
    steps=("move the cable to HDMI-2" "move the cable back to HDMI-1" "move the monitor to DP-1 (DisplayPort cable)" "move the cable to DP-2"
        "move the monitor back to HDMI-1" "second monitor only: plug it into DP-1 and keep HDMI-1 (otherwise do nothing for 90 s)")
fi
cat <<'EOF'

Ports: call the HDMI port you are using now HDMI-1, the other one HDMI-2, the two DisplayPorts DP-1 and DP-2.
Do one step at a time. After each move the script beeps and prints the next one when the picture has had 15 seconds to settle.
If the screen stays black, wait 30 seconds and go on with the next step from this list:
EOF
for ((i = 0; i < ${#steps[@]}; i++)); do echo "  $((i + 1)). ${steps[i]}"; done

snapshot 0
sleep 5
n=0
for step in "${steps[@]}"; do
    n=$((n + 1))
    before=$(status)
    say "STEP $n: $step"
    limit=300
    [ "$MODE" = single ] && [ "$n" = 6 ] && limit=90
    # a change of the connected set that ends with at least one connector
    for ((i = 0; i < limit; i++)); do
        sleep 1
        now=$(status)
        [ -n "$now" ] && [ "$now" != "$before" ] && break
    done
    echo "step $n: before '$before' after '$(status)' waited ${i}s" >> "$LOG"
    sleep 15
    snapshot "$n"
    sync
done

say "done"
cleanup
trap - EXIT INT TERM
dmesg > "$OUT/dmesg_after.txt"
R="$HERE/rn_hotplug_${MODE}_$(date +%Y%m%d_%H%M%S).tar.gz"
tar -czf "$R" -C "$OUT" . && sync && echo "Saved: $R ($(du -h "$R" | cut -f1)). Register writes recorded: $(grep -c amdgpu_dc_wreg "$OUT/trace.txt")" || echo "Could not save next to the script; the files are in $OUT"
