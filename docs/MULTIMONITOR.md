# Several monitors: starting notes

For whoever takes on the next step: more than one monitor at a time on the RX 7800 XT. State of 2026-11-30, branch `feat/hdmi`. Nothing for a second display pipe has been written or run. The sections up to "What one pipe means in the code" describe what exists; the plan at the end is a proposal and is unverified.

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

## What one pipe means in the code

Everything below exists once and has to become per pipe or per output.

- Probe state: `selMode`, `selIndex`, `selRate`, `selPitch`, `edidInfo`, `frontSurface`, `staged[]`, `hdmiLink`, `hdmiBase`, `dpPath`, `dpActive`, `hdmiRelink`, `hdmiFresh`, `dpSaved`.
- Register offsets written as literals for instance 0: OTG0 (`0x1b..`), HUBP0/HUBPREQ0 (`0x05..`, `0x06..`), DSCL0 (`0x0d..`), ODM0, FMT0, the cursor plane, `OTG0_PIXEL_RATE_CNTL` and the DTO. Only DIG and DP offsets already move with the instance (`rn_dig_off`). Take the other instances' offsets from the DCN 3.2.0 headers; do not assume a stride.
- `RedNavi/dcn_replay.h` and `mode_regs.cpp` name and program instance 0 only. The DCHUBBUB watermarks and arbitration values come from a one-display 1080p60 capture and will not cover two.
- Scanout memory: one set of surfaces at VRAM `0x08000000`, up to three, packed below the cursor image at `0x0A200000`; the CPU-visible pool starts after that. A second display needs its own surfaces inside the 256 MB that BAR0 maps.
- `RedNaviFB` matches the probe once and publishes one `IOFramebuffer` with one mode list, one VBL timer and one cursor. The probe's platform functions (`rednavi-set-mode`, `rednavi-cursor-image`, `rednavi-cursor-state`, `rednavi-gpu-present`, `rednavi-gpu-frames`) take no display index.
- `RedNaviAccel2` and the Metal plug-in assume one display pipe for presents and flips. Not examined for this note.
- The memory clock is held at the top for modes that cannot change it (`uclkApply`); with two displays assume it stays at the top.

## Suggested order (unverified)

1. Capture Linux with two monitors lit: the register and DMUB trace of the second one coming up, and a full dump of both pipes. `sudo bash tools/linux_hotplug_trace.sh dual` records this (not yet run on Linux). It saves the register writes and DMUB commands of each step and the driver's display state after it, not a dump of every register. The single-monitor recording of 2026-11-29 shows no second monitor. Work from the capture, not from guesses.
2. In the kext, light a second pipe (OTG1 and its plane) with a test picture while the first keeps running. Use a boot-arg that is off by default.
3. Move the per-display state into a structure and index the register offsets, keeping the one-monitor tests above passing.
4. Bandwidth: watermarks, DISPCLK and DPPCLK for two displays.
5. Publish a second `IOFramebuffer`, give the platform functions a display index, then cursor, VBL and Metal presents.

## Rules that cost time to learn

- Read registers only of blocks that are clocked. A DIG access with its symbol clock off, and wide dumps of DCN ranges, hang the machine.
- A DisplayPort or HDMI result is only proven by the picture on the monitor: `DIG_FIFO_ERROR` reads 2 with a good picture.
- The properties to read after a test: `hpd-live`, `dp-phy`, `dp-log`, `dp-stream`, `dp-tx-fail`, `hdmi-inherit`, `hdmi-modeset`, `hdmi-modeset-last`, `boot-pipe`, `selected-mode`, and the NVRAM variables `rednavi-trace`, `rednavi-trace-dmcub` and `rednavi-trace-modeset` (and their `-prev` copies after a hang: `docs/TEST_MACHINES.md`, "After a hang on the splash").
- Check contributors' branches for existing work before starting.
- See the "Hard-won facts" of [CLAUDE.md](../CLAUDE.md) and [TEST_MACHINES.md](TEST_MACHINES.md).

## Credits

HDMI on this card is built on darrenintr's Navi 33 port ([RedNavi_navi33](https://github.com/darrenintr/RedNavi_navi33)): the I2C read of the EDID is ported from it, and the mode change and replug follow it. Their 60-byte transmitter command was a reference for the switch to DisplayPort. Keep the credit in the README when porting more.
