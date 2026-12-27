# Third-party components of a RedNavi release

The binaries of a release contain or come with the components below. The repository itself contains none of these binaries. The texts are in this folder; `scripts/package_release.sh` copies them into the release folder.

## In the kexts

| Component | Licence | Text |
|---|---|---|
| AMD GPU firmware from linux-firmware (PSP, SMU, DMCUB, GC, SDMA, VCN), inside `RedNavi.kext` | AMD's firmware licence: binary redistribution only, no reverse engineering | `LICENSE.amdgpu` |
| Apple kernel headers and `libkmod`, through the Xcode SDK and MacKernelSDK | APSL-2.0 | `APSL-2.0.txt` |
| AMD register definitions from the Linux amdgpu driver | MIT | `NOTICE` |

The GPL permission to combine RedNavi with the first two is in `GPL-3.0-exception.txt`.

## In `RedNaviMTLDriver.bundle`

The bundle holds two plug-ins: the new one, with its libraries in `Contents/Resources/rt.bundle/Contents/Resources/vk`, and the old one, kept as the way back, with its own in `Contents/Resources/vk`. A library that both have is the same component. `librn_m2rt.dylib` is only in the first folder; `librn_air2spirv.dylib`, `libLLVM.dylib` and what LLVM needs only in the second.

| File | Component | Licence | Text |
|---|---|---|---|
| `libvulkan_radeon.dylib` | Mesa (RADV), commit bd830ce2ee, with the patches in `mesa-bridge/patches/` | MIT; a few files BSD, BSL-1.0, CC0 | `Mesa.txt` |
| `librn_m2rt.dylib` | C interface (Helemen7) over metal2vulkan and its runtime by Anees Iqbal, for the runtime plug-in (`RedNaviMTL/rt/`) | LGPL-3.0-or-later (metal2vulkan: GPL-2.0-or-later OR LGPL-3.0-or-later) | `LGPL-3.0.txt` and the GPL (`LICENSE`) |
| `librn_air2spirv.dylib` | AIR to SPIR-V translator: metal2vulkan by Anees Iqbal, with the changes of NullMoth Systems, darrenintr and Helemen7 | LGPL-3.0-or-later | `LGPL-3.0.txt` and the GPL (`LICENSE`) |
| `librn_m2rt.dylib` | Rust crates and standard library compiled into it | MIT, ISC | `Rust-crates-m2rt.txt`, `Rust-crates.txt` |
| `librn_air2spirv.dylib` | Rust crates and standard library compiled into it | MIT, Apache-2.0 | `Rust-crates.txt`, `Apache-2.0.txt` |
| `libavcodec.62.dylib`, `libavutil.60.dylib` | FFmpeg 8.1.3, with `RedNaviVideo/ffmpeg-av1-output-opaque.patch`, built by `scripts/build_video_ffmpeg.sh` without GPL or nonfree parts | LGPL-2.1-or-later | `LGPL-2.1.txt`, `FFmpeg-LICENSE.md` |
| `libelf.0.dylib` | libelf 0.8.13, Copyright (C) 1995-2008 Michael Riepe | LGPL-2.0-or-later | `LGPL-2.0.txt` |
| `libiconv.2.dylib` | GNU libiconv 1.19, Copyright (C) 1999-2026 Free Software Foundation, Inc. | LGPL-2.1-or-later | `LGPL-2.1.txt` |
| `libLLVM.dylib` | LLVM 19.1.7 | Apache-2.0 with LLVM exceptions | `LLVM.txt` |
| `libSPIRV-Tools.dylib` | SPIRV-Tools | Apache-2.0 | `SPIRV-Tools.txt` |
| `libvulkan.1.dylib` | Vulkan Loader | Apache-2.0 | `Vulkan-Loader.txt` |
| `libzstd.1.dylib` | Zstandard 1.5.7, used under its BSD licence | BSD-3-Clause | `zstd.txt` |
| `libicudata.78.dylib`, `libicuuc.78.dylib` | ICU 78.3 | Unicode-3.0 | `ICU.txt` |
| `libxml2.16.dylib` | libxml2 | MIT | `libxml2.txt` |
| `libffi.8.dylib` | libffi | MIT | `libffi.txt` |
| `libedit.0.dylib` | libedit | BSD-3-Clause | `libedit.txt` |
| `libncurses.6.dylib` | ncurses | MIT-style (X11) | `ncurses.txt` |

The libraries without a build script of ours come from MacPorts. `rn_air_warm` and the plug-in itself are RedNavi's.

## Source code of the LGPL libraries

This software uses libraries from the FFmpeg project under the LGPLv2.1. Every LGPL library above is a separate file that can be replaced with a modified build: put it in the same folder (in both, if both plug-ins have it), sign it and the bundle again (`codesign -f -s -`), and restart. RedNavi's licence does not forbid reverse engineering for debugging such changes.

Whoever publishes a release must offer, in the same place as the binaries, the source these libraries were built from:

- FFmpeg: `ffmpeg-8.1.3.tar.xz` from <https://ffmpeg.org/releases/>, with the patch and the build script named above;
- libelf: `libelf-0.8.13.tar.gz`, and libiconv: `libiconv-1.19.tar.gz`, both from <https://distfiles.macports.org/>, with the patches of their MacPorts ports;
- the two translator libraries: an archive of `rn-air2spirv` at **exactly** the state each was built from, with its lock file, and the crates it names there, metal2vulkan included (`cargo vendor`).

`scripts/release_sources.sh` collects all of it and refuses a library that is not the build of the tree it is given.
