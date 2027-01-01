#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7
# vk_relocate.sh <folder of dylibs>: makes the folder a plug-in's Resources/vk that works from wherever it is installed. Every reference to a MacPorts or home path becomes a
# reference next to the library (or to the system's copy), ids and rpaths lose those paths, and every library is signed ad hoc (WindowServer aborts at boot on an unsigned one).
V=$1
[ -d "$V" ] || { echo "usage: $0 <folder of dylibs>"; exit 1; }
for f in "$V"/*.dylib; do
  [ -L "$f" ] && continue
  chmod u+w "$f"
  for dep in $(otool -L "$f" | tail -n +2 | awk '{print $1}' | grep -E '^/opt/local|^/Users/'); do
    base=$(basename "$dep")
    [ "$base" = "$(basename "$f")" ] && continue
    if [ -f "$V/$base" ]; then new="@loader_path/$base"
    elif [ -f "/usr/lib/$base" ] || [ "$base" = libz.1.dylib ]; then new="/usr/lib/$base"      # libz is in the dyld shared cache, not a file
    else echo "$f needs $dep, which is neither in $V nor in /usr/lib"; exit 1; fi
    install_name_tool -change "$dep" "$new" "$f" 2>/dev/null
  done
  id=$(otool -D "$f" | tail -n 1)
  case "$id" in /opt/local/*|/Users/*) install_name_tool -id "@rpath/$(basename "$f")" "$f" 2>/dev/null ;; esac
  # a library that carries an rpath into MacPorts loses it
  for rp in $(otool -l "$f" | awk '/LC_RPATH/{r=1} r&&/path /{print $2; r=0}' | grep -E '^/opt/local|^/Users/'); do install_name_tool -delete_rpath "$rp" "$f"; done
done
bad=$(for f in "$V"/*.dylib; do [ -L "$f" ] && continue; otool -L "$f" | tail -n +2 | awk -v f="$(basename "$f")" '$1 ~ /^\/opt\/local|^\/Users\// {print f": "$1}'; done)
[ -z "$bad" ] || { echo "references to the build machine remain:"; echo "$bad"; exit 1; }
for f in "$V"/*.dylib; do [ -L "$f" ] || codesign -f -s - "$f" >/dev/null 2>&1 || { echo "cannot sign $f"; exit 1; }; done
