#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

# Collects the source code that must be published next to the binaries of a release (LICENSES/third-party/README.md).
#
# usage: scripts/release_sources.sh TRANSLATOR.tar.gz FFMPEG.tar.xz OUTDIR TREE...
#   TRANSLATOR.tar.gz  the source of librn_air2spirv.dylib, at exactly the state the library was built from
#   FFMPEG.tar.xz      ffmpeg-8.1.3.tar.xz (scripts/build_video_ffmpeg.sh leaves it in build/video-deps)
#   OUTDIR             the folder to make (must not exist)
#   TREE               a RedNavi working tree some kext or plug-in of the release was built from; it must have no uncommitted change
set -e
fail() { echo "release_sources: $*" >&2; exit 1; }
[ $# -ge 4 ] || { sed -n '5,12p' "$0"; exit 2; }
TR=$1; FF=$2; OUT=$3; shift 3
[ ! -e "$OUT" ] || fail "$OUT exists"
[ -f "$TR" ] || fail "$TR is missing"
echo "7138d28c96d9d3e3af4ee3d8cad72741f8ffb40da90c1112235dea3ecd3178a3  $FF" | shasum -a 256 -c - || fail "$FF is not the FFmpeg release the libraries were built from"
for t in "$@"; do
  [ -z "$(git -C "$t" status --porcelain --untracked-files=no)" ] || fail "$t has uncommitted changes: commit them, or the archive is not the source of the binaries"
done
mkdir -p "$OUT"
for t in "$@"; do
  c=$(git -C "$t" rev-parse --short HEAD)
  git -C "$t" archive --format=tar.gz --prefix="RedNavi-$c/" -o "$(cd "$OUT" && pwd)/RedNavi-$c.tar.gz" HEAD
  # The IP discovery tables in docs/logs are dumps of the testers' cards, not firmware.
  if tar tzf "$OUT/RedNavi-$c.tar.gz" | grep -E '(psp|smu|gc|dmub|vcn)_fw\.h$|\.bin$' | grep -v '/amdgpu_discovery\.bin$'; then fail "the archive of $t contains firmware"; fi
done
cp "$TR" "$OUT/rn-air2spirv-source.tar.gz"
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
