#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7
#
# Runs the runtime plug-in's tests on a Mac without the card, over Mesa's lavapipe (Vulkan on the CPU). It tells whether the plug-in is right, not how it does on RADV.
# Use: scripts/test_lavapipe.sh LVP_ICD.json [BUNDLE [TEST...]]
#   LVP_ICD.json  lavapipe's ICD file, as a Mesa build makes it: src/gallium/targets/lavapipe/lvp_devenv_icd.x86_64.json
#   BUNDLE        default build/Release/rt/RedNaviMTLDriver.bundle (make mtl-rt)
#   TEST          names in tools/ without .m; default: all below
# VULKAN_LIB names the folder of libvulkan.1.dylib (default /opt/local/lib).
set -eu
[ $# -ge 1 ] || { sed -n '6,11p' "$0"; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd)
icd=$1; shift
bundle=$root/build/Release/rt/RedNaviMTLDriver.bundle
[ $# -eq 0 ] || { bundle=$1; shift; }
[ $# -gt 0 ] || set -- rt_reflection_test rt_archive_test rt_compute_test rt_render_test rt_texture_test rt_surface_test rt_surface_writes_test rt_features_test linked_function_test function_table_test icb_test
out=$root/build/lavapipe
mkdir -p "$out"
cc="xcrun clang -arch x86_64 -mmacosx-version-min=14.0 -O2 -w -fobjc-arc"
$cc -dynamiclib -framework Foundation -framework Metal -framework IOKit "$root/tools/rt_lavapipe.m" -o "$out/rt_lavapipe.dylib"
export VK_DRIVER_FILES="$icd" RN_RT_VK= RN_METAL_COMPUTE=1 RN_BUNDLE="$bundle"
failed=0
for t in "$@"; do
    $cc -framework Foundation -framework Metal -framework IOSurface -framework CoreGraphics -framework CoreImage -framework QuartzCore -framework MetalPerformanceShaders -framework OpenGL \
        "$root/tools/$t.m" -o "$out/$t"
    lib=
    if [ -f "$root/tools/$t.metal" ]; then lib=$out/$t.metallib; xcrun -sdk macosx metal -mmacosx-version-min=14.0 -o "$lib" "$root/tools/$t.metal"; fi
    # Set on the program's own command line: the system's programs, env among them, drop DYLD_ variables.
    if DYLD_FALLBACK_LIBRARY_PATH="${VULKAN_LIB:-/opt/local/lib}" DYLD_INSERT_LIBRARIES="$out/rt_lavapipe.dylib" "$out/$t" $lib > "$out/$t.txt" 2>&1; then
        echo "$t: ok"
    else
        echo "$t: failed ($out/$t.txt)"; failed=1
    fi
done
exit $failed
