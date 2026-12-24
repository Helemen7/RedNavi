#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

# Assembles the folder a release is made of (docs/INSTALL.md is written for it): the three kexts, the Metal plug-in with its libraries, install.sh, collect.sh and its tests, the docs and the licences.
#
# usage: scripts/package_release.sh [--card navi32|rx7600] [--build DIR] PLUGIN OUTDIR
#   --card  navi32 (default): RX 7800 XT and RX 7700 XT. rx7600: the experimental RX 7600 folder, with docs/INSTALL_RX7600.md, no DMCUB or VCN firmware and no video decoding
#   --build the folder with the kexts and mtl_probe, inside the source tree they were built from (default build/Release of this tree)
#   PLUGIN  a complete RedNaviMTLDriver.bundle, with RADV, the translator and their libraries in Contents/Resources/vk (scripts/package_metal_test.sh makes one)
#   OUTDIR  the folder to make (must not exist)
# Run make first, with the firmware headers. rn_test comes from the tree of --build, because it must match the user interface of its kext; the scripts and the licences are
# this tree's. The licences come from LICENSES/, whose third-party/README.md must name every library in the plug-in. It also says which sources must be published next to the release.
set -e
fail() { echo "package_release: $*" >&2; exit 1; }
usage() { sed -n '5,13p' "$0"; exit 2; }
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CARD=navi32; B="$ROOT/build/Release"
while :; do
  case "${1:-}" in
    --card) [ $# -ge 2 ] || usage; CARD=$2; shift 2 ;;
    --build) [ $# -ge 2 ] || usage; B=$(cd "$2" && pwd) || exit 1; shift 2 ;;
    *) break ;;
  esac
done
[ $# = 2 ] || usage
case "$CARD" in
  navi32) FW='psp|smu|gc|dmub|vcn'; GUIDE="$ROOT/docs/INSTALL.md"; VIDEO="libavcodec.62.dylib libavutil.60.dylib" ;;
  rx7600) FW='psp|smu|gc'; GUIDE="$ROOT/docs/INSTALL_RX7600.md"; VIDEO="" ;;
  *) fail "unknown card $CARD (navi32 or rx7600)" ;;
esac
PLUGIN=${1%/}; OUT=$2
SRC=$(git -C "$B" rev-parse --show-toplevel) || fail "$B is not inside a source tree"
[ -f "$SRC/tools/rn_test.c" ] || fail "$SRC is not a RedNavi tree"
if grep -q 'NOT CONFIRMED YET' "$GUIDE"; then fail "$GUIDE still has something marked NOT CONFIRMED YET"; fi
[ ! -e "$OUT" ] || fail "$OUT exists"
for k in RedNavi RedNaviFB RedNaviAccel2; do [ -d "$B/$k.kext" ] || fail "$B/$k.kext is not built (make)"; done
# Without its firmware the kext takes no defaults and stays read-only: useless as a release.
if LC_ALL=C grep -aqE "built without [A-Za-z/]*($FW)_fw\.h" "$B/RedNavi.kext/Contents/MacOS/RedNavi"; then fail "RedNavi.kext was built without all the firmware headers of $CARD ($FW)"; fi
V="$PLUGIN/Contents/Resources/vk"
for f in libvulkan_radeon.dylib librn_air2spirv.dylib rn_icd.json $VIDEO; do [ -f "$V/$f" ] || fail "$V/$f is missing"; done
if [ -n "$VIDEO" ] && LC_ALL=C grep -aq 'built without FFmpeg LGPL headers' "$PLUGIN/Contents/MacOS/RedNaviMTLDriver"; then fail "the plug-in was built without video decoding (scripts/build_video_ffmpeg.sh, then make mtl)"; fi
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
clang -O1 -arch x86_64 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation "$SRC/tools/rn_test.c" -o "$OUT/rn_test"
[ ! -f "$B/mtl_probe" ] || cp "$B/mtl_probe" "$OUT/"
for f in "$OUT/rn_test" "$OUT/mtl_probe"; do [ ! -f "$f" ] || codesign -f -s - "$f" 2>/dev/null; done
cp "$GUIDE" "$OUT/INSTALL.md"
[ "$CARD" != navi32 ] || cp "$ROOT/docs/BOOT_ARGS.md" "$OUT/"
cp "$ROOT/LICENSE" "$ROOT/NOTICE" "$OUT/licenses/"
cp -R "$ROOT/LICENSES/." "$OUT/licenses/"
# A tree from before the GPL carries its own licence and notices.
if ! cmp -s "$SRC/LICENSE" "$ROOT/LICENSE" || ! cmp -s "$SRC/NOTICE" "$ROOT/NOTICE"; then mkdir "$OUT/licenses/source-tree"; cp "$SRC/LICENSE" "$SRC/NOTICE" "$OUT/licenses/source-tree/"; fi
xattr -cr "$OUT"
# Signed again here: in an iCloud folder the build's own ad hoc signing can fail on the attributes iCloud adds.
for k in RedNavi RedNaviFB RedNaviAccel2; do codesign -f -s - "$OUT/$k.kext" 2>/dev/null; done
for k in RedNavi.kext RedNaviFB.kext RedNaviAccel2.kext RedNaviMTLDriver.bundle; do codesign --verify --strict "$OUT/$k" || fail "$k is not validly signed"; done
echo "release folder: $OUT ($CARD, built from $(git -C "$SRC" describe --always --dirty), packaged by $(git -C "$ROOT" describe --always --dirty))"
echo "before publishing: put the sources of the LGPL libraries next to it (licenses/third-party/README.md)"
