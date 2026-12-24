# Installing RedNavi on an RX 7600

**Experimental.** Only for the plain **Radeon RX 7600** (PCI `1002:7480`), on macOS booted with OpenCore. The files of this folder are for that card only: do not mix them with the RX 7800 XT / RX 7700 XT folder.

> This version was built from a tree that darrenintr runs on their own RX 7600, with the two changes of RC4 added; those two changes have not run on any RX 7600. The exact files of this folder have **not been booted by me**. RedNavi writes to the GPU from the kernel and can hang the machine. Do not start without the USB stick of step 1.

No `rednavi_...` boot-arg is needed: the driver turns on what this card needs. Hardware video decoding is not included for this card.

You need the release folder. It contains `RedNavi.kext`, `RedNaviFB.kext`, `RedNaviAccel2.kext`, `RedNaviMTLDriver.bundle` and `install.sh`.

## Release candidate 4 (RC4)

RC4 contains a fix for a hang at the boot splash that was seen with RC3 on the RX 7800 XT: the accelerator started the display a fixed 1 ms after the display pipe was made, and now waits until the pipe is really in place. On the RX 7600 the driver normally starts the display another way (the ordered bring-up), which this fix does not change. It is not proven that this was the cause of the hang. RC4 also leaves more marks in NVRAM during the boot, so that a boot that stops can be traced. Everything else is the same as in RC3.

If a boot still stops at the splash:

1. Take a photo of the whole screen, including the bottom right corner.
2. Power off and boot from the backup EFI on the USB stick. Do not boot with RedNavi again before step 3: that boot would overwrite the marks the stopped boot left in NVRAM.
3. In the release folder, run `sh collect.sh --no-test` and send the zip it leaves in your home folder, together with the photo.

## 1. Prepare the way back

1. Copy your **working** EFI to a USB stick, and boot from the stick once to check it. Leave RedNavi off that stick.
2. Turn on System Settings > General > Sharing > **Remote Login**, so you can still get in over SSH if the screen stays black.
3. In the BIOS: **Above 4G Decoding** on, and the graphics card (PEG/PCIe) as the **primary display**.
4. Connect **one** monitor to the RX 7600 and keep it on during every boot. The BIOS logo must appear on it: the driver takes over the picture the BIOS started.

## 2. Prepare OpenCore

In `EFI/OC/config.plist`, under `NVRAM > Add > 7C436110-AB2A-4BBB-A880-FE41995C9F82`:

1. Set `csr-active-config` to `FF0F0000`. This turns System Integrity Protection off.
2. Add `amfi_get_out_of_my_way=1 ipc_control_port_options=0` to `boot-args`. Without the second one, Firefox and some Electron programs can be killed at launch when SIP and AMFI are off (`EXC_GUARD`, `GUARD_TYPE_MACH_PORT`).
3. If the CPU has integrated graphics, also add `-wegnoigpu` (it needs WhateverGreen.kext).
4. Remove every `rednavi_...` boot-arg left from an earlier test.

Check that `NVRAM > Delete` lists `csr-active-config` and `boot-args` under the same UUID. **Restart.**

## 3. Install the macOS part

In Terminal:

```
cd ~/Downloads/RedNavi-RX7600        # the release folder
sudo sh install.sh
```

If it asks you to approve the kexts: System Settings > Privacy & Security > **Allow**, then run the same command again. Go on only when it ends without an error.

## 4. Add RedNavi.kext to OpenCore

1. Copy `RedNavi.kext` to `EFI/OC/Kexts`.
2. Add it to `Kernel > Add` in `config.plist`, after Lilu and WhateverGreen: `BundlePath` = `RedNavi.kext`, `ExecutablePath` = `Contents/MacOS/RedNavi`, `PlistPath` = `Contents/Info.plist`, `Arch` = `x86_64`, `Enabled` = `true`.
3. **Restart.** Wait about a minute after the login screen before you judge the result.

## 5. Check

```
system_profiler SPDisplaysDataType
```

It must show the RX 7600 with Metal support and your monitor.

## If something goes wrong

| What you see | What to do |
|---|---|
| Black screen, or the boot does not end | Wait two minutes, then follow the steps of [RC4](#release-candidate-4-rc4) (photo, backup EFI, `collect.sh`). Then, still from the USB stick, disable `RedNavi.kext` in the internal `config.plist` or add `rednavi_safe=1` to its `boot-args`, then restart from the internal disk. |
| No Metal support | Run `ioreg -rn RedNaviProbe -l \| grep rednavi-defaults`. It must say `Yes`. Send the report below. |
| Black screen or flicker after changing the resolution | Add `rednavi_dcn321_modeset=0` to `boot-args`: the driver then stays at the resolution the BIOS started. |

`rednavi_safe=1` keeps the driver from writing to the card and leaves the display to macOS, without acceleration. A `rednavi_...` boot-arg you add yourself wins over the built-in value. The built-in values are in `RedNavi/rn_boot_args.h` of the source archive.

Report problems on [Discord](https://discord.gg/7G3bVnKgQM) with the zip that `sh collect.sh` (in the release folder) leaves in your home folder; after a boot that went wrong use `sh collect.sh --no-test`. It contains no VBIOS image, EDID or serial numbers.

## Removing

1. Disable `RedNavi.kext` in `config.plist` and remove any `rednavi_...` boot-arg.
2. Run `sudo sh install.sh --remove`.
3. Restart.
