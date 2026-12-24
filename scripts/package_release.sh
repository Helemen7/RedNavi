#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

# Assembles the folder a release is made of (docs/INSTALL.md is written for it): the three kexts, the Metal plug-in with its libraries, install.sh, collect.sh and its tests, the docs and the licences.
#
# usage: scripts/package_release.sh PLUGIN OUTDIR
#   PLUGIN  a complete RedNaviMTLDriver.bundle, with RADV, the translator and their libraries in Contents/Resources/vk (scripts/package_metal_test.sh makes one)
#   OUTDIR  the folder to make (must not exist)
# The kexts are those of build/Release: run make first, with the firmware headers in RedNavi/. The licences come from LICENSES/, whose
# third-party/README.md must name every library in the plug-in. It also says which sources must be published next to the release.
set -e
[ $# = 2 ] || { sed -n '5,11p' "$0"; exit 2; }
PLUGIN=${1%/}; OUT=$2
ROOT=$(cd "$(dirname "$0")/.." && pwd)
B="$ROOT/build/Release"
fail() { echo "package_release: $*" >&2; exit 1; }
[ ! -e "$OUT" ] || fail "$OUT exists"
for k in RedNavi RedNaviFB RedNaviAccel2; do [ -d "$B/$k.kext" ] || fail "$B/$k.kext is not built (make)"; done
# Without its firmware the kext takes no defaults and stays read-only: useless as a release.
if LC_ALL=C grep -aqE 'built without [A-Za-z/]*(psp|smu|gc|dmub|vcn)_fw\.h' "$B/RedNavi.kext/Contents/MacOS/RedNavi"; then fail "RedNavi.kext was built without all the firmware headers"; fi
V="$PLUGIN/Contents/Resources/vk"
for f in libvulkan_radeon.dylib librn_air2spirv.dylib rn_icd.json libavcodec.62.dylib libavutil.60.dylib; do [ -f "$V/$f" ] || fail "$V/$f is missing"; done
if LC_ALL=C grep -aq 'built without FFmpeg LGPL headers' "$PLUGIN/Contents/MacOS/RedNaviMTLDriver"; then fail "the plug-in was built without video decoding (scripts/build_video_ffmpeg.sh, then make mtl)"; fi
# Every library goes out with its licence.
for f in "$V"/*.dylib; do
  [ -L "$f" ] || grep -qF "\`$(basename "$f")\`" "$ROOT/LICENSES/third-party/README.md" || fail "$(basename "$f") is not in LICENSES/third-party/README.md: add it with its licence"
done
# WindowServer refuses an unsigned library and one that needs a file of the build machine, and then aborts at every boot.
for f in "$V"/*.dylib; do
  codesign -v "$f" 2>/dev/null || fail "$f is not signed (codesign -f -s - FILE, then sign the bundle again)"
  if otool -L "$f" | tail -n +2 | grep -qE '^[[:space:]]*(/opt/local|/usr/local|/Users)/'; then fail "$f links libraries of the build machine"; fi
done

mkdir -p "$OUT/licenses"
for k in RedNavi RedNaviFB RedNaviAccel2; do cp -R "$B/$k.kext" "$OUT/"; done
cp -R "$PLUGIN" "$OUT/RedNaviMTLDriver.bundle"
cp "$ROOT/scripts/release_install.sh" "$OUT/install.sh"
cp "$ROOT/scripts/rn_install.sh" "$OUT/"
cp "$ROOT/scripts/release_collect.sh" "$OUT/collect.sh"
clang -O1 -arch x86_64 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation "$ROOT/tools/rn_test.c" -o "$OUT/rn_test"
[ ! -f "$B/mtl_probe" ] || cp "$B/mtl_probe" "$OUT/"
for f in "$OUT/rn_test" "$OUT/mtl_probe"; do [ ! -f "$f" ] || codesign -f -s - "$f" 2>/dev/null; done
cp "$ROOT/docs/INSTALL.md" "$ROOT/docs/BOOT_ARGS.md" "$OUT/"
cp "$ROOT/LICENSE" "$ROOT/NOTICE" "$OUT/licenses/"
cp -R "$ROOT/LICENSES/." "$OUT/licenses/"
xattr -cr "$OUT"
# Signed again here: in an iCloud folder the build's own ad hoc signing can fail on the attributes iCloud adds.
for k in RedNavi RedNaviFB RedNaviAccel2; do codesign -f -s - "$OUT/$k.kext" 2>/dev/null; done
for k in RedNavi.kext RedNaviFB.kext RedNaviAccel2.kext RedNaviMTLDriver.bundle; do codesign --verify --strict "$OUT/$k" || fail "$k is not validly signed"; done
echo "release folder: $OUT ($(cd "$ROOT" && git describe --always --dirty))"
echo "before publishing: put the sources of the LGPL libraries next to it (licenses/third-party/README.md)"
