#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

# The collect.sh of a release folder (scripts/package_release.sh): after a boot with RedNavi it writes one zip with what is needed to judge the result. It changes nothing.
#   sh collect.sh              report, then two small GPU tests (macOS asks for the password)
#   sh collect.sh --no-test    report only: use this after a boot that went wrong, or with rednavi_safe=1
# Left out on purpose: the VBIOS image (vendor firmware), the EDID and the serial numbers.
set -u
cd "$(dirname "$0")" || exit 1
TEST=1
case "${1:-}" in "") ;; --no-test) TEST=0 ;; *) echo "usage: sh $0 [--no-test]"; exit 2 ;; esac
[ "$(id -u)" != 0 ] || { echo "run it without sudo: sh $0"; exit 1; }
NAME="rednavi-report-$(date +%Y%m%d-%H%M%S)"
TMP=$(mktemp -d /tmp/rednavi.XXXXXX) || exit 1
W="$TMP/$NAME"; OUT="$HOME/$NAME.zip"
mkdir "$W"
clean() { grep -viE '"vbios[^"]*" = |edid|serial|DisplayAttributes|IODisplayPrefsKey|UUID'; }

{
    sw_vers; sysctl -n hw.model machdep.cpu.brand_string kern.bootargs
    csrutil status
    # Every rednavi-trace* variable the kexts leave in NVRAM (-accel, -dmcub, -modeset, -gpu, -beat and the -prev copy of each), so a new one is never missed.
    echo "== NVRAM traces"; t=$(nvram -p 2>&1 | grep -a '^rednavi-trace' | sort); echo "${t:-no rednavi-trace variable in NVRAM}"
    echo "== kexts"; kmutil showloaded --list-only 2>/dev/null | grep -i rednavi
    for f in /Library/Extensions/RedNavi*.kext/Contents/MacOS/* /Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/MacOS/* /Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/*.dylib \
        /Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/rt.bundle/Contents/MacOS/* /Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/rt.bundle/Contents/Resources/vk/*.dylib; do
        [ -f "$f" ] || continue
        codesign -v "$f" 2>/dev/null && s=signed || s="NOT SIGNED"
        echo "$(md5 -q "$f") $s $f"
    done
    echo "== switches"; ls -l /Users/Shared/ 2>&1 | grep rednavi
    ls -l /Library/GPUBundles 2>&1 | grep rednavi-rt; ls -l /private/var/tmp 2>&1 | grep rednavi-rt       # which plug-in, and how many starts of the window server failed (loader.c)
    echo "== displays"; system_profiler SPDisplaysDataType 2>/dev/null | clean
} > "$W/system.txt" 2>&1
ioreg -rn RedNaviProbe -l -x -w 0 2>/dev/null | clean > "$W/probe.txt"
ioreg -rc IOFramebuffer -l -x -w 0 2>/dev/null | clean > "$W/framebuffer.txt"
ioreg -rc IOAccelerator -l -x -w 0 2>/dev/null | clean > "$W/accelerator.txt"
# Logs and crash reports from before this version was installed would mislead: only what is newer than the installed plug-in, or of the last two days without one.
P=/Library/GPUBundles/RedNaviMTLDriver.bundle
if [ -d "$P" ]; then SINCE="-newer $P"; else SINCE="-mtime -2"; fi
# shellcheck disable=SC2086
for f in $(find /private/tmp /private/var/tmp -maxdepth 1 -name 'rednavi-metal-*.log' $SINCE 2>/dev/null); do [ -r "$f" ] && tail -c 2000000 "$f" > "$W/$(basename "$f")"; done
# Panics and WindowServer crashes.
# shellcheck disable=SC2086
find /Library/Logs/DiagnosticReports "$HOME/Library/Logs/DiagnosticReports" -type f $SINCE \( -name '[!.]*.panic' -o -name 'WindowServer*.ips' \) 2>/dev/null |
    while read -r f; do cp -X "$f" "$W/" 2>/dev/null; done

# The report is packed before the tests run, and again after them: a test that hangs the machine must not cost the report.
pack() { rm -f "$OUT"; (cd "$TMP" && ditto -c -k --norsrc --noextattr --keepParent "$NAME" "$OUT"); sync; }
pack
if [ $TEST = 1 ] && [ -x ./rn_test ] && [ -s "$W/probe.txt" ]; then
    xattr -c ./rn_test ./mtl_probe 2>/dev/null      # a downloaded program carries the quarantine attribute
    echo "The GPU tests need administrator rights: macOS asks for your password."
    for t in "" vm info gfx; do
        echo "== rn_test $t" >> "$W/tests.txt"
        # shellcheck disable=SC2086
        sudo ./rn_test $t >> "$W/tests.txt" 2>&1 || echo "exit status $?" >> "$W/tests.txt"
    done
    [ -x ./mtl_probe ] && { echo "== mtl_probe" >> "$W/tests.txt"; ./mtl_probe >> "$W/tests.txt" 2>&1 || echo "exit status $?" >> "$W/tests.txt"; }
    pack
    grep -E '^== |PASS|FAIL|exit status' "$W/tests.txt"
fi
grep -oE '"(model|rednavi-defaults|rednavi-defaults-why|firmware-navi3[23]|dmub-skip|vcn-ready|scanout-layout)" = .*' "$W/probe.txt" || echo "No RedNaviProbe: OpenCore did not load RedNavi.kext"
rm -rf "$TMP"
echo "Send this file: $OUT"
