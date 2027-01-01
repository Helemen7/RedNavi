# RX 7700 XT (Navi 32): the bring-up ladder

State (2026-12-22): **all five rungs pass on the RX 7700 XT** (Gigabyte 1458:2414, macOS 26.7.5, one boot each; `docs/logs/navi32/rx7700xt-gigabyte/macOS/ladder/`). Compute and the graphics queue run on the card, and the driver recognises the DisplayPort picture the firmware lit.

The ladder is finished, and the row of the board now has `write_ok` 1: the board starts like an RX 7800 XT, and `rednavi_ladder32` no longer does anything. **The first full start (2026-12-23, 3440x1440 at 60 Hz on DisplayPort) stopped on the splash screen.** The splash was drawn at the right size, so the display takeover worked; the bar stayed on LOADING for more than two minutes and the machine did not answer over the network. The cause is not known: there was no panic report, and the NVRAM of that machine still held the trace of an older boot, so the last step is not known either. `rednavi_safe=1` brought the desktop back. `rednavi_progress` puts the steps or the panic text on the screen (tested by the host tests only so far).

Later the same day, reported by the tester: without `debug=0x100` the machine restarts by itself in each of 5 boots, about 30 s from the handover to the next OpenCore screen, so a panic is likely; no panic report was found. With `rednavi_accel2_delay=30` it reaches the desktop at 3440x1440 at 60 Hz and `rn_test` passes, but WindowServer has already chosen the software compositor. After `sudo killall -9 WindowServer` the desktop is composited by the GPU. So the card, the queues and the Metal path work, and what fails depends on the accelerator being registered early in the boot.

**2027-01-01: the wait is gone.** With `rednavi_accel2_delay=0` the same card started 10 times out of 10, each time with the desktop drawn by the GPU from the first WindowServer on (`docs/logs/navi32/rx7700xt-gigabyte/macOS/start-without-the-wait.txt`). On 2026-12-26 a test build that waited 1 s had hung on the splash screen in its second start; its `RedNaviAccel2.kext` was from before 61e9f19 (the display bring-up waits for the pipe, not for 1 ms). That change is the likely cure, not a proven one: no trace of a hang names the step.

What follows is how it got there, in builds where `write_ok` was 0 and the probe only read. `rednavi_ladder32=N` opened the write stages up to rung N, one boot at a time, without changing the picture. It is the ladder of the RX 7600 (`docs/NAVI33_LADDER.md`, same code: `runLadder`) under another name.

## What is the same as the RX 7800 XT, and what is not

Same die: the five IP versions, the register offsets, the firmware files and the VBIOS size (57856 bytes) are those of the RX 7800 XT. What differs is in the row:

| Item | RX 7800 XT | RX 7700 XT | Source |
| --- | --- | --- | --- |
| VRAM | 16 GB | 12 GB | `RCC_CONFIG_MEMSIZE` |
| PSP TMR | 15872 MB | 11776 MB | "reserve 0xa700000 from 0x82e0000000" in the Linux log |
| `DEV_INFO` (what RADV sees) | 60 CU | 54 CU, own clocks and memory width | `linux_info_rx7700xt.h`, from `amdgpu_info_raw.txt` |
| DisplayPort paths | UNIPHY2 and UNIPHY | UNIPHY (DP-1: PHY 0, AUX 3, HPD pin 4, DIG 0) and the second UNIPHY (DP-2: PHY 1, AUX 2, HPD pin 3, DIG 1) | `vbios_objects.txt`, the 1080p60 capture |

The firmware versions the kext reports stay those of the RX 7800 XT snapshot: they describe the files the kext loads, not the older ones of the Linux machine that made the capture.

The tester's monitor is on the card and there is no other GPU. The picture during the ladder is the one the firmware (GOP) lit; loading the PSP and SMU firmware under a lit pipe is what the RX 7800 XT does on HDMI. The fixed VRAM offsets the rungs write (192 MB, 1 GB and above) are clear of the firmware framebuffer, which sits at the start of VRAM.

## Build

`scripts/navi32_ladder.sh` does it on any Mac with the Xcode command line tools and Python 3:

```
sh scripts/navi32_ladder.sh build        # fetch the firmware, generate the headers, build build/Debug/RedNavi.kext
sh scripts/navi32_ladder.sh args 1       # the boot-args of a rung
sh scripts/navi32_ladder.sh collect 1    # after the boot: rednavi-rung1.txt, the file to send back
```

The firmware comes from the linux-firmware tag `20260309`. Its PSP, SMU, GC and SDMA files give the same headers, byte for byte, as the set the RX 7800 XT runs with; later tags have newer ones that have not been tried. The firmware and the generated headers are git-ignored: never commit them, and do not pass on a kext built with them without AMD's `LICENSE.amdgpu`.

The kext the CI builds has no firmware in it: with it `ladder32` stops at `rung1-stopped: no PSP ring`.

## The rungs

Replace the `rednavi_*` boot-args of the previous rung with the whole line, one rung per boot. Go to the next one only when the result is right.

**Rung 1: PSP and SMU.**

```
rednavi_ladder32=1 rednavi_psp_load=1 rednavi_psp_ring=1 rednavi_psp_cmd=1 rednavi_psp_toc=1 rednavi_psp_tmr=2 rednavi_smu_load=1 rednavi_smu=1
```

Right: `ladder32` = `rung1-done`, and in `smu-info` the three messages have `_rc` 0 and `test_arg` 0x12345679 (the argument sent plus one, as on the RX 7800 XT).

**Result (2026-12-22):** `rung1-done`, 7 of 7 PSP components, ring 0x80c20000, `LOAD_TOC` and `SETUP_TMR` status 0, SMU 0x505600, driver interface 0x40, test message 0x12345679.

**Rung 2: GC firmware and the RLC autoload.**

```
rednavi_ladder32=2 rednavi_psp_load=1 rednavi_psp_ring=1 rednavi_psp_cmd=1 rednavi_psp_toc=1 rednavi_psp_tmr=2 rednavi_smu_load=1 rednavi_smu=1 rednavi_smu_enable=1 rednavi_gc_load=1 rednavi_gfx_cg=1
```

Right: `ladder32` = `rung2-done`, `gc-load` with `loaded` = `images`, `gc-status-late` with `bootload_status` bit 31 set. This is the first rung that lets the SMU manage clocks with the picture on: look for flicker or a black screen, and say so.

**Result (2026-12-22):** `rung2-done`, 26 of 26 images, `bootload_status` 0xc000001f, `rlc_cntl` 1, `SDMA0_VERSION` 0x600, running features 0x71ffffff / 0x3ebbc. `allow_hi_rc` and `allow_lo_rc` are 0xffffffdd (-EAGAIN, the SMU's CmdRejectedPrereq): the PSP owns the allowed mask on these cards, and the RX 7800 XT and RX 7600 answer the same. The `gc-load` property shows `bootload_status` 0 because it is read before the SMU features are on.

The tester heard fans go to what sounded like full speed when the login screen appeared, and is not sure whether they were the case fans. Rung 3 measured the card: see its result below.

**Rung 3: memory hub and an SDMA write.** Rung 2 with `rednavi_ladder32=3`, plus:

```
rednavi_sdma_test=1
```

Right: `ladder32` = `rung3-done`, `sdma-test` with `ok` 1 and `value` 0xdeadbeef.

**Result (2026-12-22):** `rung3-done`, `sdma-test` `ok` 1, `value` 0xdeadbeef, `fault_status` 0.

**Power.** The same report has the telemetry of an idle desktop: socket 208 W, board 244 W, graphics clock 2774 MHz, activity 100 %, edge 61 °C, hotspot 97 °C, memory 74 °C, fan 1856 rpm. `GRBM_STATUS` and `CP_STAT` read idle, so the graphics block does no work: it is the state the RX 7800 XT was in before `rednavi_gfx_cg=1` (180 W socket, about 64 W with it; `docs/COMPAT.md`, "Power and GPU time"). There the gating is set after the graphics queue is mapped, which the ladder does not do, so the ladder now sets it as its last step (trace `ladder32: gfx clock gating`, property `gfx-cg`). **Verified on the board (2026-12-22, `rednavi-rung3-gfx-cg.txt`):**

| | Without | With `rednavi_gfx_cg=1` |
| --- | --- | --- |
| Socket | 208 W | 56 W |
| Board | 244 W | 72 W |
| Hotspot | 97 °C | 62 °C |
| Edge | 61 °C | 53 °C |
| Memory | 74 °C | 71 °C |
| Fan | 1856 rpm | 0 rpm |

The clock still reads 2773 MHz and the activity 100 %, as on the RX 7800 XT. The cause was found there on 2026-12-27: the second SDMA engine was never started (`docs/COMPAT.md`, "Power and GPU time"). The fix is in the function this step calls, and has not run on the RX 7700 XT yet. One report each.

**Rung 4: graphics ring, compute ring, MES.** Rung 3 with `rednavi_ladder32=4`, plus:

```
rednavi_gc_init=1 rednavi_gfx_test=1 rednavi_compute_test=1 rednavi_gc_awake=1 rednavi_doorbell_test=1 rednavi_doorbell_s2a=1 rednavi_mes_clean=1 rednavi_mes_step=5
```

Right: `ladder32` = `rung4-done`, `gfx-test` `ok` 1, `mes-start` with `hw_res_ok`, `add_ok` and `q_active` 1. `collect 4` then builds `tools/rn_test.c` and runs it (it asks for the administrator password): a first shader, the same in its own address space (`vm`), and what the kext tells RADV about the card (`info`, 54 CU). The first two should say PASS; a FAIL of `info` alone is a wrong answer or a stale expectation in the test, not a broken GPU. `ladder32-args` shows what the kernel parsed; 0xffffffff means not set, usually a mistyped name.

**Result (2026-12-22, one boot):** `rung4-done`, `gfx-test` `ok` 1 (`scratch` 0xdeadbeef), `mes-start` `step` 5 with `hw_res_ok`, `add_ok` and `q_active` 1, `fault_status` 0. `rn_test`, `rn_test vm` and `rn_test info` say PASS: a shader stored 0x600dc0de, also in VMID 1 at addresses across the window; 54 CU, 9837 MB of device-local VRAM. `compute-test` is all zero because with `rednavi_mes_clean=1` no queue is made by hand. Idle: 64 W socket, 81 W board, memory 81 °C, fan stopped.

**Rung 5: graphics queue, and a look at the lit display pipe.** Rung 4 with `rednavi_ladder32=5`, plus:

```
rednavi_mmhub=1 rednavi_gfx_queue=1 rednavi_dp_switch=3
```

It switches on the MMHUB (the memory hub of the display and the video blocks), maps the graphics queue through the MES, and then does what the driver does on an RX 7800 XT before it takes the picture over: it finds the connector the firmware lit, checks the size and the layout of its framebuffer, reads the monitor's EDID and matches the refresh rate to one of its modes. There it stops. The picture stays the firmware's.

Right: `ladder32` = `rung5-done`, `gfx-queue` with `step` 7 or more and `add_ok` 1, `hdmi-inherit` with `ok` 1 and `step` 4 (the name is historical, it covers DisplayPort too), and PASS for the four runs of `rn_test` that `collect 5` makes (`gfx` puts dispatches on the graphics queue). `hdmi-inherit` with `ok` 0 names the check that refused in `step`: 1 the lit connector, 2 the framebuffer layout, 3 the EDID, 4 the mode.

**Result (2026-12-22, one boot):** `rung5-done`, `gfx-queue` `step` 7 with `add_ok` 1 and `fault_status` 0, `hdmi-inherit` `ok` 1 and `step` 4: DP-1 (DIG 0, PHY 0), 3440x1440 at 60 Hz, pitch 3456 pixels. The four runs of `rn_test` pass.

Leave `rednavi_fb`, `rednavi_hdmi`, `rednavi_dcn_replay`, `rednavi_dmub_*` and `rednavi_accel2` unset in all rungs, and `rednavi_mmhub` in the first four.

## Reported by the tester beyond the ladder

Mateusz Bierowiec (@SzybkiPoPiwo) ran these on 2026-12-22 on the same board, with local patches on top of this branch (their reports, not repeated by anyone else):

- RADV: compute dispatches up to 1,048,576 items and offscreen rendering up to 3840x2160, results checked.
- The DisplayPort picture taken over by the driver with an experimental patch: macOS had `AMDRedNaviFB` at 3440x1440 and 60 Hz, and 600 page flips between three display surfaces were all on time. The placement of those surfaces is theirs and is now in the driver (`RedNavi/rn_scanout_layout.h`).
- Metal compute through the plug-in, with SPIR-V kernels, in a test program run as root.

Reported by them on 2026-12-23 and 2026-12-24, on macOS 26.7.5 with `rednavi_accel2_delay=30`:

- The desktop drawn by the GPU through the Metal plug-in at 3440x1440, with Brave, WebGL and VS Code (#51).
- DisplayPort mode changes between 1920x1080 at 60 Hz and 3440x1440 at 60, 120 and 240 Hz (#53), and 240 Hz with DSC at 10 bits per colour (#56).
- H.264 and HEVC encoding through VideoToolbox at 1920x1080, with the plug-in of #51.

With the default boot-args the start hung on this card on 2026-12-23. The cause is not proven. On 2027-01-01 it started 10 times out of 10 without the wait.

Not run on the board, as far as reported: the driver's own DMCUB, hot plug, HDMI, video decoding, sleep.

A width that is not a multiple of 64 pixels, like 3440, has padded rows (pitch 3456). Up to 2026-12-23 the Metal plug-in refused such display surfaces, so the desktop would have fallen back to copying every frame with the CPU. That is fixed and was checked on the RX 7800 XT at 1440x900 and 1680x1050, with surfaces 1 and 2 at `0x0D000000`; 3440x1440 has since run on the RX 7700 XT.

## After each boot

```
sh scripts/navi32_ladder.sh collect N
```

It writes the boot-args, the NVRAM trace and the properties of the probe to one file, without the VBIOS image and any EDID. For rungs 4 and 5 it also runs `rn_test`. After a hang, `nvram rednavi-trace` from the recovery EFI names the last step (`ladder32: psp chain`, `ladder32: psp tmr`, `sdma: gfxhub enable`, ...), if it reached the flash. The board also freezes on some read-only boots with no boot-arg at all (issue #48, cause unknown, intermittent): repeat a rung that hangs two or three times before calling it a failure of that rung.

## Display

The row has the DisplayPort paths, the HDMI connectors and a replay table of the whole pipe (209 registers, the same list as the RX 7800 XT's), from the 1920x1080 at 60 Hz capture. The HDMI connectors come from the VBIOS objects: UNIPHY E with HPD pin 5 and UNIPHY D with HPD pin 1; that the firmware pairs each with the stream encoder of the same number is assumed from the RX 7800 XT.

The board boots like an RX 7800 XT, with no boot-args ([INSTALL.md](INSTALL.md)): the driver takes over the firmware's picture, and acceleration follows. `rednavi_safe=1` is the way back.
