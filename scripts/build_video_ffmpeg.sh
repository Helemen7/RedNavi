#!/bin/sh
# Build the replaceable LGPL decoder pair used by the Metal bundle (darrenintr). RN_VULKAN_HEADERS: a directory with vulkan/vulkan.h (default build/toolchain/vulkan-headers/include).
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
version=8.1.3
deps="$root/build/video-deps"
prefix="$root/build/ffmpeg-video"
vkinc=${RN_VULKAN_HEADERS:-$root/build/toolchain/vulkan-headers/include}
mkdir -p "$deps"
cd "$deps"
archive=ffmpeg-$version.tar.xz
if [ ! -f "$archive" ]; then
    curl -fL --retry 2 "https://ffmpeg.org/releases/$archive" -o "$archive.tmp"
    mv "$archive.tmp" "$archive"
fi
echo "7138d28c96d9d3e3af4ee3d8cad72741f8ffb40da90c1112235dea3ecd3178a3  $archive" | shasum -a 256 -c -
tar xf "$archive"
cd "ffmpeg-$version"
patch -p1 < "$root/RedNaviVideo/ffmpeg-av1-output-opaque.patch"
patch -p1 < "$root/RedNaviVideo/ffmpeg-vulkan-frames-context.patch"
patch -p1 < "$root/RedNaviVideo/ffmpeg-vp9-resize-session.patch"
./configure --prefix="$prefix" --install-name-dir=@loader_path --cc=clang \
    --disable-autodetect --disable-everything --disable-programs --disable-doc \
    --disable-network --disable-avdevice --disable-avformat --disable-avfilter \
    --disable-swscale --disable-swresample --enable-shared --disable-static \
    --disable-x86asm --enable-vulkan --enable-decoder=h264,hevc,av1,vp9 \
    --enable-hwaccel=h264_vulkan,hevc_vulkan,av1_vulkan,vp9_vulkan \
    --extra-cflags="-I$vkinc -mmacosx-version-min=12.0" \
    --extra-ldflags=-mmacosx-version-min=12.0
for codec in H264 HEVC AV1 VP9; do
    grep -qx "#define CONFIG_${codec}_VULKAN_HWACCEL 1" config_components.h
done
make -j"${JOBS:-8}"
make install
