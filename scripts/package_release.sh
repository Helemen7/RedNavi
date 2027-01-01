#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

# Assembles the folder a release is made of (docs/INSTALL.md is written for it): the three kexts, the Metal plug-in with its libraries, install.sh, collect.sh and its tests, the docs
# and the licences. One folder serves the RX 7800 XT, the RX 7700 XT and the RX 7600: RedNavi.kext holds the firmware of both dies and picks by the card.
#
# usage: scripts/package_release.sh [--build DIR] PLUGIN OUTDIR
#   --build the folder with the kexts, inside the source tree they were built from (default build/Release of this tree)
#   PLUGIN  the RedNaviMTLDriver.bundle of `make mtl-both` with RN_RADV and RT_FFMPEG: the runtime plug-in, and the old one as the way back
#   OUTDIR  the folder to make (must not exist)
# Run make first, with the firmware headers of both dies (RN_FW_DIR and RN_FW33_DIR in the Makefile). rn_test comes from the tree of --build, because it must match the user interface
# of its kext; the scripts and the licences are this tree's. The licences come from LICENSES/, whose third-party/README.md must name every library in the plug-in. It also says which
# sources must be published next to the release (scripts/release_sources.sh).
set -e
fail() { echo "package_release: $*" >&2; exit 1; }
usage() { sed -n '5,15p' "$0"; exit 2; }
ROOT=$(cd "$(dirname "$0")/.." && pwd)
B="$ROOT/build/Release"
if [ "${1:-}" = --build ]; then [ $# -ge 2 ] || usage; B=$(cd "$2" && pwd) || exit 1; shift 2; fi
[ $# = 2 ] || usage
PLUGIN=${1%/}; OUT=$2
GUIDE="$ROOT/docs/INSTALL.md"
SRC=$(git -C "$B" rev-parse --show-toplevel) || fail "$B is not inside a source tree"
[ -f "$SRC/tools/rn_test.c" ] || fail "$SRC is not a RedNavi tree"
if grep -q 'NOT CONFIRMED YET' "$GUIDE"; then fail "$GUIDE still has something marked NOT CONFIRMED YET"; fi
[ ! -e "$OUT" ] || fail "$OUT exists"
for k in RedNavi RedNaviFB RedNaviAccel2; do [ -d "$B/$k.kext" ] || fail "$B/$k.kext is not built (make)"; done
# Without its firmware the kext takes no defaults and stays read-only on that card: useless as a release. The lines are RedNavi/firmware.cpp's.
for w in "Navi 32: psp smu gc vcn dmub." "Navi 33: psp smu gc vcn."; do
  LC_ALL=C grep -aqF "RedNavi firmware for $w" "$B/RedNavi.kext/Contents/MacOS/RedNavi" || fail "RedNavi.kext was not built with the firmware \"$w\""
done
RT="$PLUGIN/Contents/Resources/rt.bundle"
for f in "$PLUGIN/Contents/MacOS/RedNaviMTLDriver.old" "$RT/Contents/MacOS/RedNaviMTLDriver"; do [ -f "$f" ] || fail "$f is missing: PLUGIN is the bundle of make mtl-both"; done
V="$PLUGIN/Contents/Resources/vk"; RV="$RT/Contents/Resources/vk"
VIDEO="libavcodec.62.dylib libavutil.60.dylib"
for f in libvulkan_radeon.dylib librn_air2spirv.dylib rn_icd.json $VIDEO; do [ -f "$V/$f" ] || fail "$V/$f is missing"; done
for f in libvulkan_radeon.dylib librn_m2rt.dylib libvulkan.1.dylib $VIDEO; do [ -f "$RV/$f" ] || fail "$RV/$f is missing"; done
for f in "$PLUGIN/Contents/MacOS/RedNaviMTLDriver.old" "$RT/Contents/MacOS/RedNaviMTLDriver"; do
  if LC_ALL=C grep -aq 'built without FFmpeg LGPL headers' "$f"; then fail "$f was built without video decoding (scripts/build_video_ffmpeg.sh, then RN_FFMPEG_DIR)"; fi
done
# One Mesa in the package, so that one source is the source of both copies.
uuid() { otool -l "$1" | awk '/LC_UUID/ { u = 1 } u && $1 == "uuid" { print $2; exit }'; }
[ "$(uuid "$V/libvulkan_radeon.dylib")" = "$(uuid "$RV/libvulkan_radeon.dylib")" ] || fail "the two plug-ins hold different builds of libvulkan_radeon.dylib (make mtl-both with RN_RADV)"
for f in "$V"/*.dylib "$RV"/*.dylib; do
  [ ! -L "$f" ] || continue
  # Every library goes out with its licence.
  grep -qF "\`$(basename "$f")\`" "$ROOT/LICENSES/third-party/README.md" || fail "$(basename "$f") is not in LICENSES/third-party/README.md: add it with its licence"
  # WindowServer refuses an unsigned library and one that needs a file of the build machine, and then aborts at every boot.
  codesign -v "$f" 2>/dev/null || fail "$f is not signed (codesign -f -s - FILE, then sign the bundle again)"
  if otool -L "$f" | tail -n +2 | grep -qE '^[[:space:]]*(/opt/local|/usr/local|/Users)/'; then fail "$f links libraries of the build machine"; fi
done

mkdir -p "$OUT/licenses"
for k in RedNavi RedNaviFB RedNaviAccel2; do cp -R "$B/$k.kext" "$OUT/"; done
cp -R "$PLUGIN" "$OUT/RedNaviMTLDriver.bundle"
cp "$ROOT/scripts/release_install.sh" "$OUT/install.sh"
cp "$ROOT/scripts/rn_install.sh" "$OUT/"
cp "$ROOT/scripts/release_collect.sh" "$OUT/collect.sh"
clang -O1 -arch x86_64 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation "$SRC/tools/rn_test.c" -o "$OUT/rn_test"
clang -O1 -arch x86_64 -mmacosx-version-min=12 -framework Metal -framework Foundation "$SRC/RedNaviMTL/mtl_probe.m" -o "$OUT/mtl_probe"
for f in "$OUT/rn_test" "$OUT/mtl_probe"; do codesign -f -s - "$f" 2>/dev/null; done
cp "$GUIDE" "$ROOT/docs/BOOT_ARGS.md" "$OUT/"
cp "$ROOT/LICENSE" "$ROOT/NOTICE" "$OUT/licenses/"
cp -R "$ROOT/LICENSES/." "$OUT/licenses/"
xattr -cr "$OUT"
# Signed again here: in an iCloud folder the build's own ad hoc signing can fail on the attributes iCloud adds.
for k in RedNavi RedNaviFB RedNaviAccel2; do codesign -f -s - "$OUT/$k.kext" 2>/dev/null; done
for k in RedNavi.kext RedNaviFB.kext RedNaviAccel2.kext RedNaviMTLDriver.bundle; do codesign --verify --strict "$OUT/$k" || fail "$k is not validly signed"; done
echo "release folder: $OUT (built from $(git -C "$SRC" describe --always --dirty), packaged by $(git -C "$ROOT" describe --always --dirty))"
echo "before publishing: put the sources of the LGPL libraries next to it (scripts/release_sources.sh)"
