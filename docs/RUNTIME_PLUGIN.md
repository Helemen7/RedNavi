# The runtime plug-in: what works and what does not

The Metal plug-in in `RedNaviMTL/rt/` (GPL-3.0-only) runs on `rn-m2rt` in the translator repository ([rn-air2spirv](https://github.com/rednavi-devs/rn-air2spirv), branch `main`), which wraps steelbrain's metal2vulkan runtime. It is meant to replace the old plug-in (`RedNaviMTL/compute.m` and `librn_air2spirv.dylib`) for every application. This file is the inventory of what is still in the way. Keep it current: a part is "works" only after a run on hardware.

`tools/rt_features_test.m` produces most of the table below. Each part runs in a process of its own and checks values, so one crash is one line.

## State

On the test desktop (RX 7800 XT, macOS 26.7.3) the window server and every application run on it since 2026-12-26. Two switches, both files, choose it (`RedNaviMTL/rt/loader.c`): `/Library/GPUBundles/rednavi-rt-on` for the window server (a change needs a restart) and `/Library/GPUBundles/rednavi-rt-apps` for everything else (a change counts from an application's next start). `RN_RT_USE=1` or `0` decides for one process. When the window server ends within 45 seconds of its start twice in a row, it gets the old plug-in from then on; the count is in `/private/var/tmp/rednavi-rt-starts-UID`, and `install.sh --new-plugin` clears it (two quick restarts of the machine count as well).

metal2vulkan follows upstream: the translator repository builds its newest commit every day and keeps a pull request open with it (branch `bot/metal2vulkan`). `scripts/test_metal2vulkan.sh TRANSLATOR HOST` builds the plug-in with that checkout and runs the test programs on a machine with the card, without installing anything; merge the pull request when it says `ALL PASSED`. For what only the window server uses, install the bundle and look at the desktop as well. Last move: `8c7990d6` (2026-12-29), which takes the modules of Apple's OpenGL as they are; on the RX 7800 XT the test programs all pass and the OpenGL programs give the same results as with `64c5ee64`.

Seen in applications that day, old plug-in against this one:

| | Old | Runtime |
|---|---|---|
| Geometry Dash, menu (OpenGL), frames per second | 41 to 61 | 143, the display's limit |
| Geekbench 7.1.0 GPU (Metal) | 95699 at best | 113615, 115694, 120590; no failed validation in 3 runs |
| MPSGraph, 18 operations against known results | `maxpool` wrong, `avgpool3` hangs the GPU | all right |
| Vision: classification, lines of text found in a picture (39 on an Intel Mac) | wrong class, 0 | right class, 31 |
| Preview, Xcode | Preview works; Xcode is reported to crash on a second libLLVM | both open; an image is shown right |
| H.264 video in Brave | not measured | 686 frames, none dropped |
| Brave, YouTube Music, Minecraft launcher, VS Code | work | work |

Not tried: hours of use, mode changes and hotplug, games on Metal, any card but the RX 7800 XT.

## Inventory

Measured on the RX 7800 XT on 2026-12-26, old plug-in against the runtime plug-in of 13091bb9, both on the same machine and macOS 26.7.3.

| Part | Old plug-in | Runtime plug-in |
|---|---|---|
| Compute, render, textures, samplers, heaps, fences, events | works | works (`rt_compute_test`, `rt_texture_test`, `rt_render_test`) |
| IOSurface textures, presentation, Core Animation, WindowServer | works | works; WindowServer runs on it on the test desktop |
| Textures over protected IOSurfaces (a film with copy protection on the screen) | ends WindowServer | works in a program of its own (`rt_protected_test`, RX 7700 XT, 2026-12-27); a film with WindowServer on this plug-in was not tried |
| Argument buffers written by hand (`gpuAddress`, `gpuResourceID`) | works | works |
| Argument encoder from a function, with its reflection | works, reflection not checked | works (`rt_reflection_test`) |
| Argument encoder from a buffer binding of a reflection | not checked | works (`rt_reflection_test`) |
| Argument encoder from `MTLArgumentDescriptor`s | crashes | works |
| Visible function tables, compute and render | compute only | works (also `function_table_test`) |
| Libraries compiled from source, with function constants | works | works: the plug-in reads the metallib out of Metal's library and makes its own library of it |
| Linked functions | works | works (also `linked_function_test`), with their reflection. `MTLLinkedFunctions.groups` is not passed on: it is a hint about which linked functions a call may reach, and the translator does not need it |
| Intersection function tables | not offered | not offered: no ray tracing |
| Stitched functions, function graphs (`newLibraryWithDAG:`, used by MPSGraph) | fails in this test | works: Metal's own compiler service writes them, from its twins of the functions |
| CoreImage | works | works: 17 filter chains give the old plug-in's pixel (`ci_test`); kernels from source work, and stitchable functions state their types as an Intel driver does (`ci_kernel_test`) |
| MetalPerformanceShaders | works | works for the kernels tried |
| Dynamic libraries | missing | missing |
| Binary archives | refused | works (`rt_archive_test`) |
| Indirect command buffers, compute | works | works for commands the CPU encodes (`icb_test`) |
| Indirect command buffers, render | missing | works for commands the CPU encodes; a shader cannot encode them |
| Depth bounds | missing | refused |
| Vertex amplification above 1 | missing | refused |
| Mesh and object shaders | refused at pipeline creation | works with a kext that takes both halves of the job in one call (2026-12-27, see [Mesh shaders](#mesh-shaders)); with an older kext refused at pipeline creation |
| Residency sets | works | works |
| Metal IO queues | works | works (Metal's own, over the plug-in) |
| `recommendedMaxWorkingSetSize`, `currentAllocatedSize` | works | works: VRAM less 1 GB (13648330752 on the 7800 XT, same as the old one); buffers, textures and heaps are counted |
| Counters and timestamps | missing | missing |
| Sparse resources | a heap is made; nothing sparse was checked | refused |
| Ray tracing | not offered | not offered |
| Metal 4 | missing | missing |
| MSAA | works | works |
| Pixel formats | lacks 11, 31, 40 to 43, 93, 130 to 135, 140 to 143, 150 to 153, 240, 241, 261 | lacks only 255 (Depth24Unorm_Stencil8, which this hardware does not have) |
| OpenGL (AppleMetalOpenGLRenderer over the plug-in) | works, see `OPENGL_PLAN.md`; `tools/gl_probe.m` shows logic operations ignored and a uniform block beside a texture not bound | works as far as `tools/gl_probe.m` asks (all of it, on the RX 7800 XT, private run of one process) and in Geometry Dash; gaps below |
| VCN video decoding | works | the VideoToolbox decoder is registered and decodes (H.264 2560x1440, 120 frames, 611 fps against 615 with the installed plug-in, `tools/rn_vt_decode_test.m`, 2026-12-26); playback in Brave is right (whether it uses the decoder was not checked); HEVC, VP9 and AV1 decode too (#93); the opt-in hooks of `RN_VT_BRIDGE` are not armed. The build needs FFmpeg (`scripts/build_video_ffmpeg.sh`) |

## Mesh shaders

RADV runs every mesh pipeline as a gang: a graphics job and a compute job that wait for each other through memory. They used to reach the kext as two calls, and it refused the first one (-22). The kext now takes both in one call and puts them on the two rings together (`docs/COMPAT.md`, "Gang submission"); RADV offers mesh shaders only when the kext says it can (bit 1 of `gfx_queue` in `rn_uc_info`).

Checked on the RX 7800 XT on 2026-12-27: `mesh-draw` and `mesh-object-draw` of `tools/rt_features_test.m`, 300 runs over six processes at once, 40 runs killed at random times with a right run after them, and the 77 mesh and object cases of the metal2vulkan conformance corpus: none hangs or is refused by the kext any more (19 cases of the whole corpus lost the device before, one does now, for want of memory: below). 54 give Metal's answer. The other 23 do not:

- indirect mesh commands and SIMD-group matrices in mesh functions are not in the runtime;
- `mesh-barrier-readers` and `mesh-barrier-indirect-object-reader`: a barrier from the fragment stage back to the object or mesh stage inside a pass; the answer is the same each time and is not the one recorded on Apple's GPU;
- `private-memory-of-object-and-mesh-functions` asks for 1.26 GB of scratch in one buffer, above the kext's limit of 1 GB, and loses the device over it;
- the rest are limits and queries the runtime does not answer.

No game or application with mesh shaders was tried, and no other card.

## Testing without the card

`scripts/test_lavapipe.sh` runs the plug-in's test programs on any Mac over Mesa's lavapipe, Vulkan on the CPU. On an Intel Mac on 2026-12-27 they gave the same results as on the RX 7800 XT, with three exceptions: `rt_compute_test` fails its check of the GPU's times against the host's, and `rt_features_test` lacks some more sample counts and hangs in its IO queue part, which its limit of 60 s ends (the cause is not known; the same part passes on the card). It says nothing about RADV, the kext or speed.

## OpenGL

`RedNaviMTL/rt/gl.m` makes the functions: Apple's `libGLVMPlugin` generates an LLVM module from the renderer's request, which the runtime takes as it is since metal2vulkan `36a445d8`. The module does not name its arguments, so the reflection answers the names the renderer binds them by (`rn_gl_name`). A uniform block `k` is at AIR buffer 18 + k in a vertex function and 2 + k in a fragment function. In a GL pass the runtime is given `(znear + zfar) / 2` as `znear`, because the renderer passes `glDepthRange` as the Intel and AMD drivers take it and the runtime maps as an Apple GPU does; lists restart at the restart index too.

`glReadPixels` from a framebuffer over an IOSurface does not come through Metal: `GLEngine` locks the surface (`IOSurfaceLockPlane`) and copies from its pages. The plug-in redirects that call of OpenGL's libraries, in the program's own memory, and waits there for the last command buffer that used the surface (`rn_gl_reads_surfaces`); a flush does not wait. Test: `tools/gl_surface_read_test.m`. Verified on an RX 7700 XT with macOS 26.7.5 only. A program that locks the surface itself after `glFlush` still has to call `glFinish` first.

Points: the runtime rasterizes none of a vertex function without `[[point_size]]`, as Metal does on an Apple GPU. For any other GPU the renderer leaves `glPointSize` to the driver: it puts the size into vertex buffer 0 behind the program's uniforms and says where in the function's `pluginData`, the state the function is drawn in. `rn_sized_text` in `gl.m` makes the function write it, also in place of its own `gl_PointSize` while `GL_PROGRAM_POINT_SIZE` is off; with it on, a function that writes no size gets 1. Test: `tools/gl_points_test.m`. The other values of that state, such as clip planes, are not read.

Missing: geometry shaders (`tools/gl_missing_probe.m`).

## Speed

RX 7800 XT, private runs of one process, old plug-in against the runtime one, 2026-12-26. Tools: `tools/rn_speed_bench.m`, `tools/gpu_bench.m`, `tools/rt_surface_bench.m`, `tools/rn_present_bench.m`. Not measured: games on Metal.

| | Old | Runtime |
|---|---|---|
| Encode a draw / with new bytes (us) | 0.55 to 0.77 / 0.77 to 0.86 | 0.04 / 0.16 |
| Encode a dispatch / with new bytes (us) | 0.56 / 0.62 to 0.66 | 0.26 to 0.31 / 1.24 to 1.29 |
| One dispatch, commit and wait (us) | 63 | 60 |
| 2000 empty command buffers, each (us) | 61.6 | 20.0 |
| Render pipeline: first / the same again (us) | 10000 to 15000 / 62 | 3400 to 4200 / 31 |
| 256-byte buffer made and freed (us) | 430 | 1.1 |
| Arithmetic (TFLOP/s), private copies (GB/s) | 15.9, 489 | 15.2 to 15.6, 503 |
| Render into a 2560x1440 surface, GPU time (ms) | 1.16 | 1.15 (2.06 before the copies went through device memory) |
| Compose 20 surfaces at 1920x1080, all changed, wall (ms) | 8.23 | 7.99 (12.6 before) |
| Device atomics, Private / Managed / Shared buffer (million/s) | not measured the same way | 140000 / 131000 / 129000 |

The atomics were 571 (Managed) and 7 (Shared) before 2026-12-27. The Managed figure was the benchmark's: it timed the first use of a storage mode, which costs 5 ms once. The Shared one was the kext's: it mapped host memory uncached, so that each atomic crossed PCIe, and those PCIe does not have (SUB, AND, OR, XOR, MIN, MAX) were lost. `tools/atomic_ops_test.m` checks all of them.

With `librn_m2rt.dylib` built by `scripts/build_pgo.sh` of the translator repository (profile-guided optimization), a frame of `tools/rt_ca_bench.m` takes 1.22 ms of processor time on an RX 7600 in place of 1.48, and the card's times stay as they are ([log](logs/navi33/rx7600-ryzen/pgo.txt)). Private runs of one process. A SceneKit scene of 300 objects takes 3.43 ms in place of 3.65. The desktop ran on the library for 45 minutes, 30 of them under load, without a reset; the processor time of the window server is not compared yet, and one picture of `rt_ca_test` in 228 differed by one level in 339 pixels, why is not known.

The first draw with a pipeline no longer reads its shader again when the surfaces bound are only read, as those QuartzCore and SkyLight make are: 10.8 us (median of 64) in place of 474 on an RX 7600 with the small shaders of `tools/rt_first_draw_bench.m` ([log](logs/navi33/rx7600-ryzen/first-draw.txt)). For the pipelines of QuartzCore the reading took 4 to 6 ms each, in the thread that draws.

## Geometry Dash, in a level: the vertical blank clock

The level Dash on the RX 7800 XT, 1920x1080 at 144 Hz (the panel runs at 143.98), the game's own vsync setting, the same plug-in in all rows. Three runs each, seconds 2 to 80 of the level, taken with `tools/rn_gl_game_probe.m` (the run's death function returned at once and nothing pressed).

| Frames per second (95th / 99th percentile, ms) | Run 1 | Run 2 | Run 3 |
|---|---|---|---|
| Before, user active | 116.6 (15.3 / 22.0) | 118.6 (14.6 / 21.7) | 119.4 (14.6 / 21.7) |
| After, user active | 143.3 (7.6 / 8.0) | 143.1 (7.6 / 8.1) | 143.3 (7.6 / 8.0) |
| Before, nobody at the machine | 121.9 (14.8 / 21.4) | 121.3 (14.5 / 21.4) | 121.2 (14.8 / 21.3) |
| After, nobody at the machine | 137.0 (8.6 / 15.5) | 137.8 (8.4 / 15.5) | 135.5 (14.0 / 15.6) |

Rendering was never the limit: the GPU is busy about 1.5 ms a frame. The game draws when its display link calls, and the display link skipped 14 to 28 ms. Three faults of `RedNaviFB`'s vertical blank clock, all in `RedNaviFB/kern_fb.cpp`:

- **The timer was late by up to 2 ms.** The kernel may delay a kext's timer by an eighth of the wait, and by twice that while the user is idle. The clock now asks for 3/4 of the time left, again for what is left then, and spins the last 50 us.
- **The period was the last measured interval.** The family writes the time of the call and its distance from the call before. CoreVideo takes that distance as the refresh period and extrapolates with it, so a little noise gave output times seconds off. The clock's own time and period are written there now. This one brought most of the gain (an even timer alone gave 110 to 122).
- **The clock ran free.** It made 144.000 blanks a second, the panel 143.977, so the two drifted through a whole frame every 44 s. The probe now reports the panel's next blank from its scan position (`rednavi-vblank-time`), and the clock follows it to within a few microseconds. This changed the level's figures by nothing measurable.

**Nobody at the machine:** macOS then delays the timers of programs too, so the display link calls later in the frame, and a heavy frame misses the moment at which WindowServer collects it. A keyboard or mouse in use ends that; `caffeinate -u`, repeated every 15 s, stands in for one in a test. Measure with it, or the figures are about 6 lower.

Checked besides: a change to 60 Hz and back (the clock follows in both), the WebGL Aquarium (unchanged), WindowServer alive throughout. Not run: the RX 7600 and RX 7700 XT, and a second display, whose clock has no scan position and runs free. `tools/rn_vbl_probe.c` reads the clock; `vbl-late-max-us` and `vbl-panel-phase-us` on the framebuffer's node show how late and how far from the panel it is.

## Known from reading the code, not yet tried

- A texture over an IOSurface that a shader reaches only through an argument buffer, without `useResource:`, is neither loaded from nor written back to the surface; Metal asks for that call. One that a residency set of the command buffer or its queue names is loaded (`rt_reflection_test`), but what a shader writes to it goes back only with `useResource:usage:`.
- A library that stays Metal's own (a dynamic one) has its functions converted one by one, and their constant values are lost (`rn_own_function`).
- An indirect command buffer is replayed by the CPU as it is executed (`rt/icb.m`): a range or a command that the GPU writes earlier in the same command buffer is not seen.
- Parts upstream's runtime does not have (`docs/METAL-COVERAGE.md` at the pin): argument encoders, stitching, sparse resources, depth bounds, vertex amplification, Metal 4, IO queues, ray tracing, tile shaders. Binary archives are the consumer's job: `RedNaviMTL/rt/archive.m` keeps the digests of the pipelines added to one, not their machine code, which stays in the runtime's own cache on disk. So an archive answers whether a pipeline is in it (`MTLPipelineOptionFailOnBinaryArchiveMiss`), and copying its file to another Mac does not save the compilation there. Tile pipelines are refused.
