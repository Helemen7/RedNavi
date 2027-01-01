#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

# Collects the source code that must be published next to the binaries of a release (LICENSES/third-party/README.md).
#
# usage: scripts/release_sources.sh PACKAGE RUNTIME OLDTRANSLATOR FFMPEG.tar.xz OUTDIR TREE...
#   PACKAGE            the release folder (scripts/package_release.sh): each translator library in it must be the one its tree has built
#   RUNTIME            the working tree of rn-air2spirv librn_m2rt.dylib was built from (branch main)
#   OLDTRANSLATOR      the one librn_air2spirv.dylib was built from (the old plug-in's)
#   FFMPEG.tar.xz      ffmpeg-8.1.3.tar.xz (scripts/build_video_ffmpeg.sh leaves it in build/video-deps)
#   OUTDIR             the folder to make (must not exist)
#   TREE               a RedNavi working tree some kext or plug-in of the release was built from
# No tree may have an uncommitted change.
set -e
fail() { echo "release_sources: $*" >&2; exit 1; }
[ $# -ge 6 ] || { sed -n '5,16p' "$0"; exit 2; }
PKG=$1; RT=$2; OLD=$3; FF=$4; OUT=$5; shift 5
[ ! -e "$OUT" ] || fail "$OUT exists"
echo "7138d28c96d9d3e3af4ee3d8cad72741f8ffb40da90c1112235dea3ecd3178a3  $FF" | shasum -a 256 -c - || fail "$FF is not the FFmpeg release the libraries were built from"
for t in "$RT" "$OLD" "$@"; do
  [ -z "$(git -C "$t" status --porcelain --untracked-files=no)" ] || fail "$t has uncommitted changes: commit them, or the archive is not the source of the binaries"
done
uuid() { otool -l "$1" | awk '/LC_UUID/ { u = 1 } u && $1 == "uuid" { print $2; exit }'; }
same() { [ -n "$(uuid "$1")" ] && [ "$(uuid "$1")" = "$(uuid "$2")" ] || fail "$1 is not the build in $2"; }
R="$PKG/RedNaviMTLDriver.bundle/Contents/Resources"
same "$R/rt.bundle/Contents/Resources/vk/librn_m2rt.dylib" "$RT/rn-m2rt/target/release/librn_m2rt.dylib"
same "$R/vk/librn_air2spirv.dylib" "$OLD/rn-capi/target/release/librn_air2spirv.dylib"
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
archive() { git -C "$1" archive --format=tar.gz --prefix="$2-$(git -C "$1" rev-parse --short HEAD)/" -o "$OUT/$2-$(git -C "$1" rev-parse --short HEAD).tar.gz" HEAD; }
for t in "$@"; do
  archive "$t" RedNavi
  # The IP discovery tables in docs/logs are dumps of the testers' cards, not firmware.
  if tar tzf "$OUT/RedNavi-$(git -C "$t" rev-parse --short HEAD).tar.gz" | grep -E '(psp|smu|gc|dmub|vcn)_fw\.h$|\.bin$' | grep -v '/amdgpu_discovery\.bin$'; then fail "the archive of $t contains firmware"; fi
done
archive "$RT" rn-air2spirv-runtime
archive "$OLD" rn-air2spirv-old
# metal2vulkan, which the runtime takes from its repository at the commit of Cargo.lock, and the crates of both.
for p in "$RT/rn-m2rt runtime" "$OLD/rn-capi old"; do
  d=${p% *}; n=rn-air2spirv-${p##* }-crates
  (cd "$d" && cargo vendor --locked --versioned-dirs "$OUT/$n" > "$OUT/$n.config.toml") || fail "cargo vendor failed in $d"
  mv "$OUT/$n.config.toml" "$OUT/$n/cargo-config.toml"
  sed -i '' "s#$OUT/$n#$n#" "$OUT/$n/cargo-config.toml"
  tar czf "$OUT/$n.tar.gz" -C "$OUT" "$n" && rm -rf "${OUT:?}/$n"
done
cp "$FF" "$OUT/"
# MacPorts builds libelf and libiconv from these archives with the patches of its ports.
for p in libelf-0.8.13 libiconv-1.19; do
  n=${p%-*}
  curl -fsSL --retry 2 "https://distfiles.macports.org/$n/$p.tar.gz" -o "$OUT/$p.tar.gz"
  dir=$(port dir "$n") || fail "no MacPorts port $n"
  want=$(port info --line --version "$n"); [ "$want" = "${p##*-}" ] || fail "the MacPorts port of $n is at $want, the release has ${p##*-}"
  sum=$(shasum -a 256 "$OUT/$p.tar.gz" | cut -d' ' -f1)
  grep -q "$sum" "$dir/Portfile" || fail "$p.tar.gz does not have the checksum of the MacPorts port"
  tar czf "$OUT/$n-macports-port.tar.gz" -C "$(dirname "$dir")" "$n"
done
(cd "$OUT" && shasum -a 256 ./* > SHA256SUMS)
ls -l "$OUT"
