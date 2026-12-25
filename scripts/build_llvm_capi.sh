#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7
#
# Builds the libLLVM.dylib that goes into the plug-in's vk folder, from the static libraries of MacPorts' llvm-19, with only LLVM's C interface visible.
#
# A stock libLLVM.dylib exports thousands of weak C++ symbols. dyld shares those between all images of a process, so in Xcode, whose GTShaderProfiler carries another LLVM, our library called
# into Xcode's copy and crashed in LLVMRunPasses (found by Mohamed Khairy, 2026-12-25). The translator and the plug-in use only the C interface.
#
#   scripts/build_llvm_capi.sh OUT.dylib      LLVM=/opt/local/libexec/llvm-19 is the default
set -eu
out=${1:?usage: $0 OUT.dylib}
llvm=${LLVM:-/opt/local/libexec/llvm-19}
tmp=$(mktemp -d)
trap 'rm -r "$tmp"' EXIT
nm -gU "$llvm/lib/libLLVM.dylib" | awk '$3 ~ /^_LLVM/ { print $3 }' | sort -u > "$tmp/c-interface"
[ -s "$tmp/c-interface" ] || { echo "no C interface found in $llvm/lib/libLLVM.dylib" >&2; exit 1; }
# The export list pulls the members it needs out of the archives; -force_load would add LLVM's tools too, whose options collide at load time.
clang++ -dynamiclib -arch x86_64 -mmacosx-version-min=12.0 -o "$out" "$llvm"/lib/libLLVM*.a -L/opt/local/lib -lz -lzstd -lxml2 -lffi -ledit \
    -Wl,-exported_symbols_list,"$tmp/c-interface" -Wl,-dead_strip -Wl,-w -install_name @rpath/libLLVM.dylib -current_version 19.1.7 -compatibility_version 1.0.0
install_name_tool -change /opt/local/lib/libz.1.dylib /usr/lib/libz.1.dylib "$out"
otool -L "$out" | awk '$1 ~ /^\/opt\/local\/lib\// { print $1 }' | while read -r lib; do
    install_name_tool -change "$lib" "@loader_path/$(basename "$lib")" "$out"      # these are copied next to it
done
codesign -f -s - "$out"
nm -gU "$out" | awk '{ print $3 }' | sort -u | cmp - "$tmp/c-interface"
echo "built $out: $(wc -l < "$tmp/c-interface" | tr -d ' ') functions, nothing else exported"
