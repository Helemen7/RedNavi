<div align="center">

<img src="docs/images/logo.png" alt="RedNavi logo" width="200">

# RedNavi

**A native macOS display driver for AMD Navi 32 (RDNA 3) GPUs.**
Starting with the Radeon RX 7800 XT (`1002:747E`): native display, Vulkan through RADV, and Metal on the way.

[![Licence](https://img.shields.io/badge/LICENCE-BSD--3--Clause-a8123a?style=for-the-badge&labelColor=555)](LICENSE)
[![Status](https://img.shields.io/badge/STATUS-EXPERIMENTAL-a8123a?style=for-the-badge&labelColor=555)](#)
[![Discord](https://img.shields.io/badge/DISCORD-JOIN-d9072d?style=for-the-badge&logo=discord&logoColor=white&labelColor=555)](https://discord.gg/7G3bVnKgQM)
[![Support](https://img.shields.io/badge/SUPPORT-BETA%20ACCESS-d9072d?style=for-the-badge&labelColor=555)](#support--beta-access)

*Research first, hardware claims backed by evidence.*

<hr>

</div>

> **For developers only.** This is a research prototype, not a driver you can install and use. It needs OpenCore, SIP turned off and boot-args, it writes to the GPU from the kernel, and it can hang or crash your machine. Run it only on a system whose display does not depend on this card, with a backup EFI. Vulkan (Mesa's RADV, through a bridge to the kext) runs on the card in test programs. Metal is at an early stage: on the development machine WindowServer composes the desktop on the GPU through our plug-in, and since 2026-11-21 without the visual glitches it had.

**Join the community:** [Discord](https://discord.gg/7G3bVnKgQM) for questions, test results and hardware support (RX 7600, RX 7700 XT, APUs), and the [issues](https://github.com/Helemen7/RedNavi/issues) for the work itself. Testers with a Linux or Hackintosh machine are welcome: the first step, a read-only capture, is in [docs/ADDING_A_GPU.md](docs/ADDING_A_GPU.md).

**Support:** the [RedNavi Discord server](https://discord.gg/7G3bVnKgQM) is the only place where support for this driver is offered, and the only official place to ask for help with it, for any reason. No other Discord server, group or channel is affiliated with RedNavi or supports it.

Goal: a real framebuffer on the card, driven by our own kext (DCN 3.2 display engine), with no GOP, VESA or firmware framebuffer in the way, and then acceleration: RADV (Vulkan) on top of the kext, which runs compute and 3D tests today, and Metal on top of RADV, which has started (the desktop is composed on the GPU on the development machine) and is where we need help.

## Status

**Pre-alpha, 2026-11-10.** Display (2026-10-28): the macOS Sequoia desktop is shown on a real RX 7800 XT, over DisplayPort, through our own kext. The kext loads the card's PSP firmware chain and our own DMCUB display firmware, trains the DisplayPort link, lights the pipe in a mode read from the monitor's EDID (tested from 1024x768 to 1920x1080 at 144 Hz) and scans out a linear framebuffer in VRAM that WindowServer draws into; the resolution and refresh rate can be changed from System Settings while it runs. The picture does not come from the firmware's GOP/VESA framebuffer: without the kext the card's output stays dark.

**Acceleration (2026-11-02):** the kext loads the GFX, MES, SDMA, IMU and RLC firmware through the PSP, starts the MES and maps a compute queue and a graphics queue through it, gives each user-space connection its own GPU address space, and manages 16 GB of VRAM. Mesa's RADV runs on top of it on macOS (a patch set and a bridge in [mesa-bridge/](mesa-bridge/), no libdrm): `vulkaninfo` lists the RX 7800 XT, and test programs run compute dispatches (a burst of 20000 submits, ring saturation, 20000 dependent barriers, five processes at once), draw triangles, and render a scene with a depth buffer, a sampled texture and 4x multisampling that is shown on the monitor through the display surface. A hung queue is reset by the kernel (compute and graphics). All of this is test programs run as administrator on a development machine; the numbers and what is not done are in [docs/COMPAT.md](docs/COMPAT.md) and [docs/M5_MESA_BUILD.md](docs/M5_MESA_BUILD.md).

**Desktop on the GPU (2026-11-07 to 2026-11-10):** with the accelerator kext (`RedNaviAccel2`) and the Metal plug-in (`RedNaviMTL`, Metal on RADV) installed, WindowServer picks its Metal compositor and the desktop is composed on the RX 7800 XT, at up to 144 Hz, with a hardware cursor (DCN cursor plane). This runs on one machine and is not stable: animations can leave old pixels on the screen, frames tear (each frame is copied into the surface the display is scanning), about one frame in ten is late, and a shader is compiled the first time an effect appears. The state, the measurements and the open problems are in [docs/M6_DISPLAY_ACCEL.md](docs/M6_DISPLAY_ACCEL.md).

**The glitches are gone (2026-11-21).** For two weeks the GPU-composed desktop had grey rectangles in window title bars and browser tab strips, and no change to texture uploads, bindings or surface syncing removed them. The cause was the order of blended draws inside one render pass: on RDNA 3 with our RADV bridge, a blended draw could read the colour target before the draws in front of it had written it, so rectangles of the screen came out half drawn. darrenintr found it on an RX 7600 with an offscreen CoreAnimation test compared pixel by pixel against Core Graphics (23 bad frames in 1200 before, 0 after). The same one-barrier fix, ported to the RX 7800 XT, left the desktop clean: Brave, the Claude app, windows and animations all render without a single grey block. Why the hardware needs a barrier that Vulkan's rasterization order should make unnecessary is not known yet; it is off with `RN_VK_BLENDSYNC=0` for anyone who wants to dig.

**Power and Activity Monitor (2026-11-29).** With the graphics clock gating on (`rednavi_gfx_cg=1`) and the memory clock following the display mode, the idle desktop on the RX 7800 XT went from about 180 W socket power to about 64 W at 1920x1080@144 and about 40 W with the memory clock free (measured at 144 Hz, where it flickers, so it stays locked there; free up to 60 Hz). The figures are the card's own SMU metrics. Activity Monitor shows "% GPU" and "GPU Time" per process for programs that load the Metal plug-in. One machine; details in [docs/COMPAT.md](docs/COMPAT.md).

**WebGL in Brave, and Metal in applications (2026-11-28).** On the development machine, applications now render through the Metal plug-in: every Geekbench GPU workload passes, DaVinci Resolve plays video, and Brave, started normally, runs WebGL with hardware acceleration (the WebGL Aquarium demo ran at about 40 frames per second, measured before the surface change below). Two fixes made it usable. The graphics queue no longer hangs when several processes draw: the preamble and the command stream of a frame go to the kernel as one job, a fix darrenintr found and wrote first. And pages no longer flicker while scrolling: outside WindowServer, the card draws into an image in VRAM and copies it to the IOSurface at the end of the same submit, instead of drawing straight into the surface. This is checked by eye on one machine; DaVinci Resolve and Geekbench have not been run again since the surface change, and texture memory grew to about 900 MB in a YouTube scroll test, with one failed texture allocation. Details in [docs/M6_DISPLAY_ACCEL.md](docs/M6_DISPLAY_ACCEL.md).

What this is **not**: Metal is not complete, and only the applications named above have been tried; for Vulkan the only window system integration is a swapchain on a headless surface that owns the whole display (one application at a time, no windows), and video decoding on the VCN reaches only applications that call VideoToolbox themselves (opt-in, see below; AVPlayer and the video wallpaper still decode on the CPU), only partial power management of the GPU (no GFXOFF, no memory clock change above 60 Hz), no interrupts to the CPU (every wait polls). Modes come from the EDID, on one connector at a time (DisplayPort or, with `rednavi_hdmi=1`, HDMI), and the display-mode bandwidth values are borrowed from a 1080p60 capture, so unusual timings may underflow. HDMI uses the pipe the firmware lit (TMDS up to 340 MHz): mode changes, replugging and moving the cable between the two HDMI ports work on the RX 7800 XT with a 1080p monitor, building on darrenintr's Navi 33 port. With `rednavi_dp_switch=3` the cable can also move between HDMI and both DisplayPort connectors: about eight moves across all four ports of the RX 7800 XT worked in one boot (2026-11-30, 1920x1080). This needs `rednavi_dmub_load=1 rednavi_dmub_psp=1` and a build with the DMCUB firmware, because the DMCUB firmware the card boots with never finishes enabling the second DisplayPort connector. Link training often needs a second or third try. The refresh rate can be changed on all four ports (1920x1080 at 60, 120 and 144 Hz tried); on DisplayPort the link keeps the rate it was trained at. With the same boot-args the machine also boots with the cable on DisplayPort and the cable can then move to HDMI; seen on the first DisplayPort connector, not yet on the second. One picture on the first DisplayPort connector needed a replug. There is no multi-monitor or audio. A passive DisplayPort to HDMI cable gives no picture: it needs the connector switched to TMDS (DP++), which is not written. It needs OpenCore, and the framebuffer kext needs SIP off (details below). It can hang the machine. There is no release.

| Milestone | What | State |
|---|---|---|
| M0 | Repo, CI (macOS runner), build scripts | Done, CI green (Debug and Release) |
| M1 | Probe kext: matches `1002:747E`, maps the register BAR, reads the IP discovery table | Done: ran on a real RX 7800 XT, versions recorded in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) |
| M1.5 | Probe stage 2: read-only PSP and SMU mailbox registers | Done: PSP bootloader ready, sOS not running, SMU alive |
| M2a | PSP bring-up and DMCUB load, as opt-in probe stages (PSP firmware chain, secure OS, command ring, `LOAD_TOC`, `SETUP_TMR`, DMCUB via the PSP) | Done on a real RX 7800 XT: the secure OS answers commands, and our DMCUB firmware runs and answers mailbox commands (see [docs/PSP_BRINGUP.md](docs/PSP_BRINGUP.md), [docs/DMUB_BRINGUP.md](docs/DMUB_BRINGUP.md)) |
| M2b | SMU 13 bring-up, and the LinuxKPI-style compatibility layer that replaces the probe's hand-written register code | Started: the compat layer exists with host tests ([docs/COMPAT.md](docs/COMPAT.md)); the SMU answers messages after its firmware is loaded through the PSP. Telemetry, graphics clock gating and a memory clock that follows the display mode are in (2026-11-29); GFXOFF and clock control beyond that are not |
| M3 | Native framebuffer: DCN 3.2 display engine + `IOFramebuffer` | Works on one DisplayPort connector: link training, a pipe state replayed from a Linux capture with the mode-dependent registers recomputed (OTG, DP stream, DTO, plane sizes, DISPCLK), the monitor's EDID modes, and live mode changes through `RedNaviFB` (see [docs/DC_PLAN.md](docs/DC_PLAN.md), [docs/DP_BRINGUP.md](docs/DP_BRINGUP.md)). Missing: more connectors, a real DC port instead of a replay, exact bandwidth (DML) values |
| M4 | GFX11, MES, SDMA 6, GPU VM, user client | **Done for compute and graphics (2026-11-01 and 02)**: PSP-loaded firmware, RLC boot, GART and VRAM page tables, the MES maps a compute queue and the graphics queue (`ADD_QUEUE`), per-connection GPU address spaces (VMIDs 1 to 7, 4-level tables), VRAM allocator (13.5 GB device-local, 78 MB CPU-visible), sequence-numbered fences per queue, DRM-style syncobjs with timelines, queue reset and a 8 s watchdog on both queues, a user client with a versioned struct interface (`tools/rn_test.c` tests it). Details in [docs/COMPAT.md](docs/COMPAT.md). Missing: SDMA through the MES, MSI interrupts to the CPU, GC power management (GFXOFF is held off), the clear-state buffer and golden registers of the RLC, buffers above 1 GB, clearing of device-local buffers before reuse (so the client must be an administrator) |
| M5 | RADV (Mesa) running on macOS through an IOKit backend for Mesa's `ac_drm_*` layer (plan: [docs/M5_PLAN.md](docs/M5_PLAN.md), build and results: [docs/M5_MESA_BUILD.md](docs/M5_MESA_BUILD.md)) | **Works in test programs (2026-11-02)**: RADV builds on macOS (Mesa `bd830ce`, `-Dvulkan-drivers=amd`, ACO), enumerates the card, compiles shaders and runs compute, 3D and multisampled rendering, checked pixel by pixel and on the monitor. Missing: window system integration, many Vulkan features (stencil, blending, filtering, tessellation, ray tracing, video are untested), sparse resources, external memory, performance work |
| M6 | Metal plugin on top of RADV + accelerator kext for WindowServer (plan: [docs/M6_PLAN.md](docs/M6_PLAN.md), kernel side: [docs/M6_ACCELERATOR_STUDY.md](docs/M6_ACCELERATOR_STUDY.md), plug-in side: [docs/M6_METAL_ON_RADV.md](docs/M6_METAL_ON_RADV.md)) | **In progress (2026-11-07)**: `RedNaviAccel2` lets Apple's own `IOAcceleratorFamily2` start on the card and macOS Metal lists the RX 7800 XT as a device (opt-in by boot-arg `rednavi_accel2=3`). The Metal plug-in (`RedNaviMTL/`) runs, through the official Metal API on RADV and verified on the card: compute kernels compiled by Apple's `metal` (AIR translated to SPIR-V by a separate LGPL component), buffers with offsets, textures and samplers, render pipelines with vertex descriptors (`[[stage_in]]`), draws (indexed or not, culling, alpha blending) into textures, passes that only clear, a blit encoder, and textures made from IOSurfaces (by copy, or over the surface's own memory when it is one linear plane); a render target can be put on the monitor through the page flip. **2026-11-07**: WindowServer composes on the GPU for the first time (Metal compositor, CoreAnimation and CoreDisplay's GPU pipe through the plug-in, frames copied into the scanout; transparency seen on the monitor), see [docs/M6_DISPLAY_ACCEL.md](docs/M6_DISPLAY_ACCEL.md). Not stable: WindowServer crashes seconds after the mouse moves, frames glitch, WindowServer must be restarted by hand after the accelerator appears. **2026-11-09 and 10**: one Vulkan submit per command buffer, zero-copy IOSurfaces, CoreDisplay's scanout surfaces rendered in VRAM, a hardware cursor, the display link at the mode's refresh rate. Old pixels after animations and tearing are open. **Not done**: depth and stencil, multisampling, several attachment formats, video decode, a distribution of the translator without LLVM tools |

M4 and M5 give you compute and Vulkan on the card but do not change how the desktop feels; a smooth, GPU-composited desktop needs M6, which is under way: the desktop is composed on the GPU on the development machine, and the rendering glitches are fixed; stability and frame pacing are the open work.

**Possible bug (open).** The picture can freeze and WindowServer is then killed by the watchdog again and again; its commit thread (`rednavi.commit`) waits inside a kext call for a GPU fence, and the queue reset does not bring it back. On the RX 7800 XT this was seen once right after a cable moved between the HDMI ports (2026-11-29; ten later moves did not reproduce it), and watchdog reports with the same waiting thread exist from 2026-11-22 and 2026-11-27, before the ports could be switched, so the cable move is probably not the cause. A shared cause is not proven. If it happens, do not power off: read the `queue-reset` property of the `RedNaviProbe` node over SSH, which records the GPU state at each queue reset.

## Why not Apple's drivers (like CarrizoRed does)?

macOS has no RDNA 3 support at all and Apple's Metal shader compiler has no GFX11 back end, so there is nothing to impersonate. The approach that has been shown to work for an unsupported GPU is the one used by [NullMoth](https://github.com/nullmoth/nvidia-macos-driver) for NVIDIA: host the vendor's open kernel driver inside a kext, run the vendor's Vulkan driver in userspace, translate Metal to Vulkan on top.

For AMD that means: **amdgpu in a kext, RADV (ACO) in userspace, Metal -> SPIR-V translation on top.** See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Hardware this is developed on

ASUS ROG STRIX Z490-G GAMING, i7-10700K, **Intel UHD 630 as the primary display**, Sapphire RX 7800 XT as the development target (PCIe 4.0 x16). See [docs/TEST_MACHINES.md](docs/TEST_MACHINES.md).

The RX 7800 XT is the only board the kext writes to. The RX 7700 XT (same die and device ID, told apart by VRAM size) and the RX 7600 (Navi 33) are in the ASIC table from Linux captures, and the probe stays read-only on them. The RX 7600 has run once on macOS (2026-11-16, on a machine that reports a Mac Pro SMBIOS, thanks to GGBBZZS): the kext loaded, the probe named the card Navi 33 and the IP discovery table it read agrees with the Linux capture in all 39 blocks (`docs/logs/navi33/rx7600-macos/`). That is a read-only result: no display, no firmware and no register writes on that card yet. The RX 7700 XT has not run on macOS (unverified). Reports from other 7000-series owners are welcome.

## Building

Needs macOS with the Xcode command-line tools, or just push to GitHub: `.github/workflows/build.yml` builds Debug and Release on a macOS runner and uploads the kext.

```
sh scripts/bootstrap.sh
make DEBUG=1
```

## Trying it

Load `RedNavi.kext` on a machine where the 7800 XT is **not** the display you depend on. By default the probe only reads:

```
ioreg -rn RedNaviProbe -l -x > probe.txt
python3 tools/decode_discovery.py probe.txt
```

It publishes the IP discovery table (`ip-discovery`), PSP/SMU registers (`mailbox-regs`), MMHUB and DMCUB registers and the VBIOS read from the PCI ROM as properties. `IOLog` output may not show up in `log show` (cause unknown), so read the properties.

The stages that **write to the GPU** (PSP load, ring, TMR, DMCUB load, DisplayPort training, the display replay) are off unless enabled with `rednavi_*` boot-args, and need firmware headers generated locally from linux-firmware (`tools/gen_psp_fw_header.py`, `tools/gen_dmub_fw_header.py`); firmware is not redistributed here. The boot-args are listed in [docs/PSP_BRINGUP.md](docs/PSP_BRINGUP.md), [docs/DMUB_BRINGUP.md](docs/DMUB_BRINGUP.md) and [docs/DP_BRINGUP.md](docs/DP_BRINGUP.md). They can hang the machine: use a system whose display does not depend on this card, with a USB copy of your EFI.

### Vulkan (RADV)

Needs `boot-args` for the acceleration stages (`rednavi_mes_step=5 rednavi_gc_init=1 rednavi_gc_awake=1 rednavi_mmhub=1`, plus `rednavi_gfx_queue=1` for the graphics queue; the full list is in [docs/COMPAT.md](docs/COMPAT.md)), the firmware headers for the GC, MES and SDMA files (`tools/gen_gc_fw_header.py`), and an administrator account. The Mesa side is built from a Mesa checkout with `mesa-bridge/patches/0001-radv-darwin-iokit.patch` (recipe in [docs/M5_MESA_BUILD.md](docs/M5_MESA_BUILD.md)); `mesa-bridge/tools/` has the ICD manifest and run scripts. Then `vulkaninfo`, and the programs in `mesa-bridge/test/`: `vk_dispatch` (compute), `vk_stress` (bursts, barriers, VRAM), `vk_draw` (a triangle), `vk_present` (a triangle, `scene` for depth, texture and 4x MSAA, `spin` for an animation) and `vk_swapchain` (the cubes through `VK_KHR_swapchain`). `tools/desktop_test.sh` deploys the kext to a test machine over SSH, reboots it and runs the kernel-level tests of `tools/rn_test.c`.

### The framebuffer

With `rednavi_fb=1` (and `rednavi_dcn_replay=14`) the probe publishes where the scanout surface is, and a second kext, `RedNaviFB.kext`, hands it to WindowServer. It is a separate kext because it links against IOGraphicsFamily, which lives in the system kernel collection, so OpenCore cannot inject it. Install it through the auxiliary kernel collection (SIP off, `codesign -f -s -`, `kmutil load -p`), as described in [docs/DP_BRINGUP.md](docs/DP_BRINGUP.md). If macOS also shows a second, nameless display, that is the stock firmware boot framebuffer, not a second output. Boot-arg `-wegnoigpu` (WhateverGreen) switches the Intel iGPU off so the card is the only display.

**Linux owners (no macOS needed):** `sudo python3 tools/linux_collect.py` from a text console with the monitor lit writes one `rednavi_report_*.tar.gz` (IP blocks, connectors, amdgpu log lines, the display registers of the connector that is lit; no EDID, no serial numbers) to attach to an issue.

Please post decoded output in an issue, together with your board and BIOS settings (Above 4G Decoding, Resizable BAR).

## Credits & Contributors

- **Helemen7** — Project founder, kernel display architecture, Metal/RADV translation layer.
- **Frame121** — Navi 33 (RX 7600) Linux IP-discovery capture, directory layout parsing, and test evidence.
- **Naessah** — Strix Halo (Ryzen AI Max+ 395 / Radeon 8060S) RDNA 3.5 live IP-discovery capture, UMA APU architecture, and hardware evidence.
- **GGBBZZS** — RX 7600 (Gigabyte, Navi 33) Linux captures: IP discovery, firmware answers and the HDMI display and plane registers from a text console, and the project logo; the first macOS run on an RX 7600 (Mac Pro SMBIOS), which confirmed the Navi 33 IP discovery table on macOS.
- **darrenintr** — The AIR to SPIR-V translator library the Metal plug-in loads, the Navi 33 (RX 7600) desktop work, the diagnosis of the boot hang on machines without an iGPU (the probe took the IOFramebuffer slot on boards it drives no display on), and the find that ended the glitches of the GPU-composed desktop: blended draws in one pass need an explicit colour barrier on this stack, found with an offscreen CoreAnimation test checked pixel by pixel against Core Graphics. Also the cause of the trails of the minimize animation: RADV set the attribute ring's BIG_PAGE although our page tables use 4 KB pages, which corrupts draws that span more than one NGG workgroup (gone on the RX 7800 XT as well). And the fix for the graphics queue hang that blocked WebGL: the preamble and the command stream of a frame are submitted as one job, so another process's job cannot run between them (their commit of 2026-11-19, "Submit the preamble and the command stream of a frame as one job", ported to the RX 7800 XT on 2026-11-28). Their SMU telemetry, clock control and display P-state work on Navi 33 was the reference for the power management on the RX 7800 XT. HDMI on the RX 7800 XT is built on their Navi 33 port ([RedNavi_navi33](https://github.com/darrenintr/RedNavi_navi33)): the I2C read of the EDID is ported from it, and the mode change and replug on the firmware's pipe (the DMUB commands and the order of the steps) follow it. For the switch to DisplayPort, their 60-byte transmitter command was a reference next to the Linux trace of this card. For the iOS Simulator (CoreSimulator), the vertex-only pipelines with rasterization off and the vertex buffer indices up to 30 follow their `RedNavi_navi33` code (2026-12-02; not run on hardware yet). GPU video decoding is theirs too: the VideoToolbox bridge (`RedNaviMTL/rn_vt_bridge.m`), the FFmpeg Vulkan Video decoder (`RedNaviVideo/`, `scripts/build_video_ffmpeg.sh`) and the VCN 4.0 user-space submission with the MMHUB mirror of the VM contexts follow their `RedNavi_navi33` work, ported to the RX 7800 XT on 2026-12-07.
- **porcelainhorse** — RX 7700 XT (Gigabyte, Navi 32) Linux captures: IP discovery, raw DRM info, DisplayPort registers, and linear scanout plane registers from a text console.


## Support & Beta Access

RedNavi is built from scratch in my spare time. If this driver saves you time or gets your RDNA 3 GPU running on macOS, consider supporting ongoing development (VCN hardware video, Metal 3/4, RADV performance, and support for additional Navi 3x cards).

Supporters get the **`@Beta Tester`** role on our [Discord server](https://discord.gg/7G3bVnKgQM), which gives:

- **Early builds:** prebuilt experimental `.kext` / `.bundle` builds, before they reach `main` or a public release.
- **Priority hardware debugging:** your logs, crash reports and test results are looked at first, in a private channel.
- **A say in what comes next:** early notice of the roadmap, and your hardware gets weight when choosing which cards and features to bring up.
- **Credit:** your name (or handle) in the [Supporters](#supporters) list below, if you want it there.

Donation addresses:

- **USDC / USDT / ETH (Base, Arbitrum, Polygon, Ethereum ERC-20):**

  `0x4aA37E3E46D701170343AdCA994A3e35E811e8ed`
- **Bitcoin (BTC — Native SegWit):**

  `bc1q9x2sgt4athxradgsq3fpmflvgjxyn5y3j53t6u`
- **Solana (SOL):**

  `FdeMwZ7pqbk8bWuJGsxxZ5286cW9qNzy9c1tBzqqbehg`

*To claim your `@Beta Tester` role after donating, DM me your transaction hash (TXID) on Discord (@Helemen7), and tell me whether and how you want to be listed.*

The addresses above, in this README on `github.com/Helemen7/RedNavi`, are the only official ones; nobody from the project will ever send you a different address in a DM. Beta builds are experimental, like the rest of the driver: they can hang or crash your machine, and support does not change that. The source code stays open under the BSD-3-Clause licence for everyone.

### Supporters

Thank you to everyone who supports RedNavi:

- *Your name here.*

## Contributing

We want contributors. Good first areas, each of which will get an issue:

- LinuxKPI-style compatibility layer for XNU (memory, locks, workqueues, dma-fence, firmware loading)
- PSP 13 / SMU 13 bring-up
- DCN 3.2: switching to the other DisplayPort connectors, and a second display pipe for several monitors
- SMU 13 power management: GFXOFF, the graphics clock at idle, memory clock changes above 60 Hz
- DisplayPort hot-plug, DP++ adapters, cursor sizes and modes other than the tested one
- Other cards: the path is in [docs/ADDING_A_GPU.md](docs/ADDING_A_GPU.md); the Navi 32 constants that still have to move behind the ASIC table are listed there (issue #7)
- SDMA through the MES, interrupts (MSI/IH) to the CPU, GC power management (GFXOFF) (finishing M4)
- Vulkan feature coverage on RADV: stencil, blending, filtering and mipmaps, indexed draws, more formats, uniform buffers; bug reports with a test program are as useful as fixes (M5)
- The Metal side (M6): the AIR to SPIR-V translator, depth and stencil, old pixels and tearing in the composed desktop, frame pacing, and hardening of the accelerator kext (the swap chain for Vulkan already works)
- Decoding the IP discovery dump (`tools/`)

Please do not copy code from projects with restrictive licences (NullMoth's kexts and plugin are PolyForm Noncommercial). The Metal translator in that project is LGPL-3.0 and may be reused as a separate component.

## License

BSD-3-Clause for the code in this repository. Register definitions and behaviour taken from the Linux amdgpu driver are MIT, see [NOTICE](NOTICE).

GPU firmware is not included. It comes from linux-firmware under `LICENSE.amdgpu`, which allows redistribution in binary form only, with AMD's notice reproduced, and forbids reverse engineering, decompilation and disassembly. That is why firmware is never committed here and each user generates local headers from files they fetch themselves.
