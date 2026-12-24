#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

# The install.sh of a release folder (scripts/package_release.sh, docs/INSTALL.md). It installs what lives on the macOS volume: RedNaviFB.kext, RedNaviAccel2.kext and the
# Metal plug-in. RedNavi.kext goes to the OpenCore EFI by hand: this script never touches an EFI.
#   sudo sh install.sh              install or update
#   sudo sh install.sh --remove     remove the three (take RedNavi.kext out of the OpenCore config first, or the next boot has no picture)
set -e
cd "$(dirname "$0")"
[ "$(id -u)" = 0 ] || { echo "run it with sudo: sudo sh $0"; exit 1; }
PLUGIN=/Library/GPUBundles/RedNaviMTLDriver.bundle
if [ "$1" = "--remove" ]; then
  rm -rf /Library/Extensions/RedNaviFB.kext /Library/Extensions/RedNaviAccel2.kext "$PLUGIN"
  echo "removed. Restart now."
  exit 0
fi
[ $# = 0 ] || { echo "usage: sudo sh $0 [--remove]"; exit 2; }
for f in RedNaviFB.kext RedNaviAccel2.kext RedNaviMTLDriver.bundle rn_install.sh; do [ -e "$f" ] || { echo "$f is missing: use the whole release folder"; exit 1; }; done
csrutil status | grep -qi "disabled\|unknown\|custom" || { echo "SIP is on: set csr-active-config first (step 2 of INSTALL.md) and restart"; exit 1; }

# Left over from tests, these files keep the plug-in out of programs. Kept out of WindowServer it means a black screen at every boot.
for f in off on deny; do
  [ ! -e "/Users/Shared/rednavi-$f" ] || { echo "/Users/Shared/rednavi-$f is left from an earlier test: delete it (sudo rm /Users/Shared/rednavi-$f) and run this again"; exit 1; }
done

# The plug-in goes first: with the accelerator kext and no plug-in WindowServer has no Metal device. A file from a browser carries the quarantine attribute, which macOS refuses here.
xattr -cr RedNaviFB.kext RedNaviAccel2.kext RedNaviMTLDriver.bundle
mkdir -p /Library/GPUBundles
rm -rf "$PLUGIN"
cp -R RedNaviMTLDriver.bundle "$PLUGIN"
chown -R root:wheel "$PLUGIN"
codesign --verify --strict "$PLUGIN" || { echo "the installed plug-in is not validly signed: do not restart with RedNavi enabled"; exit 1; }
echo "RedNaviMTLDriver.bundle: installed"
RN_STAGE="$PWD" sh rn_install.sh RedNaviFB RedNaviAccel2
