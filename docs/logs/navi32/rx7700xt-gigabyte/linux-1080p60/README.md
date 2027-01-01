# Gigabyte Radeon RX 7700 XT • Linux DisplayPort capture

One monitor on DP-1, SYMCLKA / DIG front end 0. The main capture shows
1920 × 1080 at 60 Hz with a 148.5 MHz pixel clock, 2200 × 1125 totals
and one active CRTC. The console used linear fbcon (modifier 0x0).
The tester booted with GDM inactive and without EDID or dcfeaturemask overrides.

## Hardware and software

| Item | Value |
|---|---|
| GPU | Navi 32, 12 GB GDDR6, 54 active CUs |
| PCI ID / subsystem | 1002:747e / 1458:2414 |
| CPU | AMD Ryzen 5 7500F, no secondary GPU |
| Monitor | iiyama G-Master GCB3486WQSCP, DisplayPort |
| Linux | Ubuntu 24.04.5 LTS, 7.0.0-44-generic, amdgpu |
| RedNavi | main at 1b095b4 |
| VBIOS | 57,856 bytes (Linux parsed capture) |

## Reading the files

- **dcn_pipe_1080p.txt** contains 1,038 entries across clocks, hpd_aux0,
  dig0_dp0, otg0, opp0, mpc, hubp0, dpp0 and dcnvm.
  **drm_state_1080p.txt** records the display state for this boot.
- **hubbub_1080p.txt** adds 91 entries from a separate console boot.
  No second DRM state was saved. Treat the two dumps as separate snapshots.
- **../vbios_objects.txt** and **../vbios_size.txt** contain the parser output
  and byte count. The raw ROM and EDID are excluded.
- **../ip_discovery.txt** is the Linux reference for compare_discovery.py.
  The other Linux Collector outputs are system.txt, connectors.txt,
  lit_outputs.txt, amdgpu_dmesg.txt and dcn_pipe.txt. The shorter collector
  dump overlaps the main capture and is excluded from the 1,129 total.

Both extended dumps finished without ABORT markers. The dcio group was excluded.
The following registers returned 0xffffffff.

- DP0_DP_DPHY_CRC_RESULT
- DP0_DP_MSO_CNTL1
- OTG0_OTG_CRC_SIG_RED_GREEN_MASK
- OTG0_OTG_CRC_SIG_BLUE_CONTROL_MASK
- DCHUBBUB_ARB_SAT_LEVEL

## Remaining checks

DP-1 is the logical connector. Physical positions counted from the PCIe side
remain unverified for all four ports. No HDMI cable was available.
The original macOS probe appeared to stall. Custom diagnostic tests 1–5
subsequently succeeded. See ../macOS/README.md and issue #48.
