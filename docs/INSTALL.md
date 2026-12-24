# Installing RedNavi

For a **Radeon RX 7800 XT** on macOS Tahoe or Sequoia, booted with OpenCore. The **RX 7700 XT** runs on one tester's card. There the driver waits 30 seconds before it starts the accelerator, because the start hung without the wait; the desktop is drawn by the CPU until you log in and run `sudo killall -9 WindowServer` once (it ends the session, so save your work first). The **RX 7600** has its own release folder and guide ([INSTALL_RX7600.md](INSTALL_RX7600.md) in the repository); the files of this one only read that card. No other card works.

> RedNavi is experimental. It writes to the GPU from the kernel and can hang the machine. Do not start without the USB stick of step 1.

Tested on one machine: Sapphire RX 7800 XT, ASUS Z490-G, i7-10700K. Earlier versions were booted there on macOS 26.7.3 without any `rednavi_*` boot-arg (2026-12-23, with the video decoder) and on macOS 15.8.2. RC4 was started there 17 times in a row on 2026-12-24 (macOS 26.7.3, one monitor on DisplayPort at 1920x1080) and reached the desktop every time, 9 of them with an empty shader cache. There the kexts were approved over SSH (see [Without the Allow button](#without-the-allow-button)), so the Allow button of step 3 is **not tested**.

You need the release folder. It contains `RedNavi.kext`, `RedNaviFB.kext`, `RedNaviAccel2.kext`, `RedNaviMTLDriver.bundle` and `install.sh`. To make it yourself, see [Building the release folder](#building-the-release-folder).

## Release candidate 4 (RC4)

RC4 is meant to fix a hang at the boot splash that was seen with RC3: the accelerator started the display a fixed 1 ms after the display pipe was made, and now waits until the pipe is really in place. It is not proven that this was the cause of the hang. RC4 also leaves more marks in NVRAM during the boot, so that a boot that stops can be traced. Everything else is the same as in RC3.

If a boot still stops at the splash:

1. Take a photo of the whole screen, including the bottom right corner.
2. Power off and boot from the backup EFI on the USB stick. Do not boot with RedNavi again before step 3: that boot would overwrite the marks the stopped boot left in NVRAM.
3. In the release folder, run `sh collect.sh --no-test` and send the zip it leaves in your home folder, together with the photo.

## 1. Prepare the way back

1. Copy your **working** EFI to a USB stick, and boot from the stick once to check it.
2. Turn on System Settings > General > Sharing > **Remote Login**, so you can still get in over SSH if the screen stays black.
3. In the BIOS: **Above 4G Decoding** on, and the graphics card (PEG/PCIe) as the **primary display**.
4. Connect **one** monitor to the RX 7800 XT and keep it on during every boot. The BIOS logo must appear on it. Use HDMI or DisplayPort, not a passive DisplayPort-to-HDMI cable.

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

If it asks you to approve the kexts: System Settings > Privacy & Security > **Allow**, then run the same command again. If macOS asks for a restart after Allow, restart and then run it again.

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

The first must say `"rednavi-defaults" = Yes`. The second must show the RX 7800 XT with Metal support and your monitor. Resolution and refresh rate are in System Settings > Displays.

Hardware video decoding (H.264 and HEVC) needs nothing more: `ioreg -rn RedNaviProbe -l | grep vcn-ready` says `Yes` when it is available.

## If something goes wrong

| What you see | What to do |
|---|---|
| Black screen or stuck splash | Wait two minutes, then follow the steps of [RC4](#release-candidate-4-rc4) (photo, backup EFI, `collect.sh`). Then, still from the USB stick, add **`rednavi_safe=1`** to the `boot-args` of the internal EFI, restart from the internal disk. |
| Allow does not appear, or `install.sh` keeps saying "not loaded yet" | Run the command under [Without the Allow button](#without-the-allow-button). |
| It still does not boot | Boot the USB stick and disable `RedNavi.kext` in the internal `config.plist`. |
| `"rednavi-defaults" = No` | The line `rednavi-defaults-why` says why: another card, a build without firmware, or `rednavi_safe=1`. |
| No `RedNaviProbe` at all | OpenCore did not load the kext: check step 4. |
| The second DisplayPort connector does not work | Look for `dmub-skip` in the first command's full output: this build was made for a card with another VBIOS size. Use another connector, or rebuild (below). |

`rednavi_safe=1` makes all RedNavi kexts do nothing: macOS uses the firmware's plain framebuffer, without acceleration. Remove it to turn RedNavi on again. Other switches are in [BOOT_ARGS.md](BOOT_ARGS.md).

Report problems on [Discord](https://discord.gg/7G3bVnKgQM) with the zip that `sh collect.sh` (in the release folder) leaves in your home folder; after a boot that went wrong use `sh collect.sh --no-test`. It contains no VBIOS image, EDID or serial numbers.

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

For developers. Needs the Xcode command-line tools and these files from [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware) (`amdgpu/`), put in a folder `fw`: `psp_13_0_10_sos.bin`, `smu_13_0_10.bin`, `dcn_3_2_0_dmcub.bin`, `vcn_4_0_0.bin`, `sdma_6_0_3.bin`, `gc_11_0_3_{pfp,me,mec,rlc,imu,mes_2,mes1}.bin`.

```
sh scripts/bootstrap.sh
python3 tools/gen_psp_fw_header.py  fw/psp_13_0_10_sos.bin           RedNavi/psp_fw.h
python3 tools/gen_smu_fw_header.py  fw/smu_13_0_10.bin               RedNavi/smu_fw.h
python3 tools/gen_gc_fw_header.py   fw                               RedNavi/gc_fw.h
python3 tools/gen_dmub_fw_header.py fw/dcn_3_2_0_dmcub.bin 57856     RedNavi/dmub_fw.h
python3 tools/gen_vcn_fw_header.py  fw/vcn_4_0_0.bin                 RedNavi/vcn_fw.h
make && make test
scripts/package_release.sh path/to/RedNaviMTLDriver.bundle RedNavi-release
```

- The tested build has VCN firmware version 0x9118010 (the generator prints it). linux-firmware now has 0x9118037, which was **not tested**.
- `57856` is the VBIOS size of the tested card. For another card use the number in its `dmub-vbios-size` property.
- The plug-in needs RADV ([M5_MESA_BUILD.md](M5_MESA_BUILD.md)) and the AIR to SPIR-V translator, a separate LGPL library. `scripts/build_video_ffmpeg.sh` builds the video decoder libraries. `make mtl` builds the plug-in without all these libraries and `scripts/package_metal_test.sh` puts them in (give it one folder with all of them).
- `RedNavi.kext` then contains AMD's firmware: never publish it without `LICENSE.amdgpu`. The script puts all the licences in `licenses/`.
- Publish the source of the LGPL libraries (FFmpeg, libelf, libiconv, the translator) next to the release: [the list](../LICENSES/third-party/README.md#source-code-of-the-lgpl-libraries).
