# DisplayPort mode changes, sound and brightness on the RX 7700 XT (2026-12-23)

Gigabyte RX 7700 XT (`1002:747E`, `1458:2414`), Ryzen 5 7500F, macOS 26.7.5, OpenCore, one iiyama PL3486WQ on DP-1. The desktop was drawn by the GPU. The files are properties of the driver's nodes read with `ioreg`; no EDID, VBIOS, serial number or firmware is in them.

The runs were made with this work on top of commit `bc166c9`. The branch as it is submitted, on top of `dec3596`, was built and passes the host tests, and has not run on the card.

| File | Mode | What it shows |
|---|---|---|
| `black-before.txt` | 1920x1080@60 | the driver before the change: lanes trained, DPCD 205h = 00, black |
| `3440x1440-120.txt` | 3440x1440@120 | HBR2, 8 bits per colour, first try |
| `3440x1440-240-6bpc.txt` | 3440x1440@240 | HBR3, 6 bits per colour, first try |
| `3440x1440-240-dsc.txt` | 3440x1440@240 | DSC and FEC, 10 bits per colour, about ten minutes after the switch |

## DSC, every try

| Driver | Tries | Video started |
|---|---|---|
| encoder switched to DSC after its FIFOs were reset | 4 | 2 (in the other 2 the driver went on to 6 bits per colour) |
| encoder switched to DSC before (the submitted order) | 5 in a row | 5, each at the first start (`dsc-starts` 1) |

One GPU hang happened the same evening, about ten seconds after an automatic switch to 240 Hz with DSC that followed the login directly: WindowServer waited for the GPU and was restarted by the watchdog until the machine was restarted. A switch by hand about two and a half minutes after the login did not hang. The cause is not known.

## The automatic switch right after the login, again (2026-12-24)

The four DSC commits on top of `1e56907`, which has the lock around the index and data registers (#54). RedNaviFB, RedNaviAccel2 and the Metal plug-in were newer than on the evening of the hang too. Five restarts in a row, each the same way: start with `rednavi_accel2_delay=30`, WindowServer restarted by hand once the accelerator is registered, login, and 8 seconds after the Dock a script switches from 60 Hz to 3440x1440@240 with DSC at 10 bits per colour.

| Restart | Switch | Checked | Video started | Result |
|---|---|---|---|---|
| 1 | 00:19:02 | 00:22:05 | at the first start | 240 Hz, the same WindowServer |
| 2 | 00:26:00 | 00:29:08 | at the first start | 240 Hz, the same WindowServer |
| 3 | 00:31:27 | 00:34:34 | at the first start | 240 Hz, the same WindowServer |
| 4 | 00:36:16 | 00:39:24 | at the first start | 240 Hz, the same WindowServer |
| 5 | 00:41:48 | 00:44:56 | at the first start | 240 Hz, the same WindowServer |

No hang and no crash report. The hang had been seen once, and more than the lock changed in between, so this does not prove what caused it.

## Sound

`sound.txt`: the registers while a test tone played, which was heard in the speakers of the monitor.

## Brightness (2026-12-28)

`brightness.txt`: `rednavi_brightness=1`, on top of `70434e3`. What macOS sees, five values with the monitor's own answer to each, and a scrolling window with the brightness at rest and moving. `docs/MONITOR_BRIGHTNESS.md` explains the keys.
