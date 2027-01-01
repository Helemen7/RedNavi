# Boot-args

A normal installation on the RX 7800 XT needs **no `rednavi_*` boot-arg** ([INSTALL.md](INSTALL.md)). This page is for recovery, tuning and development.

## How they work

- What you give wins over the built-in default. `NAME=0` turns a stage off.
- The card chooses the table. The defaults below apply on the RX 7800 XT and the RX 7700 XT, in a build with the four firmware headers of Navi 32; the RX 7600 has a table of its own ("On the RX 7600" below), in a build with the PSP, SMU and GC headers of Navi 33. A release has both sets. Without them, and on any other card, a boot-arg that is not given is unset, so the CI builds stay read-only.
- `ioreg -rn RedNaviProbe -l | grep rednavi-defaults` shows whether they apply, and why not.
- The kernel keeps only the first **1024 characters** of the boot-args and drops the rest without a word. Check with `sysctl -n kern.bootargs`.
- The table is `RedNavi/rn_boot_args.h`. `make test` fails when this page and the code disagree.

**Verified on the RX 7800 XT (macOS 26.7.3):** boots with no `rednavi_*` boot-arg at all, with the video decoder on (2026-12-23: 1920x1080 at 144 Hz, desktop drawn by the GPU, all 16 Metal tests passed, H.264 and HEVC decoded by the VCN), and a boot with `rednavi_safe=1` (2026-12-22, a build without the video decoder: the firmware's framebuffer, no acceleration). **Not verified:** moving the cable between connectors with the defaults.

## Recovery

| Boot-arg | Effect |
|---|---|
| `rednavi_safe` | `=1`: every other `rednavi_*` boot-arg and every default is ignored. Nothing is written to the card's engines and the firmware's framebuffer stays. |

To go back in smaller steps: `rednavi_accel2=0` (display works, no Metal), `rednavi_gfx_cg=0`, `rednavi_dp_switch=0`.

## On by default

### Firmware

| Default | What it does |
|---|---|
| `rednavi_psp_load=1` | Loads the PSP firmware chain up to the secure OS. |
| `rednavi_psp_ring=1` | Creates the PSP command ring. Everything the PSP loads later needs it. |
| `rednavi_psp_toc=1` | Sends the table of contents; the answer is the size of the protected memory (TMR). |
| `rednavi_psp_tmr=2` | Sets the TMR up. 2: at the top of VRAM, where Linux puts it. 1: at 32 MB, with which the DMCUB does not start. |
| `rednavi_smu_load=1` | Loads the SMU firmware. |
| `rednavi_gc_load=1` | Loads the graphics, RLC, MES and SDMA firmware. |
| `rednavi_smu=1` | Talks to the SMU. |
| `rednavi_smu_enable=1` | Turns the SMU features on (clocks, power). The graphics core does not boot without them. |
| `rednavi_dmub_load=1` | Replaces the firmware's display microcontroller (DMCUB) with ours. The second DisplayPort connector needs it. |
| `rednavi_dmub_psp=1` | Loads it through the PSP, the only way that works on this card. |

### Graphics core

Some names say "test" because they began as one. They now gate the bring-up itself: with any of the first five at 0 there is no acceleration.

| Default | What it does |
|---|---|
| `rednavi_sdma_test=1` | Gate of the whole graphics bring-up: GART, VRAM allocator, SDMA and all that follows. |
| `rednavi_gfx_test=1` | Starts the command processor. |
| `rednavi_compute_test=1` | Gate of doorbells, compute and the MES. |
| `rednavi_doorbell_test=1` | Maps the doorbell BAR. Programs cannot submit work without it. |
| `rednavi_mes_step=5` | How far the MES scheduler is brought up. 5: complete, with the compute queue. |
| `rednavi_mes_clean=1` | The MES maps the compute queue itself; no queue is made by hand first. |
| `rednavi_doorbell_s2a=1` | Routes the doorbells to the graphics core and the MES. |
| `rednavi_mmhub=1` | Sets up the second memory hub (display, video, SDMA side). |
| `rednavi_gc_init=1` | Writes the constant graphics registers Linux writes at start. |
| `rednavi_gc_awake=1` | Keeps the graphics core out of GFXOFF, which loses the queues. |
| `rednavi_gfx_queue=1` | Adds the graphics queue. Metal and Vulkan drawing need it. |
| `rednavi_gfx_cg=1` | Clock gating, and the second SDMA engine running so that the card can lower its clocks. Idle socket power on the RX 7800 XT went from about 180 W to about 45 W. |

### Video

| Default | What it does |
|---|---|
| `rednavi_vcn=3` | Starts the video decoder (VCN). 0: off, macOS decodes on the CPU. 1 and 2 are start modes that do not work ([VCN_BRINGUP.md](VCN_BRINGUP.md)). Needs `vcn_fw.h` in the build. |

The Metal plug-in then offers H.264 and HEVC decoding to every program but WindowServer. The file `/Users/Shared/rednavi-vtdec-off` turns only that part off.

### Programs

| Default | What it does |
|---|---|
| `rednavi_uc_anyone=1` | Any program may use the GPU, not only an administrator's. WindowServer and apps need it. See the note below. |
| `rednavi_bo_budget_mb=4096` | Most host memory, in MB, that GPU buffers may wire. 16 to 16384. Lower it on a machine with 8 GB of RAM. |
| `rednavi_vm_fragments=1` | The page tables tell the card which parts of a video memory buffer are contiguous, up to 2 MB, so that one entry of its address cache (TLB) covers more than 4 KB. Work that reads all over a large buffer gains most. 0: every page on its own. Geekbench 7 Metal went up 17.5 % on one RX 7800 XT ([log](logs/navi32/rx7800xt/vm-fragments.txt)) and 7.9 % on one RX 7700 XT (#154). On that RX 7700 XT random reads of closely packed lines got 11 to 23 % slower in two ranges of buffer size, about 0.9 to 1 MB and 1.5 to 1.8 MB ([log](logs/navi32/rx7700xt-gigabyte/macOS/vram-bench.txt)). Not a default on the RX 7600, where it can be given as a boot-arg: on one of them random reads of one cache line per 4 KB page over 64 MB went from 1.7 to 12.3 billion a second, and copies did not change. |

**Security note on `rednavi_uc_anyone`:** every local program can submit GPU work, and video memory is not cleared before it is given to another program, so one program may read what another left there. Do not use RedNavi on a machine shared with people you do not trust.

### Display

| Default | What it does |
|---|---|
| `rednavi_hdmi=1` | Takes over the picture the firmware lit, on HDMI **or** DisplayPort. 0 selects the older DisplayPort-only path (see below). |
| `rednavi_dp_switch=3` | Moving the cable among all four connectors. 0: HDMI connectors only. 1 and 2 are bring-up stages. |
| `rednavi_hpd_watch=1` | Watches the connectors for a plugged cable. |
| `rednavi_fb=1` | Gives the screen to macOS through `RedNaviFB.kext`. 0: the firmware's framebuffer stays. |
| `rednavi_fb_exp=63` | Bit mask of framebuffer behaviours WindowServer expects (the bits are listed in `RedNaviFB/kern_fb.cpp`). |
| `rednavi_fb_pmreg=2` | Registers the framebuffer's power states. 1 stops the boot at the splash screen. |

### Accelerator

These five and the two `fb_` ones above were verified as a set. Changing one alone is untested.

| Default | What it does |
|---|---|
| `rednavi_accel2=3` | The Metal accelerator. 3: registered with macOS. 2: loaded, not registered. 0: off. |
| `rednavi_accel2_exp=127` | Bit mask of accelerator behaviours (the bits are listed in `RedNaviAccel2/kern_accel2.cpp`). |
| `rednavi_accel2_pipe_class=1` | Our own display pipe class, which the GPU-composed desktop uses. |
| `rednavi_accel2_pipe_hand=1` | Our kext makes WindowServer's display pipe client. 0 leaves it to Apple's family code. |
| `rednavi_accel2_earlyreg=1` | Registers the accelerator at once. 0 waits for the display, for 90 s at most; try it if a boot hangs at the splash screen now and then. |

### On the RX 7600

The RX 7600 (PCI 1002:7480, display taken over from the GOP) has a table of its own, from the RX 7600 release (`release/rx7600`); none of the defaults above apply on it. The table: `rednavi_ladder33=4` `rednavi_psp_load=1` `rednavi_psp_ring=1` `rednavi_psp_toc=1` `rednavi_psp_tmr=2` `rednavi_smu_load=1` `rednavi_gc_load=1` `rednavi_smu=1` `rednavi_smu_enable=1` `rednavi_sdma_test=1` `rednavi_gc_init=1` `rednavi_gfx_test=1` `rednavi_compute_test=1` `rednavi_doorbell_test=1` `rednavi_doorbell_s2a=1` `rednavi_gc_awake=1` `rednavi_mes_clean=1` `rednavi_mes_step=5` `rednavi_gfx_queue=1` `rednavi_gfx_cg=1` `rednavi_power_watch=1` `rednavi_vcn=3` `rednavi_uc_anyone=1` `rednavi_accel2=3` `rednavi_accel2_exp=64` `rednavi_gop_ordered=1` `rednavi_fb_exp=16` `rednavi_dcn321_edid=1` `rednavi_dcn321_modeset=2`. Left out on purpose: `rednavi_fb` (it forces the legacy bring-up), the other bits of `rednavi_accel2_exp`, `rednavi_mmhub`, and every fan, voltage, overdrive and clock policy option. `rednavi_gfx_cg=1` was tested as a boot-arg on one RX 7600 (2026-12-27), and so were `rednavi_power_watch=1` and `rednavi_vcn=3` on another (2026-12-30); the latter needs `navi33/vcn_fw.h` in the build. The table as a whole has been booted on one RX 7600 from this tree (7d1b1804, a build with only the Navi 33 firmware headers, 2026-12-30, no `rednavi_*` boot-arg): `ladder33` is `rung4-done` and the GPU draws the desktop ([TEST_MACHINES.md](TEST_MACHINES.md#rx-7600-macos-machine-ryzen-no-igpu)). That was before `rednavi_vcn=3` was in the table; with it the table has started the VCN on the same card, next to boot-args for other options (2026-12-31). `rednavi_accel2_exp=64` gives programs OpenGL on the card; as a default, without the boot-arg, it has run on the same card (2026-12-31).

## Tuning

Not needed. "If absent" is what happens without the boot-arg.

| Boot-arg | Effect | If absent |
|---|---|---|
| `rednavi_gfxclk` | Fixes the graphics clock, 500 to 2800 MHz. | automatic |
| `rednavi_boost` | 1: the graphics clock comes up at once when the card has been busy without a pause for about 8 ms, and is automatic again 0.3 s later (up to 5 s when it is needed again at once). 0: always automatic; the firmware then takes about 40 ms after a pause. State: `clock-boost` on the `RedNaviProbe` node. Off with `rednavi_gfxclk`, and on the RX 7600 with `rednavi_thermal_mode`. Measured on one RX 7600: work after a pause of 0.4 s is at full speed after about 7 ms, before that after 14 to 16; 37 W at rest either way. | on for the RX 7800 XT and the RX 7700 XT, off for the RX 7600 |
| `rednavi_fan` | The card's fan curve from the start on: five points, hotspot in C and speed in percent, with commas, for example `50:25,65:35,75:45,85:60,95:100,zero=0` ([FAN_CURVE.md](FAN_CURVE.md)). Not on the RX 7600, which has `rednavi_fan_mode`. State: `fan-boot` and `fan` on the `RedNaviProbe` node. | factory rules |
| `rednavi_brightness` | 1: the brightness slider of macOS for a monitor on DisplayPort that answers DDC/CI ([MONITOR_BRIGHTNESS.md](MONITOR_BRIGHTNESS.md)). State: `monitor-hid` on the `RedNaviProbe` node. | no slider |
| `rednavi_uclk` | Fixes the memory clock, 96 to 1300 MHz. Too low for the display mode gives black flashes. | follows the display mode |
| `rednavi_uclk_lock` | 1: memory clock always at the top. 0: never raised. | 2, follows the display mode |
| `rednavi_hwcursor` | 0: cursor drawn by software. | hardware cursor |
| `rednavi_hang_ms` | Time before a GPU job counts as hung, 100 to 9000 ms. | 8000 |
| `rednavi_power_watch` | 0: no `smu-power` readings (watts, clocks, temperatures, fan; once a second, on the RX 7600 five times) on the `RedNaviProbe` node, and no "% GPU" in Activity Monitor. | on |
| `rednavi_userptr_uc` | 1: host memory mapped uncached for the GPU; atomics other than add, exchange and compare-exchange are then lost. 0: cached. | 0 |
| `rednavi_vm_map_noflush` | 1: no TLB flush after a mapping that only fills empty page table entries, as Linux does since GFX9; removing a mapping still flushes. Registering memory with the card takes less time: 268 instead of 380 us for one page in a loop on one RX 7600, where a test of 19896 buffers found no wrong word. | 0 |
| `rednavi_hdmi_modes` | 0: keep the mode the firmware chose. | modes from the EDID |
| `rednavi_hdmi_switch` | 0: do not follow the cable to the other HDMI connector. | on |
| `rednavi_kill_boot_fb` | What to do with a leftover firmware framebuffer (a second, nameless display). 0: keep it. **1 and 3 panic.** | 4, remove it |

## Other cards

| Boot-arg | Effect |
|---|---|
| `rednavi_ladder33` | RX 7600 only: 1 to 4, how far the bring-up goes. It takes **no defaults**: each stage's boot-arg must be given ([NAVI33_LADDER.md](NAVI33_LADDER.md)). |
| `rednavi_ladder32` | RX 7700 XT, in builds before its full start was enabled: 1 to 5, the same for that card ([NAVI32_7700XT_LADDER.md](NAVI32_7700XT_LADDER.md)). |
| `rednavi_psp_tmr_off_mb` | Places the TMR at this VRAM offset instead of the board's own. |
| `rednavi_gop_noaccel` | RX 7600 only: 1 publishes the pipe the GOP lit as the framebuffer even when the GPU queues did not come up (no acceleration). Without it the boot framebuffer stays in that case. |
| `rednavi_gop_ordered` | RX 7600 only: 1 starts the framebuffer and the accelerator in a fixed order (insideee's ordered bring-up), only when the probe reports the inherited pipe, a fixed mode, a ready framebuffer and graphics queue. Read by RedNaviFB and RedNaviAccel2. |
| `rednavi_inherit_flip` | RX 7600 only: 0 keeps one surface on an inherited pipe (no page flips between two), on both heads. |
| `rednavi_unscale_gop` | RX 7600 only: 0 keeps a GOP picture that is scaled to the panel. By default the pipe is reprogrammed to the native size. |
| `rednavi_multipipe` | RX 7600 only: 1 lights a second monitor on pipe 1 (HDMI or DisplayPort). 2 also publishes it to macOS as a second framebuffer. Not verified in this tree. |
| `rednavi_dcn321_edid` | RX 7600 only: 1 reads the EDID of the inherited link over DDC (DCN 3.2.1). |
| `rednavi_dcn321_modeset` | RX 7600 only: mode changes on the inherited pipe (DCN 3.2.1). |
| `rednavi_dcn321_dp` | RX 7600 only: looks for a DisplayPort monitor (AUX, sink caps, EDID) next to the inherited pipe, for `rednavi_multipipe`. |
| `rednavi_smu_monitor` | RX 7600 only: 2 runs the managed SMU loop (metrics, thermal and fan policy) instead of the plain `smu-power` readings. |
| `rednavi_thermal_mode` | RX 7600 only: 1 computes the clock policy and publishes it without applying it, 2 applies it. Turns on the managed SMU loop. |
| `rednavi_thermal_allow_unverified` | RX 7600 only: 1 lets `rednavi_thermal_mode=2` act although the SMU's driver interface version is not the verified one. |
| `rednavi_fan_mode` | RX 7600 only: 1 drives the fan from our own curve. Turns on the managed SMU loop. |

## The older DisplayPort path

Used only with `rednavi_hdmi=0`: it trains the link itself instead of taking over the firmware's picture. It needs `rednavi_dp_init=1 rednavi_edid=1 rednavi_dp_train=1 rednavi_dcn_replay=14`.

| Boot-arg | Effect |
|---|---|
| `rednavi_dp_init` | Prepares the DisplayPort transmitter. |
| `rednavi_edid` | Reads the monitor's EDID over AUX. |
| `rednavi_dp_train` | Trains the link. |
| `rednavi_dp_rate` | Link rate code: 0x06 RBR, 0x14 HBR2. |
| `rednavi_dp_max_rate` | 0x14: a DisplayPort link taken over from the firmware is never trained faster than HBR2. Default: HBR3 when the monitor has it. |
| `rednavi_dp_modes` | 1: on a DisplayPort link taken over from the firmware, offer every mode the link carries, compressed (DSC) or down to 6 bits per colour where 8 bits do not fit. They are then ordinary modes of System Settings, and macOS applies the last one again at every start. If the screen stays black after that, remove the boot-arg from the EFI with the USB stick. On the RX 7600 it only raises the limit of the display clock from 374 to 430 MHz, for modes up to about 422 MHz pixel clock such as 1920x1080 at 165 and 180 Hz (180 Hz has run on one RX 7600 with one monitor); no DSC there. Default: only modes up to 340 MHz pixel clock. |
| `rednavi_dcn_replay` | 1 to 14, how many register groups of the Linux capture are replayed. The framebuffer needs 14. |
| `rednavi_mode` | Start mode, for example `1920x1080@60`. |
| `rednavi_progress` | 1: shows the steps of the start inside the splash screen, between the title and LOADING, and running counters in the lower right corner, until macOS shows its first frame. For a boot that stops there: a photo names the step, and a counter that stands still means the machine hangs. 2: leaves the firmware's picture on the screen instead of the splash until the first GPU frame, so that with `-v debug=0x100 keepsyms=1` the text of a panic can be photographed (diagnosis only: without GPU composition the desktop does not show). |
| `rednavi_testpattern` | 1: colour bars instead of the splash screen. |

## Diagnostics and experiments

For work on the driver. They publish properties on the `RedNaviProbe` node or change one detail for a comparison. Several can hang the machine.

| Boot-arg | Effect |
|---|---|
| `rednavi_dcn_dump_unsafe` | Reads every display register. **Hangs the machine.** |
| `rednavi_kiq_rlc` | Also writes `RLC_CP_SCHEDULERS` in the KIQ test. **Hung the machine.** |
| `rednavi_hdmi_survey` | Reads the firmware's display pipe and stops there: no bring-up. |
| `rednavi_psp_cmd` | Sends one harmless PSP query. This card answers "not supported". |
| `rednavi_smu_setup` | Sends the remaining SMU set-up messages of Linux. |
| `rednavi_gart_test` | SDMA test through four pages of host memory. |
| `rednavi_bo_test` | Buffer test. Needs `rednavi_gart_test=1` and `rednavi_mes_clean=0`. |
| `rednavi_dispatch_test` | First shader dispatch. Does nothing with `rednavi_mes_clean=1`, like the next four. |
| `rednavi_dispatch_store` | The shader of that test stores a value. |
| `rednavi_dispatch_gart` | It stores into host memory. |
| `rednavi_ih_test` | Interrupt ring test. |
| `rednavi_msi_test` | Delivers that interrupt to the CPU. |
| `rednavi_mes_probe` | Publishes the state of the MES. |
| `rednavi_mes_host` | 0: MES working memory in VRAM instead of host memory. |
| `rednavi_kiq_test` | Maps a queue through the KIQ. Needs `rednavi_mes_clean=0`. |
| `rednavi_kiq_step` | How far that test goes. |
| `rednavi_kiq_pipe` | Its pipe. |
| `rednavi_kiq_queue` | Its queue. |
| `rednavi_keepalive` | Resubmits work on every tick of the queue watch. |
| `rednavi_queue_watch` | Samples the compute queue for two minutes. |
| `rednavi_dmub_cmd` | Asks our DMCUB for its features. |
| `rednavi_dmub_mode` | 1: DMCUB windows as VRAM offsets. |
| `rednavi_dmub_min` | 1: only releases the DMCUB reset. |
| `rednavi_vcn_enc_ib` | Adds an encoder job to the VCN self-test. |
| `rednavi_vcn_host` | 0: VCN working memory in VRAM. Programs then get no video queue. |
| `rednavi_vcn_inst` | 1: the second VCN instance. |
| `rednavi_vcn_smudpm` | 0: the VCN firmware does not ask the SMU for its clocks. |
| `rednavi_vcn_ungate` | 1: software clock control with every VCN clock on. |
| `rednavi_fb_pm` | 0: does not ask for the full power state. |
| `rednavi_fb_pmtrace` | Records the power calls in `pm-trace`. |
| `rednavi_fb_notify` | Sends the power notifications from the power attribute. |
| `rednavi_fb_accbacked` | Marks the modes as accelerator-backed. |
| `rednavi_accel2_pipe` | 0: no display pipe bring-up. |
| `rednavi_accel2_stream` | 0: the CPU copy of a 32-bit surface to the display uses `memcpy` instead of non-temporal stores (`movnti`). On by default on every card since the RX 7600 merge. |
| `rednavi_accel2_pipe_nores` | 1: no resource for the scanout. |
| `rednavi_accel2_pipe_retain` | 0: leaves out the extra reference of the hand-made client. WindowServer's exit then panicked the kernel. |
| `rednavi_accel2_legacy_pipe` | Apple's legacy pipe class. Only with `rednavi_accel2_pipe_class=0`. |
| `rednavi_accel2_headless` | 1: reports the family's own answer to "headless?". |
| `rednavi_accel2_delay` | Seconds to wait before the display bring-up. Not given: 0. Until 2027-01 it was 30 on the RX 7700 XT, where the start hung without the wait on 2026-12-23; with `rednavi_accel2_delay=0` the same card started 10 times out of 10 on 2027-01-01 (`docs/logs/navi32/rx7700xt-gigabyte/macOS/start-without-the-wait.txt`). With a wait WindowServer has already chosen to draw the desktop with the CPU: `sudo killall -9 WindowServer` (it ends the session) makes it use the GPU. |
| `rednavi_accel2_wait` | 1: start only after the probe has finished. |
| `rednavi_accel2_regwait` | 1: register only after the probe has finished. |
| `rednavi_accel2_wsaa` | Walks through the WindowServer transitions and logs them. |
| `rednavi_accel2_cfg` | Patches the accelerator configuration, `offset=value,...` in hex. |
| `rednavi_accel2_em_n` | Event machine: first init argument. |
| `rednavi_accel2_em_m` | Event machine: number of stamps. |
| `rednavi_accel2_em_early` | Event machine: stamp address set before init. |
| `rednavi_accel2_stampsize` | Stamp buffer length. |
| `rednavi_accel2_stampfill` | Value for every stamp word. |
| `rednavi_accel2_stampslot` | Value for the first word of every stamp slot. |
| `rednavi_accel2_stampreport` | Stamp size told to the family. |

## No longer used

- `rednavi_keep_boot_fb`: no kext reads it. Remove it.
- `rednavi_fb_dependent`: no kext reads it since 2026-12-25 (`IOFBDependentID` and `IOFBDependentIndex` are always set). Remove it.
- `rednavi_accel_link`, `rednavi_accel_answer`, `rednavi_accel_caps`: the old `RedNaviAccel.kext`, which must not be installed.

## Boot-args that are not ours

| Boot-arg | Why |
|---|---|
| `-wegnoigpu` | WhateverGreen: hides the Intel graphics, so the card is the only display, as on the tested machine. |
| `amfi_get_out_of_my_way=1` | Lets macOS load the plug-in with its ad hoc signature. Set on the tested machine; never tried without it. |
| `ipc_control_port_options=0` | macOS setting, not ours: programs may pass their task port around again. With SIP and AMFI off, Firefox was killed at launch on a tester's machine (macOS 15.8.5, `EXC_GUARD`, `GUARD_TYPE_MACH_PORT`); other Hackintosh projects report that this argument cures it. Not tested here yet. |
| `-v`, `keepsyms=1` | Text at boot and readable panics. Useful when testing, not needed. |

The tested machine also had `e1000=0`, `-igfxonln`, `revpatch=sbvmm`, `-revbeta` and `-lilubetaall`. They belong to its network card, iGPU and macOS set-up, not to RedNavi: do not copy them.
