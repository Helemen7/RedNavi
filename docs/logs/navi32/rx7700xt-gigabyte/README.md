# Gigabyte Radeon RX 7700 XT 12GB (`1002:747E`, Subsystem `1458:2414`) — Linux and macOS Captures

Read-only Linux evidence collected on Ubuntu 24.04.5 LTS (kernel `7.0.0-43-generic`) for a Gigabyte Radeon RX 7700 XT 12GB (`1002:747E`, subsystem `1458:2414`).

## Verification status

- **Hardware / OS:** The earlier Linux capture completed apart from the `dcio` abort described below; the machine remained healthy. Subsequent Linux one-monitor captures and macOS diagnostic runs are documented below. Unmodified macOS main appeared to stall; the custom tests and a board-specific experimental full-kext patch (FIX-6) booted successfully. No hardware acceleration or PSP/SMU bring-up is claimed.

## Commands used to produce each file

1. Linear plane capture (Run 2, `fbcon` text console with `gdm3` stopped; `DP-1` active at native `3840x2160` on stock EDID, `DP-2` active at `2560x1440`):
   `sudo python3 tools/linux_dcn_pipe_dump.py --out docs/logs/navi32/rx7700xt-gigabyte/dcn_pipe_plane.txt clocks hpd_aux0 dig0_dp0 hpd_aux1 dig1_hdmi otg0 opp0 mpc hubbub hubp0 dpp0 dcnvm dcio`
   - `dcn_pipe_plane.txt` — DCN 3.2 register dump covering `clocks`, `hpd_aux0`, `dig0_dp0`, `hpd_aux1`, `dig1_hdmi`, `otg0`, `opp0`, `mpc`, and linear scanout plane groups (`hubbub`, `hubp0`, `dpp0`, `dcnvm`, `dcio`). Note: `dig1_hdmi` is the tool's group name for `DIG1`, while `DP-2` is the DisplayPort sink on `DIG1`.
   - **Truncated `dcio` group:** `dcn_pipe_plane.txt` ends at line 1376 with `# ABORT: the GPU stopped answering (4 reads of 0xffffffff in a row) after DCIO_UNIPHY0_UNIPHY_MACRO_CNTL_RESERVED3` (no `# done dcio` marker). The trailing `0xffffffff` reads (`DCIO_UNIPHY0_UNIPHY_MACRO_CNTL_RESERVED0..3`) are not valid register values and should not be treated as live reads by replay generators.

2. Stock-boot log collection (`sudo python3 tools/linux_collect.py`):
   - `amdgpu_dmesg.txt` — stock-boot `dmesg` lines matching `amdgpu|drm|fb0|simple-framebuffer`
   - `connectors.txt` — stock-boot `/sys/class/drm/card1-*/status`, `enabled`, and `modes` (`DP-1` native `3840x2160` plus `2560x1440`/`1920x1080` modes on stock EDID; `DP-2` `2560x1440`)

3. Earlier / raw captures not regenerated in Run 2:
   - `dcn_pipe.txt`, `lit_outputs.txt`, `ip_discovery.txt`, `system.txt` — from the earlier capture (`dcn_pipe.txt` and `lit_outputs.txt` were captured at `3840x2160` with a custom EDID on `DP-1`, so do not treat them as stock reference data; `ip_discovery.txt` and `lit_outputs.txt` were not regenerated in Run 2).
   - `amdgpu_info_raw.txt` — raw DRM query output (`python3 tools/linux_amdgpu_info_raw.py > amdgpu_info_raw.txt`).

## Privacy redactions

- `amdgpu_dmesg.txt`: kernel command line and `unique_id` lines removed.
- `system.txt`: `lspci -vvnn` trimmed to the GPU PCIe bridges/endpoints (`01:00.0`..`03:00.1`) with the `Device Serial Number` capability removed.

## Follow-up capture (issue #48, 2026-12-22)

- GPU: Gigabyte RX 7700 XT (1002:747e / 1458:2414), 12 GB, Navi 32.
- Linux: Ubuntu 24.04.5 LTS, kernel 7.0.0-44-generic. One DisplayPort monitor
  on DP-1, stock EDID, 1920x1080 at 60 Hz (148.5 MHz pixel clock).
  GDM stopped, linear fbcon. No EDID or dcfeaturemask overrides reported.
- macOS: Tahoe 26.7.5 (25G450), MacPro7,1, OpenCore 1.0.8;
  Ryzen 5 7500F, no other GPU. All macOS diagnostic builds and FIX-6
  were based on commit `1b095b4`.

### New Linux evidence

- [VBIOS object table](vbios_objects.txt), [ROM size in bytes](vbios_size.txt)
  (57,856 bytes). No raw vendor ROM or EDID provided.
- [Single DP-1 pipe capture](linux-1080p60/dcn_pipe_1080p.txt) and
  [DRM state](linux-1080p60/drm_state_1080p.txt): 1,038 entries across
  clocks, hpd_aux0, dig0_dp0, otg0, opp0, mpc, hubp0, dpp0 and dcnvm.
- [Hubbub](linux-1080p60/hubbub_1080p.txt): 91 entries from a separate
  console boot, not the same snapshot. No second DRM state was saved.
- The two extended dumps exclude dcio and have no ABORT markers. Five
  register reads returned 0xffffffff; see [capture notes](linux-1080p60/README.md).
- Other Linux collector outputs are in linux-1080p60/; ip_discovery.txt
  from the existing repository is byte-for-byte identical to the new reference.

Physical bracket port numbering and HDMI 1080p60 are still unverified
(no HDMI cable was available).

### macOS evidence

See [macOS/README.md](macOS/README.md) for diagnostic Tests 1–5, original
boot-stall observations, the successful experimental FIX-6 run, and
reproducible source excerpts. FIX-6 is supplied **as a reference patch
only**, not applied to the driver in this PR. No PSP/SMU initialization,
display takeover or acceleration has been tested by these builds.
