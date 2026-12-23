# DisplayPort mode changes, sound and brightness on the RX 7700 XT (2026-12-23)

Gigabyte RX 7700 XT (`1002:747E`, `1458:2414`), Ryzen 5 7500F, macOS 26.7.5, OpenCore, one iiyama PL3486WQ on DP-1. The desktop was drawn by the GPU. The files are properties of the driver's nodes read with `ioreg`; no EDID, VBIOS, serial number or firmware is in them.

The runs were made with this work on top of commit `bc166c9`. The branch as it is submitted, on top of `dec3596`, was built and passes the host tests, and has not run on the card.

| File | Mode | What it shows |
|---|---|---|
| `black-before.txt` | 1920x1080@60 | the driver before the change: lanes trained, DPCD 205h = 00, black |
| `3440x1440-120.txt` | 3440x1440@120 | HBR2, 8 bits per colour, first try |
| `3440x1440-240-6bpc.txt` | 3440x1440@240 | HBR3, 6 bits per colour, first try |
