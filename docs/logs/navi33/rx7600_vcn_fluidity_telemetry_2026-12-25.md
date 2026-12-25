# AMD Radeon RX 7600 (Navi 33) — VCN 4.0.4 & Compositor Fluidity Telemetry Report

**Date:** 2026-12-25  
**Branch:** `insideee/RedNavi@rx7600-daily` (`9ad36a9`)  
**Hardware & OS:**
- **CPU / Platform:** AMD Ryzen 5000G (Cezanne), PCIe link **PCIe 3.0 x8** (~6.0 GB/s practical DMA ceiling)
- **GPU:** AMD Radeon RX 7600 (Navi 33, `1002:7480`, 8 GB VRAM, 32 MB Infinity Cache, `GB_ADDR_CONFIG = 0x343` / 8 pipes)
- **Displays:**
  - Pipe 0 (DP): `AOC 24G50F` — `1920×1080 @ 144 Hz` (6.94 ms frame budget)
  - Pipe 1 (HDMI): `LG ULTRAWIDE` — `2560×1080 @ 60 Hz` (16.67 ms frame budget)
- **macOS:** 26.6.2 (Darwin 25.6.0 `x86_64`)

---

## 1. VCN 4.0.4 Hardware Video Decode (HEVC 10-bit & H.264 on Navi 33)

### Key Fixes
- **MMHUB 3.0.2 (`-0x80` register delta) & VM mirroring** (`c0770b6`): aligns all 34 MMHUB registers on Navi 33 without mutating `reg_offset[RN_MMHUB_HWIP][0][0] == 0x1a000` (required by MES `SET_HW_RESOURCES`).
- **VCN 4.0.4 unified queue bring-up & `RN_SUBMIT_VCN`** (`33278cc`, `529c2c1`, `572b8de`): bundles `vcn_4_0_4.bin` (`kRNVcnFwVersion = 0x9118037`), gates VideoToolbox registration on `vcn-ready = Yes`, and wires `AMDGPU_INFO_VIDEO_CAPS`, >8 syncobjs (`RN_UC_SYNCOBJ_TRANSFER`), and `errno = -r` in `mesa-bridge/src/ac_apple_iokit.c`.
- **Real `GB_ADDR_CONFIG` read in `vcnInit()`** (`574c926`): replaces hardcoded Navi 32 `0x444` (16 pipes) with hardware `GB_ADDR_CONFIG` (`0x343` / 8 pipes on Navi 33) in `UVD_GFX10_ADDR_CONFIG`, eliminating 100% of tile-swizzle checkerboard artifacts on decoded frames.
- **VRAM bounce buffer + 512 MB host cache budget** (`7ab3e50`): detiles VCN frames VRAM→VRAM before linear PCIe DMA and fits the full 14-frame 4K `x420` aerial ring (`349 MB`) without eviction thrashing.

### Hardware Verification & Telemetry

| Metric | Before (Software Decode / Unfixed VCN) | After (VCN 4.0.4 + `0x343` + Bounce + 512 MB) |
|---|---:|---:|
| VCN ring & IB bring-up (`ioreg vcn-init`) | N/A | `ring_ok = 1` (1 ms), `ib_ok = 1` (`ib_fence = 3`, 1 ms), `mmhub_fault_status = 0` |
| `RN_REQUIRE_HW=1` H.264 decode throughput | N/A | **657 fps** |
| `RN_REQUIRE_HW=1` 4K HEVC Main10 decode throughput | N/A | **174 fps** (0.16 s CPU for 60 frames) |
| Lockscreen 4K Aerial (`3840×2160` Main10, 31 fps) visual quality | Swizzle tile fragments (`0x444`) | **100% pixel-perfect** (`gfx10_addr_config = 835 / 0x343`) |
| `VTDecoderXPCService` CPU usage (4K Aerial) | `163–511% CPU` | **`0.0% CPU`** |
| GPU `completed_jobs_pct` (4K Aerial idle/lockscreen) | `100%` | **`5%`** |
| Board power (`board_power_w`) during 4K Aerial | `115 W` | **`73 W`** (`37 W` desktop idle) |
| Hotspot temperature (`temp_hotspot_c`) | `83°C` | **`66°C`** (`55°C` desktop idle) |
| Memory clock (`uclk_current_mhz`) | Fluctuating | **`1124 MHz` locked** |

---

## 2. Dual-Monitor Compositor Fluidity (144 Hz DP + 60 Hz HDMI)

### Key Fixes
- **Per-head `rn_asyncFlush` pacing + 16-slot intermediate CB ring** (`2b1e6f4`): decouples Pipe 0 (144 Hz) from Pipe 1 (60 Hz) and stops Liquid Glass multi-CB frames from wrapping mid-frame.
- **Skip `QuartzCore` 128-pass `finish() -> waitUntilCompleted` on GPU-only `WindowServer` CBs** (`c18e46a`): eliminates mid-frame pipeline drains triggered by `CA::OGL::MetalContext::set_surface` / `GlassBackgroundFilter` while preserving synchronous execution for `foreign` cross-process `IOSurface` captures (Dock, Mission Control, screenshots).
- **Keep `WindowServer` `MetalBufferPool` `Managed` buffers in cached host RAM** (`7e87278`): prevents CPU write-combined PCIe BAR0 stalls on `256 KB` `CA::OGL::MetalBufferPool` buffers.
- **Preserve Infinity Cache & pipeline Y/UV transfers in `rn_vk_batch_host_copy`** (`50e4f20`): replaces `ALL_COMMANDS_BIT` + global `buf_barrier_out` on `to_image` with `TRANSFER -> TRANSFER` + per-image `VkImageMemoryBarrier`.
- **Keep 2D `copyFromTexture:toTexture:` blits on the GPU inside open batches** (`9d95571`): adds `image_buffer_fits_level0`, `copy_region_compat` (`UNORM <-> SRGB`), view support, and `hostmem <-> card` GPU copy via `host_image_buffer` + `rn_vk_batch_host_copy`, covering `zeroCopy IOSurface -> mipmapped level-0` thumbnail blits.
- **Full-image overwrite staging fast-path** (`818d51f`): `rn_vk_image_staging_overwrite` skips dead-pixel VRAM→RAM `image_readback_now` and `memset(0)` (`bzero_sse_np`) on full overwrites (`syncFromBuffer`, `syncFromSurfaceLocked`, fallback full-rect).
- **Shader warmup & `Wallpaper.appex` HEIF thumbnail deduplication** (`8c2197f`, `9ad36a9`): checks disk cache before `dlopen(libLLVM.dylib)` in `rn_air_stitch_function` / `rn_air_link_runtime` and adds negative caching + in-flight deduplication in `rn_pso_build`.

### General Window Dragging & Compositor Telemetry (DTrace + `sample`)

| Metric | Before | After | Reduction |
|---|---:|---:|---:|
| `CGXUpdateDisplay >= 4 ms` (wall time) | Frequent (`8–11 ms` spikes) | **`0`** (max `2–4 ms`) | **-100%** |
| `CGXUpdateDisplay` ON-CPU time | `8–11 ms` | **max `1–2 ms`** (`0 >= 2 ms`) | **-80%+** |
| `WindowServer` `waitUntilCompleted` (2s window) | `227` | **`0`** | **-100%** |
| `WindowServer` `_platform_memmove` (2s drag sample) | `>50% CPU` | **`0`** | **-100%** |

---

## 3. Stress Case: 10-Second Active Scroll in `System Settings → Imagem de Fundo` (`Wallpaper.appex`)

Measured with simultaneous 10-second `/usr/bin/sample` (`1 ms` interval) across `WindowServer`, `Wallpaper.appex`, `System Settings`, and `WallpaperAerialsExtension`:

| Bottleneck (10s active scrolling) | Before (`529c2c1`) | Mid-patch (`finish()` fixed) | After (`9ad36a9`) | Reduction |
|---|---:|---:|---:|---:|
| `ws_main_thread`: `CA::OGL::MetalContext::finish() -> rn_waitCompleted` | `2,387 ms` | `0 ms` | **`0 ms`** | **-100%** |
| `commitBody`: `rn_vk_image_staging` / `image_readback_now` | `1,431 ms` | `1,161 ms` | **`0 ms`** | **-100%** |
| `commitBody`: `_platform_memmove` (CPU host blit fallback) | `1,409 ms` (`1,142` baseline) | `1,409 ms` | **`0 ms`** (`62 ms` total in WS) | **-96%** |
| `commitBody`: `bzero_sse_np` (staging zero-fill) | `552 ms` | `371 ms` | **`0 ms`** | **-100%** |
| `ws_main_thread`: `AccessComplete -> rn_asyncFlush -> rn_waitCompleted` | `207 ms` (masked behind `finish()`) | `1,787 ms` | **`234 ms`** | **-87%** |
| `WindowServer`: total `semaphore_wait_trap` | `4,896 ms` | `3,379 ms` | **`467 ms`** | **-90.5%** |
| `WindowServer`: total `__psynch_cvwait` | `2,212 ms` | `1,806 ms` | **`297 ms`** | **-87%** |
| `Wallpaper.appex`: `VTMetalTransferSession -> rn_air_translate_stage_tg` | N/A (warmed) | `2,112 ms` (4 threads) | **`0 ms`** | **-100%** |

---

## 4. Atomic Commit Inventory (Ready for Upstream PRs)

All commits below were hardware-validated on RX 7600 (Navi 33) with `make test` passing 100%:

1. `c0770b6` — `RedNavi: wire MMHUB 3.0.2 (-0x80) register delta and add MMHUB TLB flush / VM mirroring`
2. `33278cc` — `RedNavi: add VCN 4.0 unified queue bring-up, RN_SUBMIT_VCN, and Navi 33 VCN 4.0.4 support`
3. `529c2c1` — `RedNaviVideo: gate VT decoder registration on RedNaviProbe vcn-ready property`
4. `574c926` — `RedNavi: program real GB_ADDR_CONFIG into UVD_GFX10_ADDR_CONFIG for Navi 33 VCN 4.0.4`
5. `572b8de` — `mesa-bridge: wire VCN submits, AMDGPU_INFO_VIDEO_CAPS, >8 syncobjs, and errno in ac_apple_iokit`
6. `7ab3e50` — `RedNaviVideo: detile VCN frames via VRAM bounce buffer and raise host cache budget to 512 MB`
7. `8c2197f` — `RedNaviMTL/air: check disk cache before dlopen(libLLVM) in rn_air_stitch_function and rn_air_link_runtime`
8. `7e87278` — `RedNaviMTL: keep WindowServer MetalBufferPool Managed buffers in cached host RAM`
9. `c18e46a` — `RedNaviMTL: skip QuartzCore 128-pass finish() waitUntilCompleted on GPU-only WindowServer CBs`
10. `50e4f20` — `RedNaviMTL/vk: preserve Infinity Cache and pipeline Y/UV transfers in rn_vk_batch_host_copy`
11. `9d95571` — `RedNaviMTL: keep 2D texture-to-texture blits (including zeroCopy IOSurface -> mipmapped level-0) on GPU`
12. `818d51f` — `RedNaviMTL: add rn_vk_image_staging_overwrite to skip dead-pixel readback and zero-fill on full overwrites`
13. `9ad36a9` — `RedNaviMTL: add negative caching and in-flight deduplication in rn_pso_build`

