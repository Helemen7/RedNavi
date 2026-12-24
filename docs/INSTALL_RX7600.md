# Installing RedNavi on an RX 7600

**Experimental.** Only for the plain **Radeon RX 7600** (PCI `1002:7480`), on macOS booted with OpenCore. The files of this folder are for that card only: do not mix them with the RX 7800 XT / RX 7700 XT folder.

> This version was built from a tree that darrenintr runs on their own RX 7600. The exact files of this folder have **not been booted by me**. RedNavi writes to the GPU from the kernel and can hang the machine. Do not start without the USB stick of step 1.

Not included for this card: hardware video decoding, and settings that turn themselves on. You have to add the boot-args of step 4.

You need the release folder. It contains `RedNavi.kext`, `RedNaviFB.kext`, `RedNaviAccel2.kext`, `RedNaviMTLDriver.bundle` and `install.sh`.

## 1. Prepare the way back

1. Copy your **working** EFI to a USB stick, and boot from the stick once to check it. Leave RedNavi off that stick.
2. Turn on System Settings > General > Sharing > **Remote Login**, so you can still get in over SSH if the screen stays black.
3. In the BIOS: **Above 4G Decoding** on, and the graphics card (PEG/PCIe) as the **primary display**.
4. Connect **one** monitor to the RX 7600 and keep it on during every boot. The BIOS logo must appear on it: the driver takes over the picture the BIOS started.

## 2. Prepare OpenCore

In `EFI/OC/config.plist`, under `NVRAM > Add > 7C436110-AB2A-4BBB-A880-FE41995C9F82`:

1. Set `csr-active-config` to `FF0F0000`. This turns System Integrity Protection off.
2. Add `amfi_get_out_of_my_way=1` to `boot-args`.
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

## 4. Add RedNavi.kext and the boot-args to OpenCore

1. Copy `RedNavi.kext` to `EFI/OC/Kexts`.
2. Add it to `Kernel > Add` in `config.plist`, after Lilu and WhateverGreen: `BundlePath` = `RedNavi.kext`, `ExecutablePath` = `Contents/MacOS/RedNavi`, `PlistPath` = `Contents/Info.plist`, `Arch` = `x86_64`, `Enabled` = `true`.
3. Add these to `boot-args`, on one line:

```
NOT CONFIRMED YET
```

4. **Restart.** Wait about a minute after the login screen before you judge the result.

## 5. Check

```
system_profiler SPDisplaysDataType
```

It must show the RX 7600 with Metal support and your monitor.

## If something goes wrong

| What you see | What to do |
|---|---|
| Black screen, or the boot does not end | Wait two minutes, then power off. Boot the USB stick, disable `RedNavi.kext` in the internal `config.plist` and remove the `rednavi_...` boot-args, restart from the internal disk. |
| No Metal support | Send the report below. |

`rednavi_safe=1` does **not** exist in this version: turn `RedNavi.kext` off instead.

Report problems on [Discord](https://discord.gg/7G3bVnKgQM) with the zip that `sh collect.sh` (in the release folder) leaves in your home folder; after a boot that went wrong use `sh collect.sh --no-test`. It contains no VBIOS image, EDID or serial numbers.

## Removing

1. Disable `RedNavi.kext` in `config.plist` and remove the `rednavi_...` boot-args.
2. Run `sudo sh install.sh --remove`.
3. Restart.
