# RedNavi, release notes

RedNavi is a native macOS driver for AMD RDNA 3 cards: our own kexts drive the display and the GPU, Mesa's RADV runs on top, and a plug-in gives macOS Metal through it. It is **experimental**: it writes to the GPU from the kernel and can hang the machine. Read [the guide](INSTALL.md) first, and keep a USB stick with a working OpenCore EFI.

## Which file

One download, `RedNavi`, for all three cards, with one guide: [INSTALL.md](INSTALL.md). Other cards do not work.

| Card | Tested by |
|---|---|
| RX 7800 XT | me, on one machine, macOS 26.7.3 |
| RX 7700 XT | one tester, macOS 26.7.5, with the common build |
| RX 7600 | testers, with earlier builds made for that card alone |

## What works on the RX 7800 XT

- The desktop drawn by the GPU, with Metal 3 reported by macOS, without any `rednavi_*` boot-arg.
- One monitor on DisplayPort or HDMI. Modes come from the monitor and change live, up to 1920x1080 at 144 Hz (the largest this machine's monitor has).
- Moving the cable between the four connectors while macOS runs (tested with earlier builds).
- H.264 and HEVC decoding by the card, for programs that use VideoToolbox.
- Vulkan through RADV.

## Differences on the other cards

- **RX 7700 XT:** the accelerator no longer waits 30 seconds, so the GPU draws the desktop from the login screen on. If the start hangs, see [INSTALL.md](INSTALL.md). The tester ran DisplayPort up to 3440x1440 at 240 Hz; modes above 340 MHz pixel clock, that one included, need the boot-arg `rednavi_dp_modes=1`. The card decodes VP9 and AV1 clips, and a 3840x2160 VP9 film at 60 frames per second in Brave. HDMI and moving the cable have not been reported there.
- **RX 7600:** no video decoding.
- On the RX 7600 only earlier builds have run, not the common one.

## What does not work

- More than one monitor, and sound over HDMI or DisplayPort.
- Passive DisplayPort to HDMI cables (no picture).
- Metal is not complete: a program can draw wrongly, refuse to start or crash. The plug-in is new; the one before it is in the same bundle and `sudo sh install.sh --old-plugin` brings it back.
- The memory clock stays up above 60 Hz, which keeps the idle power higher than it could be.
- Sleep is not verified.
- DisplayPort can need a second try after the cable moves: plug it in again.

## Known problems

- The picture can freeze while macOS still answers over SSH. It is rare and the cause is not known.
- A Vulkan program that uses timeline semaphores can have a submit delayed by up to a few seconds while another of its threads waits.
- Shaders are compiled the first time an effect or a program is used, so the first run stutters.

## Licences and sources

RedNavi is GPL-3.0-only. The folder also contains AMD's GPU firmware (binary redistribution only) and third-party libraries, each with its licence in `licenses/`. The source of RedNavi and of the LGPL libraries, the Metal shader translator included, is in the `sources` archives next to the downloads.

## Reporting problems

Run `sh collect.sh` in the release folder and post the zip on [Discord](https://discord.gg/7G3bVnKgQM), the only place where RedNavi is supported. After a boot that went wrong use `sh collect.sh --no-test`.

## Thanks

To darrenintr, Mateusz Bierowiec, insideee, GGBBZZS, Frame121, arms_dealer, porcelainhorse and everyone who sent captures and test results. The full list is in the [README](../README.md#credits--contributors).

insideee was the first to find and fix the causes of the empty Firefox window (OpenGL depth clip control and the pipe for the sandboxed GPU process, #59).
