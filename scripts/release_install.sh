#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

# The install.sh of a release folder (scripts/package_release.sh, docs/INSTALL.md). It installs what lives on the macOS volume: RedNaviFB.kext, RedNaviAccel2.kext and the
# Metal plug-in. RedNavi.kext goes to the OpenCore EFI by hand: this script never touches an EFI.
#   sudo sh install.sh                 install or update
#   sudo sh install.sh --old-plugin    use the old Metal plug-in from the next start on (the bundle holds both); --new-plugin goes back to the new one
#   sudo sh install.sh --remove        remove everything (take RedNavi.kext out of the OpenCore config first, or the next boot has no picture)
set -e
cd "$(dirname "$0")"
[ "$(id -u)" = 0 ] || { echo "run it with sudo: sudo sh $0"; exit 1; }
PLUGIN=/Library/GPUBundles/RedNaviMTLDriver.bundle
# The switches of RedNaviMTL/rt/loader.c: with the files the window server (rt-on) and the programs (rt-apps) get the new plug-in. It also counts the starts of the window server that
# went wrong and gives it the old one after two; taking the count away makes it try again.
new_plugin() { rm -f /private/var/tmp/rednavi-rt-starts-*; touch /Library/GPUBundles/rednavi-rt-on /Library/GPUBundles/rednavi-rt-apps; }
old_plugin() { rm -f /Library/GPUBundles/rednavi-rt-on /Library/GPUBundles/rednavi-rt-apps; }
case "${1:-}" in
  "") ;;
  --remove)
    old_plugin
    rm -f /private/var/tmp/rednavi-rt-starts-*
    rm -rf /Library/Extensions/RedNaviFB.kext /Library/Extensions/RedNaviAccel2.kext "$PLUGIN"
    echo "removed. Restart now."
    exit 0 ;;
  --old-plugin|--new-plugin)
    [ -d "$PLUGIN/Contents/Resources/rt.bundle" ] || { echo "$PLUGIN does not hold both plug-ins: run sudo sh $0 first"; exit 1; }
    if [ "$1" = --old-plugin ]; then old_plugin; else new_plugin; fi
    echo "done. Restart now."
    exit 0 ;;
  *) echo "usage: sudo sh $0 [--old-plugin | --new-plugin | --remove]"; exit 2 ;;
esac
for f in RedNaviFB.kext RedNaviAccel2.kext RedNaviMTLDriver.bundle rn_install.sh; do [ -e "$f" ] || { echo "$f is missing: use the whole release folder"; exit 1; }; done
csrutil status | grep -qi "disabled\|unknown\|custom" || { echo "SIP is on: set csr-active-config first (step 2 of INSTALL.md) and restart"; exit 1; }

# Left over from tests, these files keep the plug-in out of programs. Kept out of WindowServer it means a black screen at every boot.
for f in off on deny; do
  [ ! -e "/Users/Shared/rednavi-$f" ] || { echo "/Users/Shared/rednavi-$f is left from an earlier test: delete it (sudo rm /Users/Shared/rednavi-$f) and run this again"; exit 1; }
done

# The plug-in goes first: with the accelerator kext and no plug-in WindowServer has no Metal device. A file from a browser carries the quarantine attribute, which macOS refuses here.
# The new bundle is complete and checked before the old one goes away.
xattr -cr RedNaviFB.kext RedNaviAccel2.kext RedNaviMTLDriver.bundle
mkdir -p /Library/GPUBundles
NEW=/Library/GPUBundles/.RedNaviMTLDriver.new
rm -rf "$NEW"
cp -R RedNaviMTLDriver.bundle "$NEW"
chown -R root:wheel "$NEW"
codesign --verify --strict "$NEW" || { rm -rf "$NEW"; echo "the plug-in of this folder is not validly signed (a damaged download?): nothing was changed"; exit 1; }
rm -rf "$PLUGIN"
mv "$NEW" "$PLUGIN"
new_plugin
echo "RedNaviMTLDriver.bundle: installed"
RN_STAGE="$PWD" sh rn_install.sh RedNaviFB RedNaviAccel2
