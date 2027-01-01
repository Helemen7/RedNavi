# RX 7600 (Navi 33): the bring-up ladder

State (2026-11-22): the staged RX 7600 runs recorded below have progressed through PSP/SMU, GC, SDMA, graphics and compute queues, MES, a user-client shader dispatch, RADV Vulkan compute/graphics tests, and the 14-test Metal suite (four consecutive boots after the late-attach accelerator change). These are meaningful Navi 33 compute/graphics results, but **they do not establish native display support**: the test machine's display was on another GPU, and presentation, WindowServer composition and RX 7600 framebuffer output were not tested. The production ASIC row on `main` keeps `write_ok = 0` and `replay = nullptr`; the staged test results must not be read as permission to enable the generic write path. The display is handled without writes: see [Display: the GOP's pipe](#display-the-gops-pipe).

## Why a ladder

The Navi 33 row has `write_ok` 0, so the probe only reads (`docs/ADDING_A_GPU.md`). Turning `write_ok` on would run the whole 7800 XT start sequence, including the display stages. The RX 7600 tester drives the monitor from the integrated GPU, so the display blocks of the card are clock-gated, and reading them hangs the card (a Linux register dump did exactly that, `device lost from bus`, in the `hpd_aux4` group). So rung 1 is a separate path:

* opt-in with `rednavi_ladder33=1`, only on the Navi 33 row, only in a build whose firmware headers are Navi 33's;
* PSP and SMU only: chain load, ring, `BOOT_CFG_GET`, `LOAD_TOC`, `SETUP_TMR`, SMU firmware through the PSP, SMU test messages;
* no DCN, DMCUB, HPD or AUX register is read or written, and no GC, SDMA, MES or compute stage runs;
* `write_ok` stays 0 until a rung has been seen to work on the board.

## What is different from the 7800 XT

| Item | Navi 32 (7800 XT) | Navi 33 (7600) | Source |
| --- | --- | --- | --- |
| PSP | 13.0.10, `psp_13_0_10_sos.bin` | 13.0.7, `psp_13_0_7_sos.bin`: components KDB, SYS_DRV, SOS and a 2304-byte TOC (no SOC_DRV, INTF_DRV, DBG_DRV, RAS_DRV) | `tools/gen_psp_fw_header.py` output |
| SMU | 13.0.10, `smu_13_0_10.bin` | 13.0.7, `smu_13_0_7.bin`, ucode 0x526100 (82.97.0, the version the Linux log of the board reports) | `tools/gen_smu_fw_header.py` |
| SMU message numbers | | `TestMessage` 1, `GetSmuVersion` 2, `GetDriverIfVersion` 3, `EnableAllSmuFeatures` 6, `SetDriverDramAddr` 0xE/0xF, `AllowGfxOff` 0x28: the same as 13.0.0 | Linux `smu_v13_0_0_ppsmc.h` and `smu_v13_0_7_ppsmc.h` |
| MP0/MP1 register bases | `0x16000` ... | the same | `docs/logs/navi33/rx7600-gigabyte/ip_discovery.txt` |
| TMR | offset 15872 MB | offset 8128 MB (`0x1fc000000`, size `0x1300000`, from "reserve 0x1300000 from 0x81fc000000 for PSP TMR" in the Linux log) | the row (`psp_tmr_mb`) |
| VRAM | 16 GB | 8176 MB reported (row 8192) | row, `RCC_CONFIG_MEMSIZE` |

The fixed VRAM offsets of the PSP buffers (1 GB, ring and command buffers behind it) are below the TMR and are written through `MM_INDEX`/`MM_DATA`, so the BAR size (256 MB with Re-Size BAR off) does not matter.

Not checked: that the PSP chain load of the 13.0.7 bootloader takes the same register writes as 13.0.10 (the Linux `psp_v13_0.c` paths are shared, read but never run here), and that `SETUP_TMR` is wanted by this PSP (the Linux log of the board shows the TMR reserved, which suggests it is).

## Build

The firmware is fetched from linux-firmware and turned into headers outside the repository tree, so they are not committed by mistake:

```
mkdir ~/fw33 && cd ~/fw33
# psp_13_0_7_sos.bin and smu_13_0_7.bin from linux-firmware, amdgpu/
python3 tools/gen_psp_fw_header.py psp_13_0_7_sos.bin ~/fw33/psp_fw.h      # prints KDB, SYS_DRV, SOS, TOC
python3 tools/gen_smu_fw_header.py smu_13_0_7.bin ~/fw33/smu_fw.h          # prints "header v2.1, ip 13.0, ucode version 0x526100"
make RN_FW33_DIR=$HOME/fw33
```

The kext carries one firmware set for each die (`RedNavi/firmware.h`) and takes the one of the card it finds; the properties `firmware-navi32` and `firmware-navi33` say what a build holds. Without the set of its card it only reads. A kext with firmware inside is vendor firmware redistribution (`LICENSE.amdgpu`: allowed as binary with the notice, no reverse engineering): it is handed to a tester as a file, never committed.

## Boot-args (tester)

```
rednavi_ladder33=1 rednavi_psp_load=1 rednavi_psp_ring=1 rednavi_psp_cmd=1 rednavi_psp_toc=1 rednavi_psp_tmr=2 rednavi_smu_load=1 rednavi_smu=1
```

The display must stay on the integrated GPU (`-wegnoegpu` must not be set, no `-wegnoigpu`). Keep a USB copy of the OpenCore EFI without the kext.

## Reading the result

After the boot, if the machine is up:

```
ioreg -rn RedNaviProbe -l -x > ioreg.txt
nvram rednavi-trace
```

Properties to look at: `ladder33` (`rung1-start`, `rung1-done`, or `rung1-stopped: ...`), `mailbox-regs`, `mmhub-regs` (the VRAM base should be `0x8000`, as on the Linux log), `smu-info-early`, `smu-info`, and the PSP properties the stages publish. On the 7800 XT the same stages gave: sOS alive (`C2PMSG_81` nonzero), ring response `0x80C20000`, `LOAD_TOC` status 0, SMU version after the firmware load.

If the machine hangs or resets: after the power cycle, `nvram rednavi-trace` is the last step written before the hang (`ladder33: psp chain`, `psp ring`, `psp toc`, `psp tmr`, `smu firmware`, `smu messages`). OpenCore may keep NVRAM variables only in an emulated store that is written at a clean shutdown; if `nvram rednavi-trace` is empty after a hang, that tells us the breadcrumb did not survive and the last line of the OpenCore or verbose log has to be used instead.

## Original rung-1 follow-up plan (superseded by the results below)

The original plan was to bring up GC, SDMA, MES and compute after rung 1; the subsequent sections record those RX 7600 runs. The remaining Navi 33 milestone is native display bring-up, starting with a source-backed, read-only capture of the **PowerColor board's active DisplayPort path**. The existing Gigabyte capture is HDMI-only and must not be used to infer the PowerColor DP PHY / DIG / AUX / HPD mapping. Track the capture and review in [issue #26](https://github.com/rednavi-devs/RedNavi/issues/26). Until that evidence is reviewed, keep `write_ok = 0` and `replay = nullptr`; do not reuse the RX 7800 XT's `dcn_replay.h`.

## Rung 2: GC firmware and the RLC autoload (ran on the RX 7600 2026-11-18: GC boots)

**Result on the tester's RX 7600 (`ladder33` = `rung2-done`, no hang):** `gc-load` `loaded` 0x1a of `images` 0x1a, `autoload_status` 0; after the SMU features were enabled `gc-status-late` shows `bootload_status` 0xc000001f (the value the Linux dump has), `cp_stat` 0, `rlc_cntl` 1, `grbm_status` 0x302c, `rlc_gpm_stat` 0xb40016 and `SDMA0_VERSION` 0x600. Before the enable the 2000 ms wait of `loadGcFw` times out (`bootload_status` 0, as on the 7800 XT). In `smu-info` the two `SetAllowedFeaturesMask` messages answer rc 0xffffffdd (not accepted on 13.0.7) but `EnableAllSmuFeatures` rc 0 and the running mask 0x71ffffff / 0x1a3bd follow; the message numbers of 13.0.7 for the allowed mask are not checked.

(Built 2026-11-18, before the run:)

Rung 1 is done (`ladder33: done`, `mmhub-regs` 0x8000 / 0x81ff after the 11.0.2 table, see `kRNMmhubRegs302`). Rung 2 is `rednavi_ladder33=2`: everything of rung 1, then the GC, IMU, RLC, MES and SDMA firmware through the PSP (`loadGcFw`, `LOAD_IP_FW` and `AUTOLOAD_RLC`), then the SMU messages with `rednavi_smu_enable=1` (the RLC boot waits for the features on the 7800 XT), then a read of CP_STAT, `RLC_RLCS_BOOTLOAD_STATUS`, `GRBM_STATUS`, `RLC_GPM_STAT`, `RLC_CNTL`, the IMU scratch and `SDMA0_VERSION` as the property `gc-status-late`. No SDMA, MES, ring, GART or memory hub register is written, and no display block is touched.

Boot-args: `rednavi_ladder33=2 rednavi_psp_load=1 rednavi_psp_ring=1 rednavi_psp_cmd=1 rednavi_psp_toc=1 rednavi_psp_tmr=2 rednavi_smu_load=1 rednavi_smu=1 rednavi_smu_enable=1 rednavi_gc_load=1`.

Build: the firmware headers come from `GC_FW=11_0_2 SDMA_FW=6_0_2 python3 tools/gen_gc_fw_header.py <dir with gc_11_0_2_{pfp,me,mec,rlc,imu,mes_2,mes1}.bin and sdma_6_0_2.bin> ~/fw33/gc_fw.h` (26 images), then the same `make` line as rung 1.

What a good result looks like (the 7800 XT and the Linux dump of the RX 7600, `docs/logs/navi33/rx7600-gigabyte/gc_sdma_regs_linux.txt`): `gc-load` `loaded` = `images`, `autoload_status` 0; `gc-status-late` `bootload_status` with bit 31 set (Linux: `RLC_RLCS_BOOTLOAD_STATUS` 0xc000001f), `cp_stat` 0, `SDMA0_VERSION` 0x600. The GC registers read 0 while the GC is in GFXOFF: a 0 is not a result.

Unverified: the GC offsets of 11.0.2 against the real card (the Linux dump above reads sensible values at the addresses of `gc_regs_navi33.h`, which supports them), that the 13.0.7 PSP takes the same GC `LOAD_IP_FW` types as 13.0.10, and that `EnableAllSmuFeatures` and the other SMU messages of `smuProbe` behave on 13.0.7.

## Rung 3: GFXHUB and an SDMA0 write test (ran on the RX 7600 2026-11-19: passes)

**Result on the tester's RX 7600:** `sdma-test` `ok` 1, `step` 5, `rptr` = `wptr` = 0x14, `fault_status` 0, `freeze` 0, and the CPU reads `value` 0xdeadbeef where it had left 0xcafedead (`sdma-scan` `target_after` 0xdeadbeef): SDMA0 wrote to VRAM through the GFXHUB with the gc_11_0_0 offsets. `sdma-smu` shows SMU version 0x526100. The first attempt did not run the test: the tester had typed `rednavi_sdmal_test=1`, and `sdmaTest()` returned without a trace while `ladder33` still said `rung3-done`. Since then the early returns publish `sdma-skip` (the reason) and `ladder33` reads `rung3-skipped: see sdma-skip`. The memory-hub readbacks match the Linux dump (`gcvm-readback`: `ctx0_cntl` 0x1fffe01, `l2_cntl` 0x80e01, `fb_base` 0x8000) and the CPU writes to VRAM persist (`vram-persist`).

(Built 2026-11-18, before the run:)

`rednavi_ladder33=3 rednavi_sdma_test=1` on top of the rung 2 boot-args. After the rung 2 steps it runs `sdmaTest()` as on the 7800 XT: DisallowGfxOff, a probe of CPU access to VRAM, `rn_gfxhub_enable` (GC memory hub on VRAM and a GART window, with the gc_11_0_0 offsets), then SDMA0 gets a ring in VRAM at 0x0C000000 (192 MB) and writes 0xDEADBEEF to 0x0C002000, which the CPU reads. Results are the properties `sdma-test`, `gcvm-readback`, `vram-persist`, `sdma-scan` and `sdma-smu`. **Leave `rednavi_mmhub` unset:** its register table is MMHUB 3.0.0, the Navi 33 one is 3.0.2 (offsets 0x80 lower, `kRNMmhubRegs302`). The VRAM pools that `sdmaTest` sets up for the user client reach 15.25 GB, more than the 8 GB board has; nothing allocates from them in this rung, and they must be sized from the board before rung 4 (compute).

Linux reference for the GFXHUB registers of this card: `docs/logs/navi33/rx7600-gigabyte/gc_sdma_regs_linux.txt` (for example `GCVM_L2_CNTL` 0x80e01, `GCMC_VM_FB_LOCATION_BASE` 0x8000, `GCVM_CONTEXT0_CNTL` 0x1fffe01). Risk: the GFXHUB writes are the first writes of the kext to the memory hub of a Navi 33; the tester's display is on the iGPU, so the card is not driving it.

## Rung 4: graphics ring, compute ring and the MES (4a, 4b and 4c ran on the RX 7600 2026-11-19: pass)

`rednavi_ladder33=4` is rung 3 with the later stages that `sdmaTest()` chains on their own boot-args, in the order of the 7800 XT. Nothing here has run on a Navi 33; the GC offsets are those of gc_11_0_0 (`rn_gc_select`), and the NBIO and doorbell registers used by the compute stage are the tables of the 7800 XT (NBIO 4.3.0): that is the main unknown. The device-local VRAM pool now ends 256 MB below the board's PSP TMR (7.69 GB on the RX 7600), so nothing is handed out past the end of the 8 GB. `ladder33-args` publishes what the kernel parsed of the stage boot-args (`0xffffffff` means not set), so a mistyped name is visible (rung 3 was first run with `rednavi_sdmal_test`).

Run it in steps, one boot each, adding to the rung 3 boot-args (keep `rednavi_mmhub` unset):

- 4a: `rednavi_ladder33=4 rednavi_gc_init=1 rednavi_gfx_test=1`. Properties: `gfx-test` (`ok` 1, `scratch`), `gfx-trace`.
- 4b: 4a plus `rednavi_compute_test=1 rednavi_gc_awake=1`. Property `compute-test` (`ok` 1). With `rednavi_mes_clean=1` the test does not run and `compute-test-skip` says so instead.
- 4c: 4b plus `rednavi_mes_clean=1 rednavi_mes_step=5`. Properties `mes-progress`, `mes-state` and the MES result properties (the compute queue is mapped by the MES, `ok` set when the queue is active).

On Navi 33 with both `rednavi_gc_init=1` and `rednavi_gfx_test=1`, the ring test now holds PFP, ME and MEC halted until the RS64 entries and the direct queue are ready. `gfx-init-rs64` records the halt, entry mask, MEC resume and idle checks. Inspect `gfx-init-error` before interpreting a missing downstream result. Step 4 in `gfx-test` alone does not prove success: check `ok`, scratch and the pointer shadow. The optional MES graphics queue has its own step counter.

On an RX 7600 (GC 11.0.2, macOS Tahoe 25G429), the previous sequence stalled with scratch `0xcafedead`, shadow read pointer 0 and write pointer 8. With the revised sequence in a local build, the entry mask was `0xff`, pre-submit status was zero, scratch was `0xdeadbeef` and both shadow and write pointer were 8. The raw read pointer still read zero. MES reached step 5 and its graphics queue reached step 7 with fence `0x77` and no recorded fault. The local build also had separate display changes. These observations do not establish the sole cause of the intermittent stall or test the RX 7800 XT on hardware.

After a hang: `nvram rednavi-trace` and the last lines of the verbose log. Not verified: every register of these stages on Navi 33.

**4a and 4b on the RX 7600:** `gfx-test` `ok` 1 (`scratch` 0xdeadbeef, `rptr_shadow` = `wptr` = 8, no fault) and `compute-test` `ok` 1 (`scratch` 0xdeadbeef, queue active, `rptr` = `wptr` = 8, no fault). The first 4c run did nothing: `rn_mes_start` returns at once without a doorbell map, so 4c also needs `rednavi_doorbell_test=1 rednavi_doorbell_s2a=1` (as on the 7800 XT; this writes the NBIO doorbell aperture and S2A entries, an unverified block on NBIF 4.3.1). The kext now publishes `mes-skip` when the map is missing.

**4c on the RX 7600 (with `rednavi_doorbell_test=1 rednavi_doorbell_s2a=1`):** the MES runs. `mes-start` `step` 5, `hw_res_ok` 1, `add_ok` 1, `q_active` 1 (the legacy compute queue, doorbell control 0x60000018), `sched_active` 1, `kiq_active` 1, `ring_fence` 3, `api_status` 1, `fault_status` 0, `mepc` and `mcause` 0; the firmware reports scheduler version 0x1026096 and KIQ version 0x6038113 (`mes-fw-version`). The doorbell BAR is 2 MB (`doorbell-info` `length_kb` 0x800) and the aperture and S2A entries were off before the kext enabled them. No hang. Not yet run: a shader dispatch through this queue and the user client (`tools/rn_test.c`).

**First shader on the RX 7600 (2026-11-19, 4c boot-args plus `rednavi_uc_anyone=1`):** `rn_test` PASS (a compute dispatch through the user client: the shader stores 0x600dc0de, the fence is reached) and `rn_test vm` PASS (VMID 1 address space, a buffer mapped at two addresses, the command buffer at 0x7ffffffe0000 storing to 0x400000001000, every refused map). `rn_test info` printed FAIL only because its expectations were those of the 7800 XT (device 0x747e, 3 SE, 60 CU, its firmware versions): the Navi 33 answers are the Linux capture's (device 0x7480, 2 SE x 2 SA, 32 CU, rb mask 0xff, clock 2250 MHz). The expectations are now per device. `MEMORY` reports 6189 MB of device-local VRAM, 77 MB CPU-visible and 2048 MB of GTT; `mall` is 0 MB (Linux's capture value to be checked). `rn_test` has the GC base 0x1260 in its packets, which is also the Navi 33 base. Not run: `rn_test` modes beyond these three, the Mesa bridge and Vulkan on this card.

**`rn_test info` and `bridge_test` on the RX 7600 (2026-11-19):** `rn_test info` PASS with the per-device expectations. `bridge_test` stopped at its ME firmware check (the version 0x9ec of this board against the 7800 XT's 0x9a6 written into the test); the test now checks only the feature level on another board. The bridge also called every card "AMD Radeon RX 7800 XT" (`ac_drm_get_marketing_name`): it now names the 7600 and falls back to "AMD Radeon Graphics". `mesa-bridge/patches/0001-radv-darwin-iokit.patch` carries a copy of the bridge and still has the old name: regenerate it from the Mesa tree. `gpu info` showed `GB_ADDR_CONFIG` 0x444 on the 7600 as on the 7800 XT; not compared with the Linux capture.

**`bridge_test` on the RX 7600 (2026-11-19): PASS.** Device name "AMD Radeon RX 7600", interface 3.64, `address32_hi` 0xffff8000, a shader in the upper half of the address space writing the last page of a 64 MB buffer (0x600dc0de), a dispatch through `ac_drm_*` (sequence 2), the timeline syncobj (the not-yet-signalled point times out as the test expects) and the refusal of a command buffer in the upper half (-102). This is the layer RADV uses. Not run: RADV itself (`libvulkan_radeon.dylib` built for this board, `vk_dispatch`, `vk_draw`); the bundle is on the 7800 XT machine and still has the old marketing name.

## Vulkan (RADV) on the RX 7600, 2026-11-20

Verified on the tester's RX 7600 (device `0x7480`), with the rung 4c kext: `vulkaninfo --summary` lists `AMD Radeon RX 7600 (RADV NAVI33)`, `DRIVER_ID_MESA_RADV`, discrete GPU, `0x1002:0x7480`, Vulkan 1.4.366 (Mesa `bd830ce`, bundle built from `mesa-bridge/patches/0001-radv-darwin-iokit.patch`). `vk_dispatch` compiles a compute shader with ACO, submits it and reads back 64 correct values (`PASS: 64 values right (v[63] = 196)`).

With `rednavi_gfx_queue=1` added to the rung 4c boot-args (the same as on the 7800 XT) the graphics queue is mapped: `rn_test info` reports `HW_IP_COUNT gfx: 1` and passes, and `vk_draw` (a triangle pair on the graphics queue, family flags `0xf`) reads back `PASS: 7140 pixels checked, red upper-left half, blue lower-right half`. Without that boot-arg the queue family has no graphics (flags `0xe`). Run as root, through `run_tool.sh` (a bare `./vk_draw` finds no driver).

Not verified on this card: presentation (`vk_present`, `vk_swapchain`), `vk_stress`, textures (`vk_texcopy`), the Metal plug-in. The framebuffer is not used on this card (the tester's display is on another GPU).

### Stress and repeatability on the RX 7600, 2026-11-20

Reported by the tester, output not seen by the maintainer: `rn_test`, `rn_test vm`, `vk_dispatch`, `vk_draw` and `vk_stress` (`burst 2000`, `barrier 2000`, `multi 5`, `saturate 20`) all passed, no error and no hang, on three reboots with 2 minutes idle before each run (rung 4c + `rednavi_gfx_queue=1`). The same four stress modes pass on the 7800 XT. This is a small run next to the 7800 XT stress record (20000 submits, `saturate 600`); the first boot after a kext change on the 7800 XT once lost a whole `saturate` run, so longer runs and more boots are still worth doing.

## Metal on the RX 7600, 2026-11-22

With the accelerator kext installed, the probe's graphics ring stopped working on this card: `gfx-test` ok 0 (`rptr_shadow` 0, `cp_stat` 0x80838000), the MES graphics queue stayed at step 4, RADV found no graphics queue family and every Metal test failed at `initWithAcceleratorPort`. With the kext loaded but `rednavi_accel2` removed (so its `probe()` refuses), the same machine gave `gfx-test` ok 1 and the queue at step 7 (fence 119). So loading the kext and its dependencies (IOAcceleratorFamily2, AppleGraphicsDeviceControl) is not the cause; our accelerator attaching to the card is. Waiting in `start()` for the probe (kext 0.0.3) had not helped.

Commit 192f9dd: on a card with no display (no `rednavi_fb=1`), the accelerator's `probe()` refuses until the `RedNaviProbe` service is registered, and a thread call re-runs the PCI device's matching once it is. With that kext and the HEAD plug-in (package `mtlpkg5`), four boots in a row on the tester's RX 7600 each gave `gfx-test` ok 1, the graphics queue at step 7, and **all 14 Metal tests of `run_all_metal_tests.sh` passed**: COMPUTE (0 of 256 wrong), AIR, TRI, QUAD, DEPTH, BLIT (including texture to IOSurface, 0 bytes wrong), RASTER, LOADSTORE, FORMAT, VIEW, FC, TEX, IOSURFACE and EVENT (also across two processes). The device name is "AMD Radeon RX 7600 (RADV NAVI33)".

Before the change the same setup failed on every boot reported (three); after it, four of four passed. The mechanism is not seen directly: the accelerator log shows its first accepted probe 18.7 to 20.6 s after boot, and a refused probe leaves no trace, so the logs cannot show whether a refusal and a re-match happened. Not run on this card: presentation, WindowServer, the display.

## Display: the GOP's pipe

The RX 7600 row has `inherit_gop = 1` (`RedNavi/asic_navi33.cpp`). On such a board the kext does not program the display: it takes over the pipe the GOP lit at boot, read-only, and publishes the surface that pipe scans out as the framebuffer. The design and the DCN 3.2.1 snapshot (`RedNavi/navi33_dcn321.h`) are darrenintr's, from the fork in which this already drives a GPU-composed desktop on an RX 7600.

- `RedNaviProbe::probe()` takes the IOFramebuffer slot for an `inherit_gop` board only when the boot console (`IOPlatformExpert::getConsoleInfo`, the GOP framebuffer macOS was handed) lies inside this card's BAR0. On a machine whose monitor is on another GPU the card keeps the read-only personality, and no display register is read.
- `inheritGopPipe()` (in `start()`, before any stage writes to the card) reads `OTG_CLOCK_CONTROL` (bit 8) and `OTG_CONTROL` (bit 0) of pipe 0 first, then the snapshot of pipe 0. It needs a decoding timing, a linear ARGB8888 surface without DCC, TMZ or rotation, the whole picture in the viewport, and a surface below 0x02000000 in VRAM (below everything the kext allocates) and inside BAR0. The pixel clock is worked out from the frame period, timed over four frames of the frame counter.
- Before publishing it requires that the surface is the boot console (`bar0 + offset == v_baseAddr`) and that pipe 0 is scanning it out (no flip pending, earliest address equal to the programmed one).
- It publishes `fb-width`, `fb-height`, `fb-pitch`, `fb-refresh`, `fb-timing`, a one-entry `fb-modes`, `fb-current-mode` 0, `fb-scanout-phys` (BAR0 plus the surface offset), then `rednavi-fb-ready`. `gop-pipe` holds the raw snapshot and `fb-inherit` the outcome (or why it failed). No `cursor-hw`: the cursor stays in software. Mode changes return unsupported, and the pipe has one surface, never flipped.
- When any check fails, `start()` returns false and IOKit starts the boot framebuffer instead. `rednavi_fb=0` forces that.

Status: built and host-tested; not yet run on an RX 7600 in this form (2026-12-12).

