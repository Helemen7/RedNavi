#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7
# Builds the plug-in with a checkout of the translator (rn-air2spirv, for example its branch bot/metal2vulkan) and runs the test programs with it on a machine with the card, over
# ssh. Nothing is installed there: only the test programs load the new plug-in. It uses the card for about two minutes.
# usage: scripts/test_metal2vulkan.sh TRANSLATOR [USER@]HOST      the variables of `make mtl-rt` (RN_RADV, RN_VULKAN_HEADERS, RN_FFMPEG_DIR, RT_FFMPEG) come from the environment; RN_SSH: options for ssh
set -euo pipefail
[ $# = 2 ] || { sed -n 's/^# usage/usage/p' "$0"; exit 1; }
[ -f "${RN_RADV:-}" ] || { echo "RN_RADV must name libvulkan_radeon.dylib of our Mesa build (docs/M5_MESA_BUILD.md)"; exit 1; }
translator=$(cd "$1" && pwd); host=$2; ssh="ssh ${RN_SSH:-}"
cd "$(dirname "$0")/.."
(cd "$translator/rn-m2rt" && cargo build --release --locked)
make mtl-rt RN_M2RT="$translator/rn-m2rt" | tail -1

out=build/rt_tests; rm -rf $out; mkdir -p $out
programs="rt_compute_test rt_render_test rt_texture_test rt_surface_test rt_surface_writes_test rt_features_test rt_protected_test icb_test function_table_test linked_function_test simd_test atomic_ops_test gl_probe rn_speed_bench rn_kill_draw"
for p in $programs; do
    clang -arch x86_64 -mmacosx-version-min=14.0 -O2 -w -fobjc-arc -framework Foundation -framework Metal -framework IOSurface -framework CoreGraphics -framework CoreImage -framework QuartzCore \
        -framework MetalPerformanceShaders -framework OpenGL tools/$p.m -o $out/$p
done
for p in rt_compute_test rt_render_test rt_texture_test; do xcrun metal -w -o $out/$p.metallib tools/$p.metal; done
clang -arch x86_64 -dynamiclib -fobjc-arc -framework Foundation tools/rt_redirect.m -o $out/rt_redirect.dylib
cp tools/rn_kill_test.sh $out/
cat > $out/run.sh <<'R'
#!/bin/bash
# Runs every test program with the plug-in next to this file. The last line says whether all passed.
cd "$(dirname "$0")"; bad=0; server=$(pgrep -x WindowServer)
export RN_BUNDLE=$PWD/RedNaviMTLDriver.bundle DYLD_INSERT_LIBRARIES=$PWD/rt_redirect.dylib
run() {
    local name=$1; shift
    perl -e 'alarm 240; exec @ARGV' "$@" > $name.txt 2>&1; local rc=$?
    grep -q "^redirected" $name.txt || rc="$rc, the plug-in under test was not loaded"
    if [ "$rc" = 0 ] && ! grep -qE "WRONG|FAIL " $name.txt; then echo "ok    $name: $(tail -1 $name.txt | cut -c1-120)"; else bad=$((bad + 1)); echo "WRONG $name (exit $rc)"; tail -5 $name.txt; fi
}
for p in compute render texture; do run $p ./rt_${p}_test rt_${p}_test.metallib; done
for p in rt_surface_test rt_surface_writes_test rt_features_test rt_protected_test icb_test function_table_test linked_function_test simd_test atomic_ops_test gl_probe rn_speed_bench; do run $p ./$p; done
missing=$(sed -nE '$s/^([0-9]+) not ok$/\1/p' rt_features_test.txt)      # what the plug-in does not support yet
[ "${missing:-0}" -le 9 ] || { bad=$((bad + 1)); echo "WRONG rt_features_test: $missing not ok, 9 on 2026-12-27"; }
grep -h "commit and wait" rn_speed_bench.txt
unset DYLD_INSERT_LIBRARIES
sed "s|\./rn_kill_draw|env DYLD_INSERT_LIBRARIES=$PWD/rt_redirect.dylib ./rn_kill_draw|" rn_kill_test.sh > kill.sh
sh kill.sh both 10 8 || bad=$((bad + 1))
[ "$(pgrep -x WindowServer)" = "$server" ] || { bad=$((bad + 1)); echo "WRONG WindowServer has restarted"; }
[ $bad = 0 ] && echo "ALL PASSED" || { echo "$bad FAILED"; exit 1; }
R
rsync -rlpc --delete -e "$ssh" $out/ build/Release/rt/RedNaviMTLDriver.bundle "$host:rednavi-rt-test/"
$ssh "$host" 'bash rednavi-rt-test/run.sh'
