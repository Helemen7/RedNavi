# M6: WindowServer composes on the GPU (2026-11-07)

State at the end of the day, measured on the RX 7800 XT desktop (macOS 15.8.2, 1920x1080). Everything below was run on that machine unless it says otherwise.

**Result.** WindowServer picks the Metal compositor for the display, CoreAnimation renders through the RedNaviMTL plug-in (RADV), CoreDisplay's GPU display pipe runs its pass and hands the frame to the accelerator's display pipe, which copies it into the scanout. The user saw an accelerated desktop with transparency. It is not stable yet: WindowServer crashes within seconds of moving the mouse (see "Open"), and the frames glitch.

The chain of causes, in the order they were found. Each step was a reason the screen stayed black or the compositor stayed on the CPU. The reference for what is asked of a driver is the shipped macOS code (symbols and disassembly of what the Mac itself ships) and facts passed on from a study of another driver; no code was copied.

## 1. WindowServer chose the software compositor

- `SkyLight` decides once per process, at first use, whether Metal can composite: `WSSystemCanCompositeWithMetal` enumerates `MTLCopyAllDevices` and sets `metal_lovin` if one device answers NO to `-isHeadless`. WindowServer starts at boot, before the accelerator registers (about 90 s later with `rednavi_accel2_delay=90`), so it saw no device and stayed on `CompositorSW` for its whole life. After a manual restart of WindowServer (`killall -9 WindowServer`) the check passes. A permanent fix is to keep the I/O registry busy until the display is armed (the reference driver does this with `adjustBusy`), not done yet.
- `-[MTLIOAccelDevice isHeadless]` is bit 11 of `_configBits`, which comes from the accelerator's answer to the device client (selector 2, `IOAccelDeviceGetConfig64`). Ours is 0, so NO: that was not the blocker. `configIsHeadless()` of the family was never called.

## 2. The display surface had no IOSurface

- `CDDisplay::begin_update` puts the software compositor in the update when the display surface has no IOSurface (byte `+0x40` of the `CDSurface`, set by `CoreDisplay_DisplaySurface_GetIOSurface == NULL`). CoreDisplay hands out IOSurface-backed surfaces only if `CoreDisplay::UseIOPresentment()` is true.
- `UseIOPresentment` needs the user default `useIOP` and a vendor mask: the vendor of each `IOFramebuffer` is read from the substring of its **class name** (`Intel`, `AMD`, `AppleParavirt`, `NVDA`; read from CoreDisplay's strings). The framebuffer class was `RedNaviFB`, an unknown vendor, so the answer was NO. Now `AMDRedNaviFB` (`RedNaviFB/kern_fb.cpp`). Without the rename nothing below is reachable.
- CoreDisplay also asks the graphics control (`RedNaviGraphicsControl`, attached to the PCI device) for command 0x921 (link configuration of a head, 0xb0 bytes, timing in the layout of `IODetailedTimingInformationV2` from byte 12) and 0x711 (extended capability, type 0x10, 0x196c bytes). Both are answered from the probe's new property `fb-timing`. 0x925, 0x2001 and 0x941 are still refused and nothing breaks.

## 3. The transaction was refused by the family

`IOAccelDisplayPipeUserClient2::transactionEnd` returned an error before our pipe was reached. Found with `fbt` return probes (`tools/k_notready.sh`, `tools/k_txret.sh`, `tools/k_txend.sh`) and the disassembly of the function:

| Return | Cause | Fix |
|---|---|---|
| `kIOReturnNotReady` 0xe00002d8 | `IOAccelDisplayPipe::isActive()` (byte `pipe+0x298`) was 0: the table of scanout memories held 8 entries, the pipe is rebuilt on every display change (35 times in 10 minutes), later scanout maps were not recognised | ring of 64 |
| `kIOReturnNoMemory` 0xe00002bd | `newSysMemory` returned NULL: `IOAccelSysMemory` is declared abstract in the family | `RedNaviSysMemory`, a concrete subclass that overrides nothing (the shipped AMD one overrides only `init` and `free`) |
| `kIOReturnNoResources` 0xe00002be | `IOAccelMemoryMap::prepare()` false because our `commitIntoGPUPageTable` said false for non-scanout maps, and `IOAccelVidMemory::wire` failed because the stub's `allocPhysical` returned 0 | commit and update say true for every map; `allocPhysical` and `deallocPhysical` say success (nothing is allocated: the CPU reads the surface in `performTransaction`) |

After these, `performTransaction` runs about 10 times a second with a 1920x1080 BGRA surface and copies it into the scanout.

## 4. CoreDisplay's GPU pipe needs Metal features the plug-in lacked

- `RunFullDisplayPipe` asserts when `m_combinedLUTTexture` is nil. It is a `R32Float` 1D array texture (16384 x 3 or 6). The plug-in accepted only 2D and 3D. 1D and 1D array textures are now one image row per slice (`RedNaviMTL/compute.m`), blits with a slice move the row.
- Command buffers: `-commitAndWaitUntilSubmitted` is the private commit that SkyLight's `MetalContext::Flush` sends (found by counting the selectors sent inside `Flush` with `tools/ws_flush.sh` and decoding them with `tools/ws_msgs_decode.py`). It was not implemented, so every command buffer of CoreAnimation was enqueued, filled and released without ever running (the plug-in now logs "command buffer released without commit"). `commitAndWaitUntilSubmitted`, `...Scheduled` and `...Completed` now call `commit`, which is synchronous here. This was the last step to a non-black screen.

## Installing kexts on this machine (lessons)

- `rn_install.sh` only calls `kmutil load -p`, which loads the kext for the running kernel. The auxiliary kernel collection (`/Library/KernelCollections/AuxiliaryKernelExtensions.kc`) is rebuilt on the next boot only after the user approves the changed extension in System Settings (Privacy & Security). Until then the previous build keeps loading. Check the collection's date and a string of the new build in it (`grep -a`), and the size of the loaded kext in `kmutil showloaded`, before trusting a test.
- The script leaves a kext alone when `/Library/Extensions` already holds an identical copy. To force the rebuild remove the kext first.
- The Makefile did not list `stubs.inc` as a dependency of `RedNaviAccel2`, so an edit of that file was built into nothing; fixed.
- A WindowServer that cannot restart (assertion, crash loop) makes the userspace watchdog panic the kernel after 120 s. Two panics of 2026-11-07 were that, not the kexts.

## Open (not fixed yet)

- WindowServer crashes a few seconds after the first mouse movement: `memmove` in `+[RedNaviMTLBuffer syncNoCopyIn:]`, called from `commitBody` (SIGSEGV once, SIGBUS once). It is the copy of buffers made over the caller's memory (`newBufferWithBytesNoCopy`) when the memory has gone.
- Visible glitches on the first frames, and the frame rate is low: `performTransaction` and the plug-in copy whole surfaces on the CPU every time; each command buffer waits on RADV fences.
- The compositor choice is still made at boot with no device (restart WindowServer by hand once the accelerator is attached).
- `performTransaction` does not wait for the GPU to finish the surface (the reference driver waits up to 100 ms for a per-surface ready flag). It used to be right because `commit` was synchronous; since the async commit below the plug-in reports the frame (RN_PRESENT_FRAME_DONE) when the scanout copy is done, but the kernel path is unchanged and this has not been re-checked.
- `+0x08 = 0x30844300` of the accelerator configuration (shared events, bit 14) was not applied.
- Video decode (no IOGVA* or VA driver) and AGDP are not implemented.

## Performance work of 2026-11-09

What changed in the Metal plug-in (`RedNaviMTL/compute.m`, `rn_vk.c`), with what was measured on the desktop (log in `/private/var/tmp/rednavi-metal-0.log`, written when `/Users/Shared/rednavi-log` exists; per-call chatter is left out of it):

- **Async commit.** `commit` queues the command buffer on one serial queue and returns; handlers, presents and the semaphore run at the end of the body, on the queue. A buffer that waits for an event runs on the caller's thread after the queue is drained. `commitAndWait*` really wait. Verified: runs on the desktop; the effect alone was not isolated.
- **One submit per command buffer.** `rn_vk_batch_begin/end` record the render passes into one Vulkan command buffer, with one submit and one fence wait. Anything that needs the card's results submits first: a dispatch, a copy, the host reading an image the batch uses, an image being destroyed, an event signal or wait. Framebuffers and the descriptor pool of the recorded passes live until the submit; `setBytes` buffers are kept until then (a freed one goes to the buffer cache and the next pass would overwrite it). The barrier at the end of a pass now also makes its writes visible to the next pass (sampling, blending, transfer). The scanout copy is recorded in the same submit (`rn_vk_batch_copy`). Verified: per command buffer 1 ms during window animation, down from 2.3 to 3.5 ms, about 300 command buffers a second, the plug-in about 30% busy. First build crashed WindowServer (a null framebuffer in `CmdBeginRenderPass`), fixed.
- **Unchanged textures are not copied or uploaded again.** `syncFromSurface` and `syncFromBuffer` compare row by row and mark the image dirty only if something differs. Unverified in isolation.
- **Format views of the card's copy of a scanout surface** (`rn_vram_as`): a texture view with another pixel format of the same texel size samples and renders through the card copy, not the texture's own old image. Whether this changed the glitches was not established.
- **HOST_READ barrier** at the end of a pass: it removed the large black streaks in the dump of the rendered frame.
- **Debug flags cost time.** `rednavi-scandump` (a GPU readback and a PNG every 2 s, up to 148 ms) and a file log with every call made idle commits take 35 ms. Both are off unless wanted.
- **Frame counter** in the stats log (`frames: N reached the scanout in 5 s, longest gap, gaps over 12 ms`).

Still open after this: about 10% of frames arrive more than 12 ms after the last (longest gaps 185 to 290 ms; the worst single commit is 127 ms, so part of it is outside the plug-in); RADV compiles a shader the first time an effect appears (the "pipelines" time, up to seconds in one 5 s interval), a pipeline cache on disk would remove that; 100 to 200 large buffers or textures are made every 5 s during animation; the scanout is copied 230 to 300 times a second, more than the refresh, into the one surface the display reads (no double buffer, no flip at vblank, so tearing is possible); corner radius and checkerboard glitches seen by the user are not explained: the dump of the rendered frame (`rednavi-scandump`) shows correct corners on the frames looked at.

## Hardware cursor (2026-11-09)

The cursor is no longer drawn into the scanout surface by the kernel. RedNaviFB answers `kIOHardwareCursorAttribute`, converts the image with `convertCursorImage` (32-bit ARGB, 64x64 descriptor) and hands it to the probe through the platform functions `rednavi-cursor-image` and `rednavi-cursor-state`. The probe copies the image (pre-multiplied alpha, pitch 64 pixels) to VRAM 0x0A200000 (64 KB, taken from the start of the CPU-visible pool) and programs the HUBP0 cursor plane (`CURSOR0_0_*`, `HUBPREQ0_CURSOR_SETTINGS`) and the DPP0 cursor input (`CNVC_CUR0_CURSOR0_CONTROL`). Sequences and field layouts are from Linux `hubp32_cursor_set_attributes`, `dpp3_set_cursor_attributes` and `hubp1_cursor_set_position`; position handling is as amdgpu_dm does it (a cursor partly off the left or top edge moves its hot spot, the position is never negative). The registers are written again after a live mode change. Properties: `cursor-hw` and `cursor-diag` on the probe node. Boot-arg `rednavi_hwcursor=0` keeps the software cursor.

Verified on hardware (the desktop, 7800 XT): the cursor shows and follows the mouse. Not verified: other modes and sizes, `CURSOR_DST_X_OFFSET` scaling (reference clock of 50 MHz read off the 1080p60 capture), no OTG update lock around the register writes (Linux takes one) (on an RX 7600 pipe 0 has the cursor's own lock since 2027-01-02, see below), mono and inverted cursors (not used; the plane only takes the colour format).

On an RX 7600 at 1920x1080, 180 Hz a change of the cursor image made the display underflow now and then, seen as a short streak: 6 times in 3718 changes. In each one looked at, the writes had ended shortly after VUPDATE. `cursorProgram` now holds `CUR_VUPDATE_LOCK_SET0` meanwhile and waits for VUPDATE to pass when it is less than 70 us away, as Linux does; none in 10745 changes ([log](logs/navi33/rx7600-ryzen/cursor-lock.txt)). Only for pipe 0 of Navi 33; the other cards and pipe 1 write as before.

A lesson: the converter packs the rows with the cursor's own width, not with the descriptor's 64. Read as pitch 64, a 32-pixel cursor showed as two squashed copies side by side; RedNaviFB now spreads the rows out.

## Old pixels on the screen: changes from reading the code (2026-11-10, unverified on hardware)

Written while the test machine had no working display; none of this has run on the card.

- The cache of card copies of CoreDisplay's scanout surfaces (16 entries) dropped its oldest entry whatever was still in use. A surface whose copy was gone was then sampled from the texture's own image, which direct scanout never draws into: old pixels in exactly the rectangles a frame carries over from the one before. The cache now drops the least recently used entry, and a sampled scanout surface without a copy gets one filled from the picture on the screen. How often the cache really turned over is not known (count the `direct scanout: card copy for IOSurface` lines per surface in the plug-in log).
- A direct pass counted as a finished frame only if its first draw was not a `ColorFill`. A pass that fills and then draws would have been left out, and stayed off the screen until the next change. Now only a pass whose draws are all fills is left out.
- A blit between display surfaces ended the open batch with a submit and a wait of its own; it is now recorded in the batch.
- A host write into a scanout surface (`replaceRegion`, a blit from a buffer, a blit between different pixel formats) reaches only the texture's own image. Not handled: the plug-in logs `direct scanout: ... writes the host image of scanout IOSurface` when it happens, so the next run says whether a client does it.

## Trails while a window minimizes: the attribute ring's BIG_PAGE (2026-11-21)

During the Genie minimize animation a few small rectangles of old pixels flashed along the path of the window. On the RX 7800 XT the two compositor buffers differed exactly there and the rectangles lay outside CoreAnimation's damage, so they were wrong pixels drawn by the card, not missed updates; barriers, synchronous commits, depth/stencil and texture barriers were ruled out, and screenshots never show them because a capture composes the screen again.

darrenintr found the cause on an RX 7600 (Navi 33, GC 11.0.2). Mesa's `ac_query_gpu_info` sets `discardable_allows_big_page` on GFX10.3 to GFX11 with dedicated VRAM, and `ac_emit_cp_gfx11_ge_rings` then sets `BIG_PAGE` in `SPI_ATTRIBUTE_RING_SIZE` (0x3111C). Our GPU page tables map 4 KB pages (fragment 0, L2 fragment processing off), so the attribute ring is not in big pages, and reads of the ring across shader engines go wrong whenever one draw spans more than one NGG workgroup (more than 256 line vertices or 252 triangle vertices): a Genie mesh or a `CAShapeLayer` ring. The RADV patch (`mesa-bridge/patches/0001-radv-darwin-iokit.patch`) now sets `discardable_allows_big_page = false` on macOS. On the RX 7600 he measured 0 bad results in multi-workgroup line (19 runs) and triangle (30 runs) draws, 60 animated `CAShapeLayer` runs and a 1200-frame dynamic UI test, and a clean live minimize.

His commit also changes the eviction order of an image cache in `rn_vk.c` (keep GPU-authoritative scanout images longer); this tree has no such cache, so that part does not apply here.

On the RX 7800 XT (GC 11.0.3, the same ring code), **verified 2026-11-21**: with RADV rebuilt with the change, the trails of the minimize animation are gone from the live desktop. The rebuilt library must be relinked before it goes into the plug-in's bundle (libz to `/usr/lib`, the others to `@loader_path`, as `scripts/package_metal_test.sh` does); straight from the Mesa build it links MacPorts' libraries, WindowServer gets no Metal device and CoreDisplay aborts at every start. `scripts/rn_install_plugin.sh` now refuses such a library.

## Tools added

`tools/ws_*.sh`, `tools/k_*.sh`: dtrace scripts, run as root on the desktop, each a single question (comments at the top say what and how to run). `tools/ws_msgs_decode.py` turns selector addresses into names on the same boot. `tools/rn_iopmap.c` calls `IOPresentmentGetMap`. `tools/rn_peek*.c` read the scanout through the probe's user client: heavy, they stalled the desktop's network once; do not run them while the machine is in use. `scripts/rn_install.sh` and `scripts/rn_install_plugin.sh` install the kexts and the plug-in executable from `/Users/Shared`.

## WebGL in Brave and the scrolling flicker (2026-11-28)

All of this ran on the RX 7800 XT development machine only.

**Graphics queue hang.** WebGL pages hung the graphics queue. The preamble and the command stream of a frame were two submits, so a job of another process could run between them, and the command stream then read that process's ring addresses from the registers. darrenintr found and fixed this first (their commit of 2026-11-19, "Submit the preamble and the command stream of a frame as one job"). Ported here: `rn_uc_submit_chain` in `RedNavi/rn_uapi.h` (up to 8 IBs in one ring frame, graphics queue only, interface version unchanged), and the bridge uses it when a submit has several graphics IBs. After it, four 60 s Aquarium runs caused no new queue reset. The compute queue still takes one IB per submit.

**Aquarium at 1 frame per second.** Render passes allocated and freed a GPU buffer for every `setBytes` of every draw. The data now goes into the batch arena, as for compute. About 40 frames per second afterwards.

**Flicker of Brave's widgets.** `waitUntilScheduled` returned at once with the asynchronous commit. A command buffer that writes an IOSurface is now reported scheduled only after the surface is written.

**Flicker while scrolling.** With zero copy (the image made over the surface's pages) YouTube flickered while scrolling. What was tried, each by eye in a Brave with its own profile:

| Variant | Flicker |
|---|---|
| zero copy | yes |
| zero copy off (copies by the CPU) | no, but slower (32.6 frames per second in a scripted scroll against 47 to 60) |
| zero copy, synchronous commit | yes |
| zero copy, the surface's seed moved after each write | yes |
| draw into VRAM, the card copies to the surface at the end of the submit | no |

The last one is the default outside WindowServer; `RN_ZC_DIRECT=1` draws straight into the surface again. The surface is loaded into the VRAM image at the start of each batch and what was written is stored at its end. The likely reason for the flicker is that the surface changed for as long as the card was drawing into it, while another process could read it; this is an inference from the table, not observed directly.

Open: the new path costs bandwidth (every surface a command buffer uses is copied in, changed or not). In a scripted scroll the card wait per command buffer was 9 to 11 ms against about 4 ms with direct zero copy, and 55 to 57 frames per second against 103 to 113, with worst pauses of 171 to 239 ms against about 2 s. The two modes did not create the same load (up to 1435 textures and 928 MB alive against about 200), the reason is not known, and one 1024x1024 texture allocation failed in such a run. The branch for shared events with the new path has no test of its own. DaVinci Resolve and Geekbench have not been run since.

## Boot splash hang and black top-third flash under GPU load (2026-11-29)

All of this was tested on the RX 7800 XT development machine (`rednavi_fb=1`, `rednavi_smu_enable=1`).

**Intermittent boot hang on the splash screen.** `RedNaviAccel2::start()` previously published display-pipe capabilities and called `registerService()` immediately, racing `RedNaviProbe::start()`, `AMDRedNaviFB::start()`, and `rnBringUp()` (which attaches `RedNaviGraphicsControl` and powers on the display machine and pipe). In addition, `rednavi_accel2_pipe_hand=1` in `newUserClient(type 4)` handed out `IOAccelDisplayPipeUserClient2` before the pipe was active, and `rednavi-trace-prev` in `RedNaviProbe::start()` failed to copy persisted NVRAM properties exposed as `OSData`.

- `RedNaviAccel2::start()` now holds `provider->adjustBusy(1)` when `rednavi_fb=1` (with a 90 s fallback watchdog) and defers `registerService()` until the end of `rnBringUp()` (after `attachGraphicsControl()`, `found_framebuffer`, and `framebuffer_did_power_on`), then releases `adjustBusy(-1)`. Boot-arg `rednavi_accel2_earlyreg=1` restores the old immediate registration.
- `RedNaviAccel2::newUserClient` refuses `type 4` with `kIOReturnNotReady` when `rednavi_accel2_pipe_hand=1` is set and the framebuffer/pipe is not active yet.
- `RedNaviProbe::start()` handles both `OSString` and `OSData` when saving `rednavi-trace-prev` and `rednavi-trace-accel-prev`.
- Later (2026-12-02, `docs/TEST_MACHINES.md`, "After a hang on the splash"): the registration no longer waits for the 90 s fallback but for `AMDRedNaviFB`, and `rednavi-trace-dmcub-prev` and `rednavi-trace-modeset-prev` are kept too.
- Later (2026-12-24): the bring-up no longer trusts a fixed 1 ms. `found_framebuffer` calls `createDisplayPipe`, stores the pipe in the machine's table after it returns and counts the framebuffer last, while `createDisplayPipe` was where `rnBringUp()` got scheduled, 1 ms ahead. A creating thread held up for longer than that let `rnBringUp()` read a pipe that was not there (the null read of the Navi 33 panic of 2026-11-20) or call `found_framebuffer` a second time without the family's lock. In 13 logged boots of the RX 7800 XT the family was done in time, by about 1 ms. With the new code (release candidate 4, which has the same change plus marks in NVRAM) the card booted to the desktop 17 times out of 17 on 2026-12-24, 9 of them with an empty shader cache, and in 4 of them the pipe came only after 28 to 57 ms, which the old wait would have missed. No panic of the old code was captured, so the race is the likely cause of the boots that stopped on the splash, not a proven one. Now `rnBringUp()` waits until the machine counts the framebuffer and has its pipe (30 s at most, then the pipe is left alone and the accelerator is still registered), the framebuffer is never announced from our side, and `newUserClient` makes the same check before it asks whether the pipe is active. The calls that repeated the family's own work without its lock are gone: `enableAccelerator()` after `display_mode_did_change` and the pipe's two power-on hooks after `framebuffer_did_power_on`.

**Black top-third flash under GPU load.** With `rednavi_smu_enable=1` and static `DCHUBBUB` watermarks from `dcn_replay.h`, dynamic `UCLK` DPM / P-state transitions under GPU memory load could starve `DCHUBBUB` prefetch at the top of active scan; transient load could also trip `stagedQuarantine` after 8 timeouts.

- In `RedNaviProbe::smuProbe()`, when `rednavi_fb=1` and no explicit `rednavi_uclk` is set (disable with `rednavi_uclk_lock=0`), the probe queries the top `PPCLK_UCLK` DPM level via `PPSMC_MSG_GetDpmFreqByIndex` and sets `PPSMC_MSG_SetSoftMinByFreq` to that level (`uclk_floor_mhz`, `uclk_floor_rc` in `smu-info`). Since 2026-11-29 the level then follows the display mode (docs/COMPAT.md, "Power and GPU time").
- `RedNaviProbe::presentStaged()` raises the `stagedExpiries` quarantine threshold from 8 to 30.
- `RedNaviProbe::hpdStep()` publishes `ODM0_OPTC_INPUT_GLOBAL_CONTROL` (`optc-ctl-now`, `optc-ctl-seen`) for read-only underflow inspection.

Verified by the user on the RX 7800 XT desktop after deploying `RedNavi.kext` and `RedNaviAccel2.kext`: boot and display under load work cleanly.


