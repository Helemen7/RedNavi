# Several monitors

The RX 7800 XT can run two monitors at once, each with its own desktop. This is off by default. The second half of this page is about the single pipe that it builds on. State of 2026-12-30.

## Two screens

`rednavi_dual_fb=1` turns it on. The other arguments add ports, refresh rates and the start with both screens lit ([BOOT_ARGS.md](BOOT_ARGS.md)). The tests below ran with all of them:

```
rednavi_dual_fb=1 rednavi_dual_boot=2 rednavi_dual_hz=165 rednavi_dp_first=1 rednavi_dual_dp2=1 rednavi_dual_hdmi=1
```

Build the Vulkan driver with the current `mesa-bridge/patches/0001-radv-darwin-iokit.patch`. With an older one the second screen shows only the pointer, because the Metal plug-in gets no surface to draw on.

All tests ran on one RX 7800 XT at 1920x1080, with a 165 Hz monitor (144 Hz over HDMI) and a 60 Hz one. "Earlier tree" is the development tree this code was ported from.

| Pair | Before the rebase, 2026-12-30 | Earlier tree |
|---|---|---|
| DP-1 + HDMI | 165 + 60 Hz from a start, and again after DisplayPort was unplugged and plugged back in | 60, 144 and 165 Hz on DisplayPort |
| HDMI + HDMI | 60 + 60 Hz from a start; 50, 60, 120 and 144 Hz offered, the faster ones not selected | 60, 120 and 144 Hz on one, 60 Hz on the other |
| DP-2 + HDMI, DP-2 first | not run | 165 + 60 Hz, plugged in while macOS ran and from a start |
| DP-2 + HDMI, DP-2 second | host tests only | not run |

DP-1 + HDMI and DP-2 + HDMI both worked from boot on the test machine. The iiyama PL2470H is running at 144 Hz over HDMI. DP-1 + HDMI replug and restart checks are still pending for this build.

The driver counted no underflow and no missed wait in the runs of 2026-12-30. They were short.

Not supported: two DisplayPort monitors at once, and anything above 1920x1080 on two screens. No other card has been tried.

How it is built:

- The first screen keeps pipe 0 (OTG0, HUBP0) and the second desktop gets pipe 1. The values for pipe 1 and the shared watermarks are in `RedNavi/dual_*.h` and come from Linux captures (`tests/fixtures/*747e*`). `dualBoot`, `dualEarly` and `dualChoose` in `kern_probe.cpp` decide which connector gets which pipe.
- HDMI rates come from the monitor's EDID. The limit is the monitor's TMDS clock or 340 MHz, whichever is lower (`RedNavi/hdmi_rates.h`).
- `RedNaviHead` provides the second framebuffer. It is a `RedNaviDisplayHead`, like the second head of the RX 7600, so `RedNaviFB`, `RedNaviAccel2` and the Vulkan driver find it the same way. It exists from the start, and `fb-connected` says whether a monitor is there.
- Each head has three surfaces of its own (`RedNavi/rn_stage.h`). `rn_uapi.h` is unchanged.
- At a shutdown the kernel's text goes to the first connected screen, in that monitor's row length.

After a test, read these on the `RedNaviProbe` node: `display-timeline` (what happened when), `display-waits-list` (waits that ran out), `dual-boot`, `dual-watch` (underflows, and page flips of each head), `dual-hdmi`, `dp-log` and `hdmi-modeset-last`. If `flips1` in `dual-watch` stays at 0, the second screen gets no frames. `rednavi-trace-console` in NVRAM says where the last shutdown text went.

## What works with one monitor

Needs `rednavi_hdmi=1 rednavi_dp_switch=3 rednavi_hpd_watch=1 rednavi_dmub_load=1 rednavi_dmub_psp=1`, besides the PSP and framebuffer boot-args (all of them defaults now, [BOOT_ARGS.md](BOOT_ARGS.md)), and a build with the DMCUB firmware header.

- Hot swap between the two HDMI and the two DisplayPort connectors.
- Refresh rate changes on all four (1920x1080 at 60, 120 and 144 Hz tried).
- Boot with the cable on HDMI or on the first DisplayPort connector (the second is untested at boot).
- Open: DisplayPort training often needs a second or third try; one picture on the first DisplayPort connector needed a replug although training had passed; WindowServer hung on the GPU once after a first picture on the second connector (cause unknown); occasional boot hang.

## Connectors

| Connector | AUX or DDC line | PHY and DIG back end | Stream encoder | HPD (0-based pin, bit in `hpd-live`) |
|---|---|---|---|---|
| HDMI-A-3 | DDC 2 | 1 | 1 | 2 (4) |
| HDMI-A-4 | DDC 0 | 3 | 3 | 0 (1) |
| First DisplayPort (`board->dp`) | AUX 4 | 4 | 4 | 4 (16) |
| Second DisplayPort (`board->dp_other`) | AUX 3 | 0 | 0 | 3 (8) |

HDMI rows are `rn_hdmi::kNavi32Hdmi` (`RedNavi/hdmi_mode.h`), DisplayPort rows the board entry in `RedNavi/asic_navi32.cpp` (its `hpd_sel` is the pin plus one). Each connector has its own PHY, back end and stream encoder, so two outputs do not compete for those.

## How the single pipe runs

All in `RedNavi/kern_probe.cpp`.

- `hdmiInherit` takes over the pipe the firmware lit (OTG0, HUBP0, DPP0, MPCC0), for either kind of output.
- `hdmiHotplug` (from the HPD poll, every 500 ms) decides which connector drives that pipe.
- `hdmiProgram` is the HDMI mode set and link move; `dpProbe`, `dpTrain`, `dpEnter` and `dpLeave` are the DisplayPort side; `pipeTiming` and `dispclkRaise` are shared.
- `dpSaved` holds what HDMI needs back after DisplayPort. A DisplayPort mode set writes registers an HDMI one never does, so the list must cover all of replay groups 1 to 4.
- `setModeLive` serves the framebuffer's mode changes.
- DMCUB VBIOS commands (type 128) drive the transmitters and the HDMI pixel clock; the DisplayPort pixel clock is the DTO in `DP_DTO0_PHASE` and `DP_DTO0_MODULO`.

## Rules that cost time to learn

- Read registers only of blocks that are clocked. A DIG access with its symbol clock off, and wide dumps of DCN ranges, hang the machine.
- A DisplayPort or HDMI result is only proven by the picture on the monitor: `DIG_FIFO_ERROR` reads 2 with a good picture.
- The properties to read after a test: `hpd-live`, `dp-phy`, `dp-log`, `dp-stream`, `dp-tx-fail`, `hdmi-inherit`, `hdmi-modeset`, `hdmi-modeset-last`, `boot-pipe`, `selected-mode`, and the NVRAM variables `rednavi-trace`, `rednavi-trace-dmcub` and `rednavi-trace-modeset` (and their `-prev` copies after a hang: `docs/TEST_MACHINES.md`, "After a hang on the splash").
- Check contributors' branches for existing work before starting.
- See the "Hard-won facts" of [CLAUDE.md](../CLAUDE.md) and [TEST_MACHINES.md](TEST_MACHINES.md).

## Credits

HDMI on this card is built on darrenintr's Navi 33 port ([RedNavi_navi33](https://github.com/darrenintr/RedNavi_navi33)): the I2C read of the EDID is ported from it, and the mode change and replug follow it. Their 60-byte transmitter command was a reference for the switch to DisplayPort. Keep the credit in the README when porting more.
