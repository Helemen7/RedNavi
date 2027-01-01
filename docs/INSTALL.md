# Installing RedNavi

For a **Radeon RX 7800 XT**, **RX 7700 XT**, **RX 7600** or **RX 7600 XT** (the last two are both PCI `1002:7480`), on macOS Tahoe or Sequoia booted with OpenCore. One release folder is for all of them: the driver recognises the card and turns on what that card needs. No other card works.

> RedNavi is experimental. It writes to the GPU from the kernel and can hang the machine. Do not start without the USB stick of step 1.

What each card has seen:

| Card | State |
|---|---|
| RX 7800 XT | The development machine: Sapphire card, ASUS Z490-G, i7-10700K, macOS 26.7.3 (earlier versions also on 15.8.2). |
| RX 7700 XT | Runs on one tester's card with this common folder: macOS 26.7.5, 3440x1440 at 60 Hz on DisplayPort (2026-12-27). Since 2027-01 the driver no longer waits 30 seconds before it starts the accelerator, and the GPU draws the desktop from the login screen on. If the start hangs, the boot-arg `rednavi_accel2_delay=30` brings the wait back: the CPU then draws the desktop until you log in and run `sudo killall -9 WindowServer` once. That command ends the session, so save your work first. |
| RX 7600 | Builds made for this card alone run on testers' cards, the last one from 7d1b1804 on macOS 26.7.5, 1920x1080 at 144 Hz on DisplayPort (2026-12-30). Hardware video decoding was not in those builds; H.264, HEVC, VP9 and AV1 were checked on one card with kexts from this tree (2026-12-31). |
| RX 7600 XT | Runs on one tester's card on macOS 26.7.5, two 1080p monitors, built from bf5988f with #144 and #145 (2026-12-31). Their EFI sets `rednavi_dcn321_dp=1 rednavi_multipipe=2`; a start without boot-args is not confirmed. |

**The common folder has run on the RX 7800 XT and the RX 7700 XT (2026-12-27), not yet on the RX 7600.** On the development machine the kexts were approved over SSH (see [Without the Allow button](#without-the-allow-button)), so the Allow button of step 3 is **not tested** either.

You need the release folder. It contains `RedNavi.kext`, `RedNaviFB.kext`, `RedNaviAccel2.kext`, `RedNaviMTLDriver.bundle` and `install.sh`. To make it yourself, see [Building the release folder](#building-the-release-folder).

## 1. Prepare the way back

1. Copy your **working** EFI to a USB stick, and boot from the stick once to check it. Leave RedNavi off that stick.
2. Turn on System Settings > General > Sharing > **Remote Login**, so you can still get in over SSH if the screen stays black.
3. In the BIOS: **Above 4G Decoding** on, and the graphics card (PEG/PCIe) as the **primary display**.
4. Connect **one** monitor to the card and keep it on during every boot. The BIOS logo must appear on it. Use HDMI or DisplayPort, not a passive DisplayPort-to-HDMI cable.

## 2. Prepare OpenCore

In `EFI/OC/config.plist`, under `NVRAM > Add > 7C436110-AB2A-4BBB-A880-FE41995C9F82`:

1. Set `csr-active-config` to `FF0F0000`. This turns System Integrity Protection off.
2. Add `amfi_get_out_of_my_way=1 ipc_control_port_options=0` to `boot-args`. Without the second one, Firefox and some Electron programs can be killed at launch when SIP and AMFI are off (`EXC_GUARD`, `GUARD_TYPE_MACH_PORT`).
3. If the CPU has integrated graphics, also add `-wegnoigpu` (it needs WhateverGreen.kext).
4. Remove every `rednavi_...` boot-arg left from an earlier test.

Check that `NVRAM > Delete` lists `csr-active-config` and `boot-args` under the same UUID, so the new values replace the old ones. **Restart.**

## 3. Install the macOS part

In Terminal:

```
cd ~/Downloads/RedNavi        # the release folder
sudo sh install.sh
```

macOS can refuse to load the new kexts at once and still prepare them for the next start; the script waits up to two minutes for that. If it then asks you to approve the kexts: System Settings > Privacy & Security > **Allow**, then run the same command again. If macOS asks for a restart after Allow, restart and then run it again.

Go on only when it ends without an error. **Do not do step 4 first:** without the macOS part, step 4 gives a boot with no picture.

## 4. Add RedNavi.kext to OpenCore

1. Copy `RedNavi.kext` to `EFI/OC/Kexts`.
2. Add it to `Kernel > Add` in `config.plist`, after Lilu and WhateverGreen: `BundlePath` = `RedNavi.kext`, `ExecutablePath` = `Contents/MacOS/RedNavi`, `PlistPath` = `Contents/Info.plist`, `Arch` = `x86_64`, `Enabled` = `true`. (ProperTree: File > OC Snapshot does this.)
3. **Restart.** Wait about a minute after the splash screen before you judge the result.

## 5. Check

```
ioreg -rn RedNaviProbe -l | grep rednavi-defaults
system_profiler SPDisplaysDataType
```

The first must say `"rednavi-defaults" = Yes`. The second must show your card with Metal support and your monitor. Resolution and refresh rate are in System Settings > Displays.

Hardware video decoding (H.264 and HEVC; VP9 and AV1 were checked on the RX 7600 and the RX 7700 XT; not tried on the RX 7600 XT) needs nothing more: `ioreg -rn RedNaviProbe -l | grep vcn-ready` says `Yes` when it is available.

## If something goes wrong

If a boot stops at the splash or stays black:

1. Wait two minutes, then take a photo of the whole screen, including the bottom right corner.
2. Power off and boot from the backup EFI on the USB stick. Do not boot with RedNavi again before step 3: that boot would overwrite the marks the stopped boot left in NVRAM.
3. In the release folder, run `sh collect.sh --no-test` and send the zip it leaves in your home folder, together with the photo.
4. Still from the USB stick, add **`rednavi_safe=1`** to the `boot-args` of the internal EFI and restart from the internal disk.

| What you see | What to do |
|---|---|
| Allow does not appear, or `install.sh` keeps saying "not loaded yet" | Run the command under [Without the Allow button](#without-the-allow-button). |
| It does not boot with `rednavi_safe=1` either | Boot the USB stick and disable `RedNavi.kext` in the internal `config.plist`. |
| `"rednavi-defaults" = No` | The line `rednavi-defaults-why` says why: another card, a build without firmware, or `rednavi_safe=1`. |
| The desktop is drawn wrongly, or a program crashes that worked before | Try the old Metal plug-in ([below](#the-two-metal-plug-ins)) and say in the report which of the two is wrong. |
| RX 7600: black screen or flicker after changing the resolution | Add `rednavi_dcn321_modeset=0` to `boot-args`: the driver then stays at the resolution the BIOS started. |
| A fast mode of a DisplayPort monitor is missing in System Settings (for example 3440x1440 at 120 or 240 Hz) | Modes above 340 MHz pixel clock are off by default. Add `rednavi_dp_modes=1` to `boot-args` and restart. Tested on one RX 7700 XT with one monitor. macOS applies the chosen mode again at every start, before the login: if the screen then stays black, remove the boot-arg with the USB stick. |
| No `RedNaviProbe` at all | OpenCore did not load the kext: check step 4. |
| The second DisplayPort connector does not work | Look for `dmub-skip` in the first command's full output: this build was made for a card with another VBIOS size. Use another connector, or rebuild (below). |

`rednavi_safe=1` makes all RedNavi kexts do nothing: macOS uses the firmware's plain framebuffer, without acceleration. Remove it to turn RedNavi on again. Other switches are in [BOOT_ARGS.md](BOOT_ARGS.md).

Report problems on [Discord](https://discord.gg/7G3bVnKgQM) with the zip that `sh collect.sh` (in the release folder) leaves in your home folder; after a boot that went wrong use `sh collect.sh --no-test`. It contains no VBIOS image, EDID or serial numbers.

## The two Metal plug-ins

`RedNaviMTLDriver.bundle` holds two. The new one is in use after the installation; the old one is the way back:

```
sudo sh install.sh --old-plugin     # then restart
sudo sh install.sh --new-plugin     # back to the new one, then restart
```

If the window server ends within 45 seconds twice in a row with the new one, it gets the old one by itself at the next start and keeps it. `sudo sh install.sh --new-plugin` makes it try again. Restarting the Mac twice within 45 seconds of the login screen counts as well.

## Without the Allow button

With SIP off, this builds the kext collection directly. Run it after `install.sh`, then go on with step 4:

```
sudo kmutil create --allow-missing-kdk -n aux \
  -B /System/Library/KernelCollections/BootKernelExtensions.kc \
  -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
  -A /Library/KernelCollections/AuxiliaryKernelExtensions.kc \
  -r /Library/Extensions -r /Library/Apple/System/Library/Extensions \
  -b org.rednavi.RedNaviFB -b org.rednavi.RedNaviAccel2
```

Other third-party kexts in `/Library/Extensions` need a `-b` with their identifier too, or they no longer load. `kmutil inspect -A /Library/KernelCollections/AuxiliaryKernelExtensions.kc` lists the current ones.

## Updating

Replace `RedNavi.kext` in `EFI/OC/Kexts`, run `sudo sh install.sh` from the new folder, restart. Always update both parts together.

## Removing

1. Disable `RedNavi.kext` in `config.plist`.
2. Run `sudo sh install.sh --remove`.
3. Restart. You can then undo step 2 of the installation.

## Building the release folder

For developers. Needs the Xcode command-line tools and these files from [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware) (`amdgpu/`), put in a folder `fw`:

- RX 7800 XT and RX 7700 XT (Navi 32): `psp_13_0_10_sos.bin`, `smu_13_0_10.bin`, `dcn_3_2_0_dmcub.bin`, `vcn_4_0_0.bin`, `sdma_6_0_3.bin`, `gc_11_0_3_{pfp,me,mec,rlc,imu,mes_2,mes1}.bin`;
- RX 7600 (Navi 33), in a folder `fw33`: `psp_13_0_7_sos.bin`, `smu_13_0_7.bin`, `vcn_4_0_4.bin`, `sdma_6_0_2.bin`, `gc_11_0_2_{pfp,me,mec,rlc,imu,mes_2,mes1}.bin`.

```
sh scripts/bootstrap.sh
python3 tools/gen_psp_fw_header.py  fw/psp_13_0_10_sos.bin           RedNavi/psp_fw.h
python3 tools/gen_smu_fw_header.py  fw/smu_13_0_10.bin               RedNavi/smu_fw.h
python3 tools/gen_gc_fw_header.py   fw                               RedNavi/gc_fw.h
python3 tools/gen_dmub_fw_header.py fw/dcn_3_2_0_dmcub.bin 57856     RedNavi/dmub_fw.h
python3 tools/gen_vcn_fw_header.py  fw/vcn_4_0_0.bin                 RedNavi/vcn_fw.h
mkdir -p RedNavi/navi33
python3 tools/gen_psp_fw_header.py  fw33/psp_13_0_7_sos.bin          RedNavi/navi33/psp_fw.h
python3 tools/gen_smu_fw_header.py  fw33/smu_13_0_7.bin              RedNavi/navi33/smu_fw.h
GC_FW=11_0_2 SDMA_FW=6_0_2 python3 tools/gen_gc_fw_header.py fw33   RedNavi/navi33/gc_fw.h
python3 tools/gen_vcn_fw_header.py  fw33/vcn_4_0_4.bin               RedNavi/navi33/vcn_fw.h
make && make test
make mtl-both RN_M2RT=... RN_RADV=... RN_OLDVK=... RT_FFMPEG=... RN_VULKAN_HEADERS=... RN_FFMPEG_DIR=...
scripts/package_release.sh build/Release/both/RedNaviMTLDriver.bundle RedNavi-release
```

- `make` leaves out the set whose headers are missing; the kext then only reads that card. `package_release.sh` refuses such a build.
- The tested build has VCN firmware version 0x9118010 (the generator prints it). linux-firmware now has 0x9118037, which was **not tested**.
- `57856` is the VBIOS size of the tested card. For another card use the number in its `dmub-vbios-size` property.
- The variables of `make mtl-both` are explained in the `Makefile`: the translator's runtime (`rn-air2spirv`, folder `rn-m2rt`), RADV ([M5_MESA_BUILD.md](M5_MESA_BUILD.md)), the libraries of the old plug-in, the FFmpeg libraries (`scripts/build_video_ffmpeg.sh`) and the headers of both.
- `RedNavi.kext` then contains AMD's firmware: never publish it without `LICENSE.amdgpu`. The script puts all the licences in `licenses/`.
- Publish the source of RedNavi and of the LGPL libraries (FFmpeg, libelf, libiconv, both translators) next to the release; `scripts/release_sources.sh` collects it: [the list](../LICENSES/third-party/README.md#source-code-of-the-lgpl-libraries).
