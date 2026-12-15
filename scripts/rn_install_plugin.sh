#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors

# Replaces the executable of the installed Metal plug-in (/Library/GPUBundles/RedNaviMTLDriver.bundle) with a new build staged on the desktop and seals the bundle again (ad hoc). The RADV and
# translator libraries inside the bundle stay as they are. WindowServer must be restarted afterwards to load it (sudo killall -9 WindowServer).
# A new translator staged as /Users/Shared/rnstage/librn_air2spirv.dylib is put in the bundle's vk folder when it differs, and the translation caches are filled for it (rn_air_warm).
# usage (on the desktop): sudo sh /Users/Shared/rn_install_plugin.sh [/Users/Shared/rnstage/RedNaviMTLDriver.bin [/Users/Shared/rnstage/libvulkan_radeon.dylib]]
set -e
NEW=${1:-/Users/Shared/rnstage/RedNaviMTLDriver.bin}
B=/Library/GPUBundles/RedNaviMTLDriver.bundle
[ -f "$NEW" ] || { echo "$NEW not found"; exit 1; }
[ -d "$B" ] || { echo "$B is not installed (scripts/install_mtl_stub.sh installs the whole bundle)"; exit 1; }
cp "$NEW" "$B/Contents/MacOS/RedNaviMTLDriver"
chown root:wheel "$B/Contents/MacOS/RedNaviMTLDriver"
chmod 755 "$B/Contents/MacOS/RedNaviMTLDriver"
# A new RADV (zero-copy IOSurface textures need the bridge's RN_UC_BO_USERPTR import): staged next to the executable as /Users/Shared/rnstage/libvulkan_radeon.dylib, put in the bundle when it differs.
VKLIB=${2:-/Users/Shared/rnstage/libvulkan_radeon.dylib}
# A RADV straight from the Mesa build links MacPorts' libraries (/opt/local/lib/libz.1.dylib, ...), which the bundle does not carry: WindowServer then gets no Metal device and
# CoreDisplay aborts at every start (2026-11-21). Relink it first as scripts/package_metal_test.sh does (libz to /usr/lib, the others to @loader_path).
if [ -f "$VKLIB" ] && otool -L "$VKLIB" | tail -n +2 | grep -qE '/opt/local/|/Users/'; then
  echo "$VKLIB links libraries outside the bundle:"; otool -L "$VKLIB" | grep -E '/opt/local/|/Users/'; exit 1
fi
if [ -f "$VKLIB" ] && ! cmp -s "$VKLIB" "$B/Contents/Resources/vk/libvulkan_radeon.dylib"; then
  cp "$VKLIB" "$B/Contents/Resources/vk/libvulkan_radeon.dylib"
  chown root:wheel "$B/Contents/Resources/vk/libvulkan_radeon.dylib"
  chmod 755 "$B/Contents/Resources/vk/libvulkan_radeon.dylib"
  xattr -c "$B/Contents/Resources/vk/libvulkan_radeon.dylib"
  codesign -f -s - "$B/Contents/Resources/vk/libvulkan_radeon.dylib"
  echo "libvulkan_radeon.dylib replaced"
fi
TRLIB=/Users/Shared/rnstage/librn_air2spirv.dylib
if [ -f "$TRLIB" ] && ! cmp -s "$TRLIB" "$B/Contents/Resources/vk/librn_air2spirv.dylib"; then
  cp "$TRLIB" "$B/Contents/Resources/vk/librn_air2spirv.dylib"
  chown root:wheel "$B/Contents/Resources/vk/librn_air2spirv.dylib"
  chmod 755 "$B/Contents/Resources/vk/librn_air2spirv.dylib"
  xattr -c "$B/Contents/Resources/vk/librn_air2spirv.dylib"
  codesign -f -s - "$B/Contents/Resources/vk/librn_air2spirv.dylib"
  echo "librn_air2spirv.dylib replaced"
  WARM=1
fi
# The cache warmer (make build/Release/rn_air_warm), staged as /Users/Shared/rnstage/rn_air_warm, goes next to the translator.
WARMBIN=/Users/Shared/rnstage/rn_air_warm
if [ -f "$WARMBIN" ] && ! cmp -s "$WARMBIN" "$B/Contents/Resources/vk/rn_air_warm"; then
  cp "$WARMBIN" "$B/Contents/Resources/vk/rn_air_warm"
  chown root:wheel "$B/Contents/Resources/vk/rn_air_warm"
  chmod 755 "$B/Contents/Resources/vk/rn_air_warm"
  xattr -c "$B/Contents/Resources/vk/rn_air_warm"
  codesign -f -s - "$B/Contents/Resources/vk/rn_air_warm"
  echo "rn_air_warm replaced"
fi
xattr -cr "$B"
codesign -f -s - "$B"
codesign --verify --strict "$B" || exit 1
# A new translator changes every key of the translation caches: without this, the next WindowServer translates every shader again at boot, seconds each, and the desktop glitches
# until it is done. Each cache is translated again here, as the user that owns it (the plug-in loads only that user's own files), from the recipes the plug-in keeps (RedNaviMTL/rn_air.c);
# SPIR-V of the old translator is removed. A cache without recipes (written by a plug-in older than them) is filled the old way, at first use.
if [ "${WARM:-0}" = 1 ] && [ -x "$B/Contents/Resources/vk/rn_air_warm" ]; then
  J=$(( $(sysctl -n hw.ncpu) / 2 )); [ "$J" -ge 1 ] || J=1
  warm() {   # $1 uid, $2 cache prefix
    echo "warming $2 as uid $1 ($J processes)"
    sudo -u "#$1" env RN_AIR_CACHE_DIR="$2" "$B/Contents/Resources/vk/rn_air_warm" -j "$J" -p || echo "warming $2 failed: its shaders are translated at first use"
  }
  for u in $(ls /private/var/tmp/ 2>/dev/null | sed -n 's/^rednavi-aircache-\([0-9][0-9]*\)-in-.*\.rcp$/\1/p' | sort -u); do
    warm "$u" "/private/var/tmp/rednavi-aircache-$u-"
  done
  for d in $(find /private/var/folders -maxdepth 4 -type d -name org.rednavi.metal 2>/dev/null); do
    ls "$d" | grep -q '^in-.*\.rcp$' && warm "$(stat -f %u "$d")" "$d/"
  done
fi
echo "plug-in replaced and sealed; now: sudo killall -9 WindowServer"
