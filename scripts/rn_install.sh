#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

# Installs the kexts the desktop is tested with from a staging folder into /Library/Extensions and loads them into the auxiliary kernel collection, in one command. The kexts are signed
# when they are built (Makefile, ad hoc), so there is no signing step here; one that is not validly signed is signed ad hoc as a fallback. A kext whose executable did not change is
# left alone (no reinstall, no need for the reboot that goes with it).
# usage (on the desktop, from its Terminal): sudo sh /Users/Shared/rn_install.sh [-r] RedNaviFB RedNaviAccel2 ...      (-r: reboot afterwards when something was installed)
# The kexts are taken from /Users/Shared/rnfb/<name>.kext (staged with rsync by the machine the work is done on). Remove one with: sudo rm -rf /Library/Extensions/<name>.kext, then reboot.
set -e
STAGE=${RN_STAGE:-/Users/Shared/rnfb}
REBOOT=0
if [ "$1" = "-r" ]; then REBOOT=1; shift; fi
[ $# -gt 0 ] || { echo "usage: sudo sh $0 [-r] RedNaviFB RedNaviAccel2 ..."; exit 2; }
CHANGED=0; PENDING=0
# Whether the auxiliary collection, which is what the next start loads, holds this very build of a kext: macOS can refuse to load it now and still put it there a little later.
AUX=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
collected() {
  u=$(xxd -p -l 4096 "$1/Contents/MacOS/$(basename "$1" .kext)" | tr -d '\n' | grep -oE '1b00000018000000[0-9a-f]{32}' | head -1 | cut -c17- | tr a-f A-F)
  [ -n "$u" ] && kmutil inspect -A "$AUX" --show-kext-uuids 2>/dev/null | tr -d - | grep -q "($u)"
}
for N in "$@"; do
  SRC="$STAGE/$N.kext"; DST="/Library/Extensions/$N.kext"
  [ -d "$SRC" ] || { echo "$N: $SRC not found"; exit 1; }
  if [ -f "$DST/Contents/MacOS/$N" ] && cmp -s "$SRC/Contents/MacOS/$N" "$DST/Contents/MacOS/$N" && cmp -s "$SRC/Contents/Info.plist" "$DST/Contents/Info.plist"; then
    if kmutil load -p "$DST" >/dev/null 2>&1; then echo "$N: already installed and identical, left alone"
    else echo "$N: already installed and identical, but not loaded"; PENDING=1; fi
    continue
  fi
  rm -rf "$DST"
  cp -R "$SRC" "$DST"
  chown -R root:wheel "$DST"
  chmod -R 755 "$DST"
  if ! codesign --verify --strict "$DST" 2>/dev/null; then echo "$N: not validly signed, signing ad hoc"; codesign -f -s - "$DST"; fi
  # The first install of a kext is refused until it is approved; that must not stop the kexts after it.
  if kmutil load -p "$DST"; then echo "$N: installed and loaded"
  else echo "$N: installed, not loaded yet"; PENDING=1; fi
  CHANGED=1
done
if [ "$PENDING" = 1 ]; then
  echo "macOS did not load every kext now. Waiting up to two minutes for it to prepare them for the next start..."
  i=0
  while [ $i -lt 24 ]; do
    PENDING=0
    for N in "$@"; do collected "/Library/Extensions/$N.kext" || PENDING=1; done
    [ "$PENDING" = 1 ] || break
    sleep 5; i=$((i + 1))
  done
  [ "$PENDING" = 1 ] || echo "The kexts are in the auxiliary collection: they load at the next start."
fi
if [ "$PENDING" = 1 ]; then
  echo "macOS did not load every kext. Open System Settings > Privacy & Security, press Allow for the RedNavi kexts, then run this command again before restarting."
  exit 3
fi
if [ "$CHANGED" = 1 ] && [ "$REBOOT" = 1 ]; then echo "rebooting"; shutdown -r now; fi
