# Test machines

## Primary development machine

| Item | Value |
|---|---|
| Board | ASUS ROG STRIX Z490-G GAMING, BIOS 3001 |
| CPU | Intel Core i7-10700K (Comet Lake) |
| RAM | 16 GB |
| Primary display | Intel UHD 630, `8086:9BC5` |
| Target GPU | Sapphire Radeon RX 7800 XT, `1002:747E`, subsystem `1DA2:D475`, rev `C8` |
| Link | PCIe 4.0 x16 (bus 3, device 0, function 0 on Windows) |
| Windows driver | 32.0.31041.1004 |

macOS (Sequoia 15.8.2) is booted on this machine through OpenCore. For most experiments the UHD 630 drives the screen, so the 7800 XT is free and panics can be read. Once the framebuffer works, `-wegnoigpu` (WhateverGreen) switches the iGPU off and the 7800 XT is the only display; keep SSH (Remote Login) enabled and a USB copy of the EFI without the kexts for that case. The machine boots macOS first and auto-mounts the EFI, so kext updates and logs can be handled remotely. Boot-args: `-v debug=0x100 keepsyms=1` plus the `rednavi_*` ones (for acceleration also `rednavi_mes_step=5 rednavi_mes_clean=1 rednavi_gc_init=1 rednavi_gc_awake=1 rednavi_mmhub=1 rednavi_gfx_queue=1`) (no `-wegnoegpu`); OpenCore file logging is on. With `-wegnoigpu` the 7800 XT is the only display: if the monitor is off at boot the machine does not come up on the network, so keep it on during tests. The internal EFI auto-mounts at `/Volumes/EFI` when booted from the internal disk, but its disk number moves when USB sticks are plugged in (`disk0s1` with none, `disk3s1` with the Linux and emergency sticks in). Before writing to it, identify it by what it is, not by its number: `diskutil info /Volumes/EFI` must say `Device Location: Internal` and `EFI/OC/config.plist` must carry the `rednavi_*` boot-args. The EFI of the stick is external; the EFI of the other internal disk (Windows) has no `EFI` folder. A kext that fails to link or load freezes the boot on the test screen: boot the stick, fix the internal EFI over SSH, reboot.

## Monitor connection

The monitor must be on a DisplayPort input, on the connector the board row names (`docs/ADDING_A_GPU.md`). With a passive DisplayPort to HDMI cable the screen stays black before the splash (2026-11-10, this machine): the DPCD read over AUX gets no answer, so there is no EDID and no link training. Such a cable needs the connector driven as TMDS (DP++ dual mode), which the driver does not do. SSH still works in that state.

## To collect before running anything on macOS

- [x] Above 4G Decoding / Resizable BAR state in the BIOS: Resizable BAR ON. VRAM is 16 GB.
- [ ] VBIOS dump (GPU-Z), optional
- [x] IP discovery: read by the probe from VRAM (no Linux needed), see `docs/ARCHITECTURE.md`
- [ ] ACPI VFCT table presence

## The splash screen

Until WindowServer draws the desktop, the monitor shows the RedNavi splash (`assets/splash_1920x1080.png`, by Helemen7, embedded run-length encoded in `RedNavi/splash_1920x1080.h` by `tools/gen_splash.py`) in the 1920x1080 mode. It sits where the colour test pattern was and means the same: a screen that stays on it is a boot that did not go on (a kext that did not link, a hang). Boot-arg `rednavi_testpattern=1` brings the test pattern back, which is what to use when checking pitch, offset or format. Other modes still get the test pattern until a splash exists for them.

## After a hang on the splash

A boot that stops on the splash with no SSH keeps nothing in RAM. What survives a power cycle are the NVRAM breadcrumbs the kexts write, and the previous boot's values are copied by `RedNaviProbe::start()` before the new boot overwrites them. **Read them after the first boot that follows the hang, and do not reboot again before:** a second boot replaces `*-prev` with its own trace.

```
nvram rednavi-trace-prev rednavi-trace-accel-prev rednavi-trace-dmcub-prev rednavi-trace-modeset-prev rednavi-trace-gpu-prev rednavi-trace-beat-prev
```

| Variable | What it holds |
| --- | --- |
| `rednavi-trace` | the last stage of `RedNaviProbe::start()` (`start: hdmi`, `start: dmcub`, ...) and of the live mode changes |
| `rednavi-trace-accel` | the last stage of `RedNaviAccel2::start()` (`accel2 start: ...`, with the parts of the family's start that call us) and, after it, the step of the display bring-up that was about to run (`bring-up: ...`). `bring-up: done` is a complete one. `accel2 start: done` means the bring-up never began: the family did not make a display pipe, or did not return from making it. `bring-up: enter` means it was waiting for the pipe |
| `rednavi-trace-gpu` | after `start: done`, with the uptime in ms: the first graphics and compute job, DisplayPort mode sets, queue resets, programs that closed with a job still running (the first 240 characters of the boot) |
| `rednavi-trace-beat` | written every 5 s for the first 3 minutes: the last uptime at which the kernel still ran, frames shown, connections, queue resets. A beat that goes on to 3 minutes on a dead screen means that the kernel was alive |
| `rednavi-trace-dmcub` | the result of each load of the driver's DMCUB, both attempts in one value: `attempt 1: running after 557 ms`, or `attempt 1: failed, no DMCUB after N ms; attempt 2: ...` (`failed, firmware's DMCUB kept` when nothing was touched yet) |
| `rednavi-trace-modeset` | the last HDMI mode set: written at its start as `<caller> <mode>: started` (so a hang inside it names the caller and the mode, and `rednavi-trace` the step) and at its end with who asked (`ws` for WindowServer, `hpd` for the hot plug poll), the mode, `ok 0` or `failed step N` (the `failAt` number in `hdmiProgram`), whether the DMCUB was up and how many commands it did not consume in time. `disabled: no DMCUB` if the mode sets were switched off at boot |

The unified log of a boot that hung ends a second or two after the hang: `log show` with `--start`/`--end` around the boot time shows only what the kernel had written to disk, and the OpenCore log file of that boot can be empty. Use `/usr/bin/log`: `log` is a shell builtin in zsh. If the next boot hangs too, boot the backup stick (it does not load the kexts) and run `nvram` there: the unprefixed variables still hold the hung boot's values.

**What the 2026-12-02 hang left** (07:47 boot, power cycled, read at 07:58): `rednavi-trace-prev` = `hdmi: done, failed`, `rednavi-trace-accel-prev` = `accel2 start: done`. So a mode set (`hdmiProgram`) had run to its end with one of its checks failed, and the number of the check was lost, because it lived only in the property `hdmi-modeset-last`. The cause was never established. The DMCUB state and the caller were not recorded either, which is why the variables above were added. `docs/logs` has no record of that boot: the machine was not reachable.

What the code allowed (read, not observed): `loadDmcub` stops the firmware's DMCUB before the driver's is known to run, and nothing checked the result, so a driver DMCUB that did not come up left every later mode set failing at step 2 or 3; `dmubSend` gave up after 1 s and the following `hdmiCmd` after 50 ms, so one slow command could fail every later one; a plain HDMI replug was tried once; the EDID read over I2C at boot was tried once. Branch `fix/boot-hang-hardening` changes these (two DMCUB loads, mode sets and hot plug switched off if none runs, `hdmiCmd` waits as long as `dmubSend`, a second mode set after a failed replug and, if that fails too, up to three rounds of retries from the poll (`hdmi-fail-rounds`), three EDID reads). **Verified on the RX 7800 XT, one boot, 2026-12-02: the driver's DMCUB came up on the first try (`attempt 1: running after 557 ms`), the desktop came up and `hdmi-modeset-last` is ok. None of the failure paths ran, so they are not verified: the second load, the switch-off with no DMCUB, the longer wait and the extra mode set.**

`RedNaviAccel2` now registers its service as soon as `AMDRedNaviFB` is registered, not at the 90 s fallback (`registerService called (framebuffer registered)` at 15.7 s of the boot, 102 s before). The display pipe is still created about 104 s into the boot (`createDisplayPipe` at 104.7 s), so the time to the desktop did not change: something other than the registration decides when WindowServer asks for the pipe, not found.

## Rollback over SSH: `scripts/rn_rollback.sh`

Before a test that can take the desktop's picture or WindowServer with it (the Metal plug-in registered in WindowServer's process, `rednavi_accel2=3`), the way back must exist and have been used once. `scripts/rn_rollback.sh` reads and changes the boot-args in the OpenCore config of the internal EFI over SSH, always after a backup (`config.plist.pre-rollback-<date>`, never overwritten), and puts a backup back. It needs no sudo on the desktop (the EFI is writable by the user) and it only accepts an EFI that is internal and whose config has the rednavi boot-args. Commands: `status`, `backup [TAG]`, `set ARG=VALUE ...`, `unset NAME ...` (a name ending in `*` is a prefix), `safe` (`rednavi_accel2=2`: the accelerator answers Metal's questions but is not registered, WindowServer is untouched), `off` (removes `rednavi_accel2*`), `restore [FILE]`, `processes` (stops the test programs), `root-help` (the commands that need the desktop's password), and `-n` in front of a command to show what it would do. A boot-arg change applies at the next boot: the script does not reboot, and what needs root (restarting WindowServer, rebooting, removing the installed bundle or kext) is printed by `root-help`, not done.

Tested on the desktop on 2026-11-05: `status`; every changing command with `-n` (the new boot-args differ from the current ones only in `rednavi_accel2`); `safe` followed by `restore`, after which `config.plist` is byte for byte the file it was before (same md5); `processes`. Not tested: a reboot with the changed config (nothing was rebooted), and `off`/`unset` for real. If the desktop does not answer over SSH at all, nothing here helps: power-cycle, boot the USB stick with the OpenCore EFI without the kexts, then `scripts/rn_rollback.sh safe` or `restore` works over SSH again.

## The firmware framebuffer (`.Display_boot`)

The stock `IONDRVFramebuffer` the firmware leaves on `GFX0` has no accelerator, and macOS lists it as a second "Display" with the monitor's serial number. **It is never created now: the probe takes the `IOFramebuffer` match category on the PCI device before `IONDRVSupport` can (verified on the desktop, macOS 15.8.2, 2026-11-05: no `IONDRVFramebuffer` in the registry, one display in CoreGraphics and in System Information, no panic, `boot-fb-removal: found 0`).**

How: `IONDRVSupport` (`com.apple.iokit.IONDRVSupport`, in the system kernel collection, so it cannot be removed or blocked from OpenCore) has three personalities for `IONDRVFramebuffer` with `IOMatchCategory = IOFramebuffer` (two matching the node name `display`, probe score 20000, one matching the PCI display class, score 0). In IOKit a provider can have only one active client per match category, and the first to attach wins. The probe's personality in `RedNavi/Info.plist.in` now has `IOMatchCategory = IOFramebuffer` and `IOProbeScore = 30000` (it was 1000), so `RedNaviProbe` takes the slot on `GFX0` and the stock framebuffer is never matched. It is a change to the plist only; `RedNaviFB` matches the probe's property, not the PCI device, and is not affected. The boot console is not affected either (it is not an IOFramebuffer).

What was tried before, and why it is not the fix:

| tried | result |
|---|---|
| `rednavi_kill_boot_fb=2` (terminate only its `IODisplayConnect`) | the framebuffer is still listed as a display |
| `=1` and `=3` (`IOFramebuffer::terminate`, also after terminating its `AppleUpstreamUserClientDriver`) | **kernel panic**: `IOFramebuffer::terminate` terminates the children first and only then delivers `kIOFBNotifyTerminated`, and the notifier of `AppleUpstreamUserClientDriver` outlives its target (panic reports of 2026-10-29 and 2026-11-05) |
| `=4` (`IOService::terminate`, which skips the notification; still in `RedNaviFB`, finds nothing now) | no panic and one display in System Information, but **WindowServer starts about 11 s into the boot and the removal came at about 16 s**: WindowServer kept the display (unit 0, vendor "unkn") as a second active display in CoreGraphics on some boots, because it never got the termination notification |
| the same removal from the probe at 100 ms | **boot stuck at the splash screen, twice, and no panic report was written** (a crash too early to reach the disk); abandoned and the code removed |
| a user-level disable (`SLSConfigureDisplayEnabled`) or a mirror at login | not done: it hides the display, it does not stop it from existing |

`rednavi_kill_boot_fb` (mode 4 by default, `=0` to keep) stays in `RedNaviFB` as a fallback for a machine where the match category does not work. To undo the category change in an installed EFI: put back `Info.plist` (`IOProbeScore` 1000, no `IOMatchCategory`); on the desktop the old file is `EFI/OC/Info.plist.RedNavi.pre-category`. `rednavi_keep_boot_fb` is read by nothing.

## RX 7600 evidence machine (Linux only)

| Item | Value |
|---|---|
| Board | GIGABYTE A620M S2H |
| CPU | AMD Ryzen 5 7500F |
| RAM | 32 GB DDR5 |
| Target GPU | PowerColor Radeon RX 7600, Navi 33, 1002:7480, subsystem 148C:2421, rev CF |
| OS | CachyOS Linux, x86_64 |
| Kernel | 7.3.1-1-cachyos |
| Role | Linux read-only IP Discovery and DRM_AMDGPU_INFO evidence only; no RedNavi macOS run has been performed on this machine |

This machine is the contributor's hardware for the Navi 33 evidence under docs/logs/navi33/rx7600-frame121/. The monitor is connected over DisplayPort. No macOS probe, firmware bring-up, register writes or GPU queue submission is claimed for this machine.

## RX 7600 macOS machine (Mac Pro SMBIOS)

| Item | Value |
|---|---|
| Machine | Reports a Mac Pro SMBIOS; the real board, CPU and macOS version are not reported yet |
| Target GPU | AMD Radeon RX 7600, Navi 33, `1002:7480`, subsystem `1458:242B` (Gigabyte), rev `CF`, PCI node `GFX0` at 3:0:0 |
| PCIe | Link status 0x1084 read from the node: 16 GT/s (Gen 4), x8. BAR0 (VRAM aperture) is 256 MB at 0x4000000000: the card is not using a resizable BAR under macOS |
| Display | HKM 27" 1920x1080 at 165 Hz over HDMI (as reported). The tester uses the Intel UHD 770 iGPU for display, so the screen does not depend on the RX 7600 |
| BIOS | Above 4G Decoding enabled, Re-Size BAR disabled (as reported), which matches the 256 MB BAR0 |
| Role | Contributor hardware for the first macOS run on Navi 33, under `docs/logs/navi33/rx7600-macos/`. Read-only probe only: no boot-arg set, no firmware bring-up, no register writes, no GPU queue submission is claimed. |

Result (2026-11-16): `RedNavi.kext` loaded and matched, `asic` property Navi 33 / AMD Radeon RX 7600, and the IP discovery table read on macOS agrees with the Linux capture of the same board in all 39 blocks (`tools/compare_discovery.py`: SAME). The VBIOS property of the original `ioreg` output is left out of the committed log.

## RX 7600 macOS machine (Ryzen, no iGPU)

| Item | Value |
|---|---|
| CPU | AMD Ryzen 5 5500F (6 cores, 12 threads), no integrated graphics |
| RAM | 24 GB |
| SMBIOS | `MacPro7,1`, OpenCore 1.0.8 |
| Target GPU | AMD Radeon RX 7600, Navi 33, `1002:7480`, subsystem `1458:242B` (Gigabyte), rev `CF`, x8 link |
| Display | One 1920x1080 monitor, up to 180 Hz, on DisplayPort (HBR2 x4). The card is the only display |
| OS | macOS 26.7.5 (25G450) |
| Role | Contributor hardware for the RX 7600 with the GPU-drawn desktop |

Result (2026-12-30, kexts and Metal plug-in from 7d1b1804, built with only the Navi 33 firmware headers, no `rednavi_*` boot-arg): `rednavi-defaults` `Yes`, `ladder33` `rung4-done`, `gfx-test` `ok` 1, `gfx-queue-ready` `Yes`. macOS reports Metal 3 and `mtl_probe` lists the card; the desktop runs at 1920x1080 and 144 Hz (`dcn321-modeset-last` `ok` 1, `underflow` 0). Several starts came up. `vcn-skip` says that the build has no VCN firmware. Not run: the common release folder, the `rt_*` tests, hours of use, sleep, a second monitor, HDMI.

## Ryzen AI Max+ 395 / Radeon 8060S test machine

| Item | Value |
|---|---|
| Board | ASUS ROG Flow Z13 2025 (GZ302EA-DRU161W) |
| CPU | AMD Ryzen AI Max+ 395 (16 cores, 32 threads, Zen 5) |
| RAM | 128 GB LPDDR5X UMA @ 8000 MHz (256-bit bus, 256 GB/s) |
| Target GPU | AMD Radeon 8060S Graphics (Strix Halo APU, GFX1151 / RDNA 3.5), `1002:1586`, subsystem `1043:1FB3`, rev `C1` |
| Display | TL134ADXP03 (2560x1600 @ 60 Hz eDP internal panel, 16:10) |
| OS | macOS Sequoia 15.8.2 (24H232), x86_64 |
| Role | Contributor hardware for the Strix Halo RDNA 3.5 evidence under `docs/logs/strix-halo/flow-z13-naessah/`. Read-only IP Discovery capture only. No firmware bring-up, register writes or GPU queue submission is claimed for this capture. |

## RX 7700 XT evidence machine (Linux only)

| Item | Value |
|---|---|
| Target GPU | Gigabyte Radeon RX 7700 XT 12GB, Navi 32, `1002:747E`, subsystem `1458:2414`, rev `FF` (from `lspci` in `system.txt`, `ip_discovery.txt` header, and `amdgpu_dmesg.txt`), 54 active CUs (from `SE 3, SH per SE 2, CU per SH 10, active_cu_number 54` in `amdgpu_dmesg.txt` and `DEV_INFO` `0x36` in `amdgpu_info_raw.txt`), 12272M VRAM, 16384M BAR |
| Displays | `DP-1` (3840x2160 @ 144 Hz -> `SYMCLKA` / `DIG0`, non-stock: booted with `drm.edid_firmware=DP-1:edid/custom_edid.bin amdgpu.dcfeaturemask=0x10`), `DP-2` (2560x1440 @ 144 Hz -> `SYMCLKB` / `DIG1`) |
| Link | PCIe 4.0 x16 (bus 3, device 0, function 0) |
| OS | Ubuntu 24.04.5 LTS, x86_64 |
| Kernel | 7.0.0-43-generic |
| Role | Linux read-only IP Discovery, DCN pipe and DRM_AMDGPU_INFO evidence only; no RedNavi macOS run has been performed on this machine |

This machine is the contributor's hardware for the Navi 32 RX 7700 XT evidence under `docs/logs/navi32/rx7700xt-gigabyte/` (see `docs/logs/navi32/rx7700xt-gigabyte/README.md` for generation commands and privacy redactions). Both monitors are connected over DisplayPort. **Note:** the kernel command line in `amdgpu_dmesg.txt` includes `drm.edid_firmware=DP-1:edid/custom_edid.bin amdgpu.dcfeaturemask=0x10`, so the `DP-1` modes and pipe state may not be those of a stock boot and should not be used as default reference data. No macOS probe, firmware bring-up, register writes or GPU queue submission is claimed for this capture.
