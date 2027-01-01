<div align="center">

<img src="docs/images/logo.png" alt="RedNavi logo" width="200">

# RedNavi

**A native macOS display driver for AMD RDNA 3 GPUs.**
Radeon RX 7800 XT, RX 7700 XT and RX 7600: native display, Vulkan through RADV, and Metal on top of it.

[![Licence](https://img.shields.io/badge/LICENCE-GPL--3.0-a8123a?style=for-the-badge&labelColor=555)](LICENSE)
[![Status](https://img.shields.io/badge/STATUS-EXPERIMENTAL-a8123a?style=for-the-badge&labelColor=555)](#)
[![Discord](https://img.shields.io/badge/DISCORD-JOIN-d9072d?style=for-the-badge&logo=discord&logoColor=white&labelColor=555)](https://discord.gg/7G3bVnKgQM)
[![Support](https://img.shields.io/badge/SUPPORT-BETA%20ACCESS-d9072d?style=for-the-badge&labelColor=555)](#support--beta-access)

*Research first, hardware claims backed by evidence.*

<hr>

</div>

> [!WARNING]
> **Experimental.** RedNavi needs OpenCore and SIP turned off, it writes to the GPU from the kernel, and it can hang or crash your machine. Do not install it on a machine you depend on, and have a USB stick with a working OpenCore EFI without the RedNavi kexts. What works and what does not is in the [release notes](docs/RELEASE_NOTES.md).

| Card | State | Guide |
|---|---|---|
| **RX 7800 XT** | The development card. Starts without boot-args; GPU-drawn desktop, Metal, video decoding | [INSTALL.md](docs/INSTALL.md) |
| **RX 7700 XT** | Runs on one tester's card, up to 3440x1440 at 240 Hz (with `rednavi_dp_modes=1`). The accelerator starts 30 seconds late, because the start hung there without the wait | [INSTALL.md](docs/INSTALL.md) |
| **RX 7600** | Earlier builds run on two testers' cards. No video decoding | [INSTALL.md](docs/INSTALL.md) |
| **RX 7600 XT** | One owner reports the desktop running on their card with their own patched build. This tree has not run on one | [INSTALL.md](docs/INSTALL.md) |

No other card works: on those the driver only reads.

**Join the community:** [Discord](https://discord.gg/7G3bVnKgQM) for questions, test results and hardware support (RX 7600, RX 7700 XT, APUs), and the [issues](https://github.com/Helemen7/RedNavi/issues) for the work itself. Testers with a Linux or Hackintosh machine are welcome: the first step, a read-only capture, is in [docs/ADDING_A_GPU.md](docs/ADDING_A_GPU.md).

**Support:** the [RedNavi Discord server](https://discord.gg/7G3bVnKgQM) is the only place where support for this driver is offered, and the only official place to ask for help with it, for any reason. No other Discord server, group or channel is affiliated with RedNavi or supports it.

## Support & Beta Access

RedNavi is built from scratch in my spare time. If this driver saves you time or gets your RDNA 3 GPU running on macOS, consider supporting ongoing development: VCN hardware video, Metal 3/4, RADV performance, and support for more Navi 3x cards.

> [!IMPORTANT]
> A donation of **at least $10** (or the same value in crypto) gets you the **`@Beta Tester`** role on our [Discord server](https://discord.gg/7G3bVnKgQM).

### What Beta Testers get

| Perk | What it means |
|---|---|
| 🚀 **Early builds** | Prebuilt experimental `.kext` / `.bundle` builds, before they reach `main` or a public release |
| 🛠️ **Priority hardware debugging** | Your logs, crash reports and test results are looked at first, in a private channel |
| 🗺️ **A say in what comes next** | Early notice of the roadmap; your hardware gets weight when choosing which cards and features come next |
| ⭐ **Credit** | Your name (or handle) in the [credits](#credits--contributors), if you want it there |

### Donation addresses

| Network | Address |
|---|---|
| **USDC / USDT / ETH**<br><sub>Base, Arbitrum, Polygon, Ethereum (ERC-20)</sub> | `0x4aA37E3E46D701170343AdCA994A3e35E811e8ed` |
| **Bitcoin (BTC)**<br><sub>Native SegWit</sub> | `bc1q9x2sgt4athxradgsq3fpmflvgjxyn5y3j53t6u` |
| **Solana (SOL)** | `FdeMwZ7pqbk8bWuJGsxxZ5286cW9qNzy9c1tBzqqbehg` |

> [!TIP]
> **Claiming the role:** after donating, DM me your transaction hash (TXID) on Discord (**@Helemen7**), and tell me whether and how you want to be listed.

> [!WARNING]
> The addresses above, in this README on `github.com/Helemen7/RedNavi`, are the **only** official ones. Nobody from the project will ever send you a different address in a DM.

> [!CAUTION]
> Beta builds are experimental, like the rest of the driver: they can hang or crash your machine, and supporting does not change that. Keep a backup EFI. The source code stays open for everyone under the licences described in [License](#license).

## Status

**Experimental.** On the development machine (RX 7800 XT, macOS Tahoe 26.7.3):

- **Display:** our own kext drives the DCN 3.2 display engine, with no GOP/VESA framebuffer; DisplayPort and HDMI, modes from the EDID up to 1920x1080 at 144 Hz, changed live from System Settings.
- **Acceleration:** PSP, SMU, GFX, MES and SDMA firmware loaded by the kext; compute and graphics queues; Mesa's RADV (Vulkan) runs on top.
- **Metal:** the plug-in in `RedNaviMTL/rt/` runs on steelbrain's [metal2vulkan](https://github.com/steelbrain/metal2vulkan) runtime, through [rn-air2spirv](https://github.com/Helemen7/rn-air2spirv). What works is in [docs/RUNTIME_PLUGIN.md](docs/RUNTIME_PLUGIN.md); the state before the change is on the branch [`legacy`](https://github.com/Helemen7/RedNavi/tree/legacy). WindowServer composes the desktop on the GPU through our plug-in; Brave with WebGL, Geekbench and DaVinci Resolve run. Not stable and not complete.
- **Video:** VCN 4.0 decoding for applications that call VideoToolbox.

Full status, milestone table, dates and known problems: [docs/STATUS.md](docs/STATUS.md).

## Why not Apple's drivers (like CarrizoRed does)?

macOS has no RDNA 3 support at all and Apple's Metal shader compiler has no GFX11 back end, so there is nothing to impersonate. The approach that has been shown to work for an unsupported GPU is the one used by [NullMoth](https://github.com/nullmoth/nvidia-macos-driver) for NVIDIA: host the vendor's open kernel driver inside a kext, run the vendor's Vulkan driver in userspace, translate Metal to Vulkan on top.

For AMD that means: **amdgpu in a kext, RADV (ACO) in userspace, Metal -> SPIR-V translation on top.** See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Hardware this is developed on

ASUS ROG STRIX Z490-G GAMING, i7-10700K, **Intel UHD 630 as the primary display**, Sapphire RX 7800 XT as the development target (PCIe 4.0 x16). See [docs/TEST_MACHINES.md](docs/TEST_MACHINES.md).

The kext writes to the RX 7800 XT and, since 2026-12-23, to the RX 7700 XT (same die and device ID, told apart by VRAM size). On the RX 7700 XT the bring-up steps have all passed (2026-12-22, issue #48): compute and the graphics queue run. Since 2026-12-23 the desktop is drawn by the GPU through our Metal plug-in on Mateusz Bierowiec's card, on macOS 26, at 3440x1440 up to 240 Hz over DisplayPort (#51, #53, #56). See `docs/NAVI32_7700XT_LADDER.md`. On the RX 7600 (Navi 33) the GPU bring-up runs behind `rednavi_ladder33` (PSP, SMU, GC firmware, SDMA, the MES and the graphics queue; Metal suite 14 of 14 on darrenintr's card), and the display is the pipe the GOP lit at boot: the probe reads its timing and surface without programming it and publishes that surface as the framebuffer (`inherit_gop` in the ASIC row; `rednavi_fb=0` keeps the boot framebuffer instead). The desktop is drawn by the GPU through our Metal plug-in on two testers' cards: darrenintr runs it at 1920x1080 and 100 Hz over HDMI (#45), and insideee runs it on macOS 26 with Firefox on OpenGL (#58, #59). The display takeover in the form merged here (insideee's branch with ours, 2026-12-25) is not yet verified on hardware. The RX 7600's first run on macOS was read-only (2026-11-16, on a machine that reports a Mac Pro SMBIOS, thanks to GGBBZZS): the kext loaded, the probe named the card Navi 33 and the IP discovery table it read agrees with the Linux capture in all 39 blocks (`docs/logs/navi33/rx7600-macos/`). Reports from other 7000-series owners are welcome.

## Building

Needs macOS with the Xcode command-line tools, or just push to GitHub: `.github/workflows/build.yml` builds Debug and Release on a macOS runner and uploads the kext.

```
sh scripts/bootstrap.sh
make DEBUG=1
```

## Installing

**Follow [docs/INSTALL.md](docs/INSTALL.md): one build and one guide for the three cards.** The common build has run on the RX 7800 XT and the RX 7700 XT, not yet on the RX 7600. No `rednavi_*` boot-arg is needed; every one of them, with its default, is in [docs/BOOT_ARGS.md](docs/BOOT_ARGS.md). `rednavi_safe=1` turns the driver off for recovery.

A build with the firmware headers of a card writes to that card (RX 7800 XT, RX 7700 XT, RX 7600) **without being asked**. On any other card, and in a build without firmware (the CI artifacts), the probe only reads:

```
ioreg -rn RedNaviProbe -l -x > probe.txt
python3 tools/decode_discovery.py probe.txt
```

It publishes the IP discovery table (`ip-discovery`), PSP/SMU registers (`mailbox-regs`), MMHUB and DMCUB registers and the VBIOS read from the PCI ROM as properties. `IOLog` output may not show up in `log show` (cause unknown), so read the properties.

The stages that **write to the GPU** need firmware headers generated locally from linux-firmware (`tools/gen_*_fw_header.py`, commands in [docs/INSTALL.md](docs/INSTALL.md#building-the-release-folder)); firmware is not in this repository. How each stage was brought up is in [docs/PSP_BRINGUP.md](docs/PSP_BRINGUP.md), [docs/DMUB_BRINGUP.md](docs/DMUB_BRINGUP.md) and [docs/DP_BRINGUP.md](docs/DP_BRINGUP.md). They can hang the machine: for development use a system whose display does not depend on this card.

### Vulkan (RADV)

Needs a kext built with the firmware headers. The Mesa side is built from a Mesa checkout with `mesa-bridge/patches/0001-radv-darwin-iokit.patch` (recipe in [docs/M5_MESA_BUILD.md](docs/M5_MESA_BUILD.md)); `mesa-bridge/tools/` has the ICD manifest and run scripts. Then `vulkaninfo`, and the programs in `mesa-bridge/test/`: `vk_dispatch` (compute), `vk_stress` (bursts, barriers, VRAM), `vk_draw` (a triangle), `vk_present` (a triangle, `scene` for depth, texture and 4x MSAA, `spin` for an animation) and `vk_swapchain` (the cubes through `VK_KHR_swapchain`). `tools/desktop_test.sh` deploys the kext to a test machine over SSH, reboots it and runs the kernel-level tests of `tools/rn_test.c`.

### The framebuffer

The probe publishes where the scanout surface is, and a second kext, `RedNaviFB.kext`, hands it to WindowServer. It is a separate kext because it links against IOGraphicsFamily, which lives in the system kernel collection, so OpenCore cannot inject it. Install it through the auxiliary kernel collection (SIP off, `codesign -f -s -`, `kmutil load -p`) ([docs/INSTALL.md](docs/INSTALL.md)). If macOS also shows a second, nameless display, that is the stock firmware boot framebuffer, not a second output. Boot-arg `-wegnoigpu` (WhateverGreen) switches the Intel iGPU off so the card is the only display.

**Linux owners (no macOS needed):** `sudo python3 tools/linux_collect.py` from a text console with the monitor lit writes one `rednavi_report_*.tar.gz` (IP blocks, connectors, amdgpu log lines, the display registers of the connector that is lit; no EDID, no serial numbers) to attach to an issue.

Please post decoded output in an issue, together with your board and BIOS settings (Above 4G Decoding, Resizable BAR).

## Credits & Contributors

- **Helemen7** — Project founder, kernel display architecture, Metal/RADV translation layer.
- **Frame121** — Navi 33 (RX 7600) Linux IP-discovery capture, directory layout parsing, and test evidence.
- **Naessah** — Strix Halo (Ryzen AI Max+ 395 / Radeon 8060S) RDNA 3.5 live IP-discovery capture, UMA APU architecture, and hardware evidence.
- **GGBBZZS** — RX 7600 (Gigabyte, Navi 33) Linux captures: IP discovery, firmware answers and the HDMI display and plane registers from a text console, and the project logo; the first macOS run on an RX 7600 (Mac Pro SMBIOS), which confirmed the Navi 33 IP discovery table on macOS.
- **Anees Iqbal** ([@steelbrain](https://github.com/steelbrain)) — metal2vulkan and its runtime, which translate and run the Metal work of the plug-in.
- **darrenintr** — The AIR to SPIR-V translator library the earlier Metal plug-in loads, the Navi 33 (RX 7600) desktop work and RS64 startup checks, the diagnosis of the boot hang on machines without an iGPU (the probe took the IOFramebuffer slot on boards it drives no display on), and the find that ended the glitches of the GPU-composed desktop: blended draws in one pass need an explicit colour barrier on this stack, found with an offscreen CoreAnimation test checked pixel by pixel against Core Graphics. Also the cause of the trails of the minimize animation: RADV set the attribute ring's BIG_PAGE although our page tables use 4 KB pages, which corrupts draws that span more than one NGG workgroup (gone on the RX 7800 XT as well). And the fix for the graphics queue hang that blocked WebGL: the preamble and the command stream of a frame are submitted as one job, so another process's job cannot run between them (their commit of 2026-11-19, "Submit the preamble and the command stream of a frame as one job", ported to the RX 7800 XT on 2026-11-28). Their SMU telemetry, clock control and display P-state work on Navi 33 was the reference for the power management on the RX 7800 XT. HDMI on the RX 7800 XT is built on their Navi 33 port ([RedNavi_navi33](https://github.com/darrenintr/RedNavi_navi33)): the I2C read of the EDID is ported from it, and the mode change and replug on the firmware's pipe (the DMUB commands and the order of the steps) follow it. For the switch to DisplayPort, their 60-byte transmitter command was a reference next to the Linux trace of this card. For the iOS Simulator (CoreSimulator), the vertex-only pipelines with rasterization off and the vertex buffer indices up to 30 follow their `RedNavi_navi33` code (2026-12-02; not run on hardware yet). GPU video decoding is theirs too: the VideoToolbox bridge (`RedNaviMTL/rn_vt_bridge.m`), the FFmpeg Vulkan Video decoder (`RedNaviVideo/`, `scripts/build_video_ffmpeg.sh`) and the VCN 4.0 user-space submission with the MMHUB mirror of the VM contexts follow their `RedNavi_navi33` work, ported to the RX 7800 XT on 2026-12-07. In the RX 7600 line merged on 2026-12-25 (their commits there are signed "Darren"): the DCN 3.2.1 link and EDID probe with DisplayID parsing, the SMU 13 telemetry, thermal and fan policy, the ordered Accel2 bring-up and the choice of MMHUB and CP start-up from the ASIC's capabilities.
- **arms_dealer** — RX 7700 XT (Gigabyte, Navi 32, `1458:2414`) Step 0 Linux capture: IP discovery, kernel log, raw DRM info, connectors and the DisplayPort pipe registers (PR #21).
- **Mateusz Bierowiec** ([@SzybkiPoPiwo](https://github.com/SzybkiPoPiwo)) — RX 7700 XT (Gigabyte, Navi 32): the bring-up on macOS from the first read-only boot to the graphics queue, Vulkan and DisplayPort tests, the placement of the display surfaces that lets a 3440x1440 monitor have three, and the card's name in RADV. DisplayPort mode changes on a link taken over from the firmware, up to 3440x1440 at 240 Hz, DSC, the speakers of the monitor as an output of macOS, the brightness slider of macOS over DDC/CI (`rednavi_brightness`), the fan curve (`rednavi_fan`), and the VCN encoder in the runtime plug-in, for VideoToolbox and both clients of Discord. Their reports and photos of a start that stopped on the splash screen are why the boot steps can be shown there (`rednavi_progress`), an idea they also proposed, and they found the Preview crash on kernels compiled at run time.
- **insideee** — RX 7600 work on macOS: Mesa fixes for the command buffer growth, copies that read past their source and the driver's weak symbols (PRs #58, #68, #69), the diagnosis of the lost 10-bit frames at 144 Hz, and their RX 7600 line, merged into this tree on 2026-12-25: the display taken over from the GOP with a second head on pipe 1, the head order of the framebuffer and Accel2, the SMU 13.0.7 OverDrive fan curve and clock floors, and the VCN 4.0.4 bring-up on Navi 33.
- **porcelainhorse** — RX 7700 XT (Gigabyte, Navi 32) Linux captures: IP discovery, raw DRM info, DisplayPort registers, and linear scanout plane registers from a text console.
- **acynx12** — RX 7900 XTX (Navi 31) Linux captures: IP discovery, kernel log and the DisplayPort pipe registers, the base of the Navi 31 comparison in `docs/ARCHITECTURE.md` (issue #1).
- **Mirikani0** — Radeon 780M (Phoenix APU, laptop) Linux capture: IP discovery and the internal panel's display registers (issue #17).
- **merika** ([@szaaamerik](https://github.com/szaaamerik)) - RX 7800 XT (Sapphire). Found the cause of the boot hangs, captured an HDMI to VGA adapter on Linux, wrote the coding rules. "Big thanks to @merika for finding out the cause for the boot hangs, I have had this problem for months. Deserved that contributor role." (Helemen7)
- **vv1raq** — OpenGL probe for fixed-function point size, geometry shaders and transform feedback (#79).
- **Felipe Eliseu** — RX 7600 (Navi 33) on macOS 26.7.5: the probe says when the compute ring test was skipped instead of publishing a result of zeros, tested on their card.
- **Omar Hany Kasban** ([@SteavenGamerYT](https://github.com/SteavenGamerYT)) — RX 7600 XT (Navi 33, 16 GB) on macOS 26.7.5: its row in the ASIC table, and the I2C line of the HDMI connector read from the VBIOS when the firmware left none. From the GPL-3.0 patch in [their OpenCore EFI](https://github.com/SteavenGamerYT/ASUS-X870-MAX-GAMING-WIFI7-Hackintosh-EFI).


## Contributing

We want contributors. Good first areas, each of which will get an issue:

- LinuxKPI-style compatibility layer for XNU (memory, locks, workqueues, dma-fence, firmware loading)
- PSP 13 / SMU 13 bring-up
- DCN 3.2: switching to the other DisplayPort connectors, and a second display pipe for several monitors
- SMU 13 power management: GFXOFF, memory clock changes above 60 Hz
- DisplayPort hot-plug, DP++ adapters, cursor sizes and modes other than the tested one
- Other cards: the path is in [docs/ADDING_A_GPU.md](docs/ADDING_A_GPU.md); the Navi 32 constants that still have to move behind the ASIC table are listed there (issue #7)
- SDMA through the MES, interrupts (MSI/IH) to the CPU, GC power management (GFXOFF) (finishing M4)
- Vulkan feature coverage on RADV: stencil, blending, filtering and mipmaps, indexed draws, more formats, uniform buffers; bug reports with a test program are as useful as fixes (M5)
- The Metal side (M6): the AIR to SPIR-V translator, depth and stencil, old pixels and tearing in the composed desktop, frame pacing, and hardening of the accelerator kext (the swap chain for Vulkan already works)
- Decoding the IP discovery dump (`tools/`)

Please do not copy code from projects with restrictive licences (NullMoth's kexts and plugin are PolyForm Noncommercial). The Metal translator in that project is LGPL-3.0 and may be reused as a separate component. How pull requests are licensed and credited, and the naming rules for forks, are in [CONTRIBUTING.md](CONTRIBUTING.md).

## License

RedNavi is licensed under the [GNU General Public License, version 3](LICENSE) (GPL-3.0-only). Files written by the project founder carry `SPDX-License-Identifier: GPL-3.0-only`.

Contributions made while the project was BSD-3-Clause (until 2026-12-21) keep their authors' copyright and their licence: those files carry `SPDX-License-Identifier: BSD-3-Clause` and are listed in [NOTICE](NOTICE), with the licence text in [LICENSES/BSD-3-Clause.txt](LICENSES/BSD-3-Clause.txt). BSD-3-Clause is compatible with the GPL, so the project as a whole is distributed under GPL-3.0-only. Register definitions and behaviour taken from the Linux amdgpu driver are MIT, see [NOTICE](NOTICE). The AIR to SPIR-V translator is a separate LGPL-3.0 library loaded at run time. The libraries in a release and their licences are listed in [LICENSES/third-party](LICENSES/third-party/README.md).

Public forks are welcome, but they must use a different name and must not present themselves as official RedNavi builds (see [CONTRIBUTING.md](CONTRIBUTING.md#naming-policy-for-forks)).

GPU firmware is not included in this repository. It comes from linux-firmware under `LICENSE.amdgpu`, which allows redistribution in binary form only, with AMD's notice reproduced, and forbids reverse engineering, decompilation and disassembly. That is why firmware is never committed here and whoever builds RedNavi generates local headers from files they fetch themselves. Release builds contain the firmware and come with `LICENSE.amdgpu`; an [additional permission](LICENSES/GPL-3.0-exception.txt) to the GPL allows that combination.
