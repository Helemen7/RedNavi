# VCN 4.0 bring-up (hardware video decode)

The RX 7800 XT has one VCN 4.0.0 instance (hardware ID 12, register base index 1). The goal is hardware video decode for macOS: first the block itself, then Vulkan video decode in RADV, then a VideoToolbox decoder on top. This page covers the first step.

## Stage 1: firmware, power, ring test (verified on hardware, 2026-12-06)

Boot-arg `rednavi_vcn=N` (3 by default since 2026-12-22, see [BOOT_ARGS.md](BOOT_ARGS.md)), with the PSP and SMU stages already running (`rednavi_smu_enable=1`) and the doorbell BAR mapped (`rednavi_doorbell_test=1`). The firmware header `RedNavi/vcn_fw.h` is generated locally from linux-firmware's `amdgpu/vcn_4_0_0.bin`:

```
python3 tools/gen_vcn_fw_header.py vcn_4_0_0.bin RedNavi/vcn_fw.h
```

It is git-ignored like the other firmware headers; without it the stage is compiled out. The result is published in the `vcn-init` property of the `RedNaviProbe` node.

The sequence (Linux `vcn_v4_0.c`):

1. The firmware goes to the PSP (`LOAD_IP_FW`, `GFX_FW_TYPE_VCN` 13). The PSP answers with where it put it, inside the TMR.
2. The SMU powers the block up (`PowerUpVcn`, 0x2A). Before this every VCN register reads 0xFFFFFFFF.
3. Stack (128 KB), context (512 KB), the firmware's shared page and a 4 KB ring are placed in VRAM at offset 0x58000000.
4. The block is started in dynamic power gating (DPG) mode, the mode Linux uses on this card.
5. The unified ring is set up, with doorbell dword 0x312 (`AMDGPU_NAVI10_DOORBELL64_VCN0_1` 0x188 << 1, + 2) routed to the VCN through S2A doorbell entry 4.
6. Ring test: one `VCN_ENC_CMD_END`, padded with NOPs to 64 dwords, written through the doorbell. The read pointer must move.

The modes of `rednavi_vcn`:

| Value | Start | Result on the desktop |
|---|---|---|
| 1 | without DPG, registers written directly | the VCPU never reports in (`UVD_STATUS` stays 4) |
| 2 | DPG, registers written directly through `UVD_DPG_LMA` | ring does not move, with or without the doorbell |
| 3 | DPG, register writes collected in a table that the PSP applies (`LOAD_IP_FW`, `GFX_FW_TYPE_VCN0_RAM` 49) | **ring test passes**: read pointer 0 to 64 in 1 ms |

What decided it: with the firmware loaded by the PSP into the protected TMR, the host's writes to the cache window registers do not take effect. Linux uses the indirect table whenever the PSP loads the firmware (`indirect_sram`), leaving the firmware window and the stack window's base at 0 for the PSP to fill in. Modes 1 and 2 stay in the code as references, but only mode 3 is known to work.

In DPG mode `UVD_STATUS` reads 0xDEADBEEF while the block is gated; that is normal, not a fault. The block wakes on its doorbell, not on a write to `UVD_RB_WPTR`.

## Next

- Decode messages on the ring (session create, decode, destroy) from a user-space test, then RADV's `VK_KHR_video_decode_*` through the bridge.
- A VideoToolbox decoder plug-in on top of that.
- Interrupts: the ring test polls; decode fences will need the VCN's IH source.

## Stage 2: IB test in the kext (not working, 2026-12-07)

After the ring test the kext writes a fence, an encoder session create IB (engine 2) and two decode IBs (create and destroy messages), each followed by a fence. Results on the RX 7800 XT:

- With VRAM MC addresses, the fence before the first IB lands; the IB never finishes: the read pointer stays at the job's start, `UVD_STATUS` reads busy (0x46), no MMHUB protection fault. Same with and without a TRAP after each fence and with an END after the job.
- With GART addresses (the same pages mapped into the GART), not even the first fence lands: the MMHUB does not reach these GART pages as set up.

The IBs here are written by hand from the Linux IB test. Darren's driver for the RX 7600 never builds IBs in the kext: they come from RADV through the user client, and its job emits TRAP only when an interrupt handler owns the VCN interrupt. The next step follows that route: the VCN submit path in the user client, and RADV video on top.

Later the same day, following Darren's RX 7600 driver (darrenintr/RedNavi_navi33):

- MMHUB TLB flush through invalidation engine 17 under its semaphore, and the user VM contexts on the MMHUB (`rn_mmhub_flush`, `rn_mmhub_enable_user_contexts`, ported from his `gfx11.cpp`). `rn_gart_flush` only flushes the GC hub. Verified: the flush is acknowledged.
- A GART PTE for a VRAM page takes the offset into VRAM, not the MC address. With the MC address the VCN ran the whole ring and no write landed. Verified: with the offset, fences land at GART addresses.
- The VCN's memory (stack, context, shared page, ring) and the test buffers in system memory behind the GART (`rednavi_vcn_host`, default 1), PowerUpVcn before the firmware load, and instance 1 powered and loaded as well (`GFX_FW_TYPE_VCN1`): all accepted, none of them changes the result.

Every IB still hangs (decode or encode, `UVD_STATUS` 0x46, no fault), with the IB bytes the same as Linux's. The firmware log in the shared page stays empty. Next: a Linux capture on this card (`tools/linux_vcn_capture.sh`: IB test, ring contents, registers) to compare against.
- Without `AMDGPU_VCN_SMU_DPM_INTERFACE_FLAG` in the shared page (`rednavi_vcn_smudpm=0`): same hang. Every register of the DPG list and of the ring setup was checked against `vcn_v4_0_start_dpg_mode` and the vcn_4_0_0 masks; they match.

## IBs work (2026-12-07)

Every IB hung (decoder and encoder, instance 0 and 1, with clock gating on or off) because the IB length counted zero padding:
72 dwords for the decoder message IB and 24 for the encoder one. The firmware reads the trailing zero dwords as packets of size 0
and the queue stops. The ring of Linux's own IB test, recorded with `tools/linux_vcn_capture.sh`, shows lengths 0x2b (43) and 0x15 (21).
With those lengths the encoder session create and the decoder create and destroy messages complete (fence 3 after 1 ms, `ib_ok` 1),
verified on the desktop. Linux also puts an HDP flush (`REG_WRITE` of byte offset 0x7F000, value 0) before each IB; the test does not
need it with the IBs in host memory.

Other findings of the same session: the kernel truncates boot-args at 1024 characters (a test boot-arg past the limit is silently
ignored; read `sysctl kern.bootargs`), and instance 1 runs with base 0x12000, DPG windows 0x48300 and 0x48000, PSP types 58 and 50
and NBIO doorbell entry 5 (`rednavi_vcn_inst=1`).

## Video decode from user space and VideoToolbox (2026-12-07)

The kext takes VCN IBs from user space (`RN_SUBMIT_VCN` in `rn_uc_submit.flags`, the unified queue; sequence numbers carry 0xc0000000) and answers
`AMDGPU_INFO_VIDEO_CAPS` and the VCN entries of `AMDGPU_INFO_HW_IP_INFO`. In the Mesa bridge (`mesa-bridge/patches/0001-radv-darwin-iokit.patch`):
VCN submits go to `RN_SUBMIT_VCN`; the video caps query is forwarded; a submit with more than 8 syncobjs waits on the extra ones from the CPU before it and
signals the extra ones after it with `RN_UC_SYNCOBJ_TRANSFER`. Mesa must be configured with `-Dvideo-codecs=all`, or the codecs are compiled out.
RADV then shows a decode queue family (H.264, H.265, VP9, AV1) and an encode one. Verified: FFmpeg's Vulkan hwaccel decodes the 4K HEVC Main10
wallpaper clip at 235 fps, and a downloaded frame is correct.

On top of that, darrenintr's VideoToolbox bridge (`RedNaviVideo/`, `RedNaviMTL/rn_vt_bridge.m`, from darrenintr/RedNavi_navi33, credited in the files and
the README) decodes through FFmpeg's Vulkan Video. Its GOT hooks reach programs that call VideoToolbox themselves, not AVPlayer: MediaToolbox sits
in the shared cache and binds its calls directly. VideoToolbox also ignores third-party decoder bundles in `/Library/Video/Plug-Ins` for H.264
and HEVC. What works is a decoder registered at runtime with `VTRegisterVideoDecoderWithInfo` and the matching info `{VTIsHardwareAccelerated: true}`:
`VTIsHardwareDecodeSupported` turns true and sessions that want hardware decode get it. The Metal plug-in registers one
(`RedNaviVideo/rn_vt_decoder.m`) in every process it loads into, except WindowServer, when the probe has the property `vcn-ready`
(the VCN self-test passed). The file `/Users/Shared/rednavi-vtdec-off` turns it off.
VideoToolbox waits for every frame it hands to a decoder and calls `finishDelayedFrames` only for clients that ask for temporal processing, so frames
still in FFmpeg's reorder queue are emitted as dropped after 250 ms without input (the last 4 of a clip).

Verified on the desktop (branch `feat/metal3-metal4`): a public `VTDecompressionSession` decodes the clip at 152 fps with 13% of one core; AVPlayer at
148 fps with `VTDecoderXPCService` idle (Apple's software decoder: about 100 fps at 600 to 700%), and its frame 200 is a clean picture;
`WallpaperAerialsExtension` creates VCN sessions while the aerial plays, with `VTDecoderXPCService` at 0%. The aerial on the screen itself was not
seen from SSH (screencapture has no permission there). Not done: Brave, other codecs through VideoToolbox (VP9, AV1), interrupts.

VP9 and AV1 (2027-01-01, RX 7700 XT): `tools/vt_vector_test.m` compares every frame with the sums published for the conformance clips
(`docs/logs/navi32/rx7700xt-gigabyte/macOS/vt-vector-test.txt`). AV1 was right; VP9 had three faults, in the plug-in (a repeated frame hung the client), in RADV
(10-bit at some widths, `mesa-bridge/patches/0004`) and in FFmpeg (a crash, `RedNaviVideo/ffmpeg-vulkan-frames-context.patch`).

VP9 can change its size without a key frame (2027-01-02, RX 7700 XT). FFmpeg then opened a new video session, but the card keeps what the next frames need
from the ones before in the session, and wrote no pictures after that. `RedNaviVideo/ffmpeg-vp9-resize-session.patch` lets the session go on and only replaces the
pools of pictures. Of 64 public clips that change their size 27 were wrong before and 1 after
(`docs/logs/navi32/rx7700xt-gigabyte/macOS/vt-vector-test-resize.txt`). Still open: `vp90-2-22-svc_1280x720_3.ivf`, with three shown pictures of different sizes in
each packet, where the plug-in gives the first and not the last. Not tried: an RX 7600, an RX 7800 XT, a browser or a player.

## The release build, and a hang when a program is killed (2026-12-23)

Verified on the RX 7800 XT with `rednavi_vcn=3` as a built-in default, macOS 26.7.3, no `rednavi_*` boot-arg: `vcn-ready` is set on every boot, a
`VTDecompressionSession` that requires hardware decodes the 4K HEVC Main10 clip at 150 fps with 16% of one core and a 1440p clip at about 300 fps.

**Hang.** A program killed (`kill -9`) in the middle of a decode could leave the VCN dead: every later decode, in any process, waited forever until the
next boot, while the desktop went on. In a loop of "kill a decode, then run a whole one" it happened after 11 kills. The user client released the memory of
the dead program while its jobs were still on the VCN queue. `freeAll` now waits for those jobs first, at most one second. With the fix: 219 kills over two
boots (179 and 40), each followed by a complete decode, without a hang. An earlier hang, seen once without a kill, may have had the same cause; that is not proven.

**Still open**

- The VCN queue has no reset in our kext. If a job hangs for another reason, video decode is gone until the next boot. Darrenintr's Navi 33 driver has a
  queue reset (`rn_vcn4_soft_reset`) to start from.
- AVPlayer shows the 4K aerial at only 4 to 10 fps through the VCN, against 109 fps with Apple's software decoder (`/Users/Shared/rednavi-vtdec-off`), and
  against the 148 fps measured on 2026-12-07. The plug-in installed before this build gave 13 fps, so this build did not cause it. The 1440p clip plays at
  59 fps. The cause is not known; a clip with more frames per second than the VCN path decodes, so that AVPlayer drops the late ones, is a guess.

## Hardware encode through VideoToolbox (2026-12-29)

The runtime plug-in registers an H.264 and HEVC encoder with `VTRegisterVideoEncoderWithInfo`, next to the decoder (`RedNaviVideo/rn_vt_encoder.m`), and VideoToolbox hands it the
sessions that want hardware. The encoder core (`RedNaviVideo/rn_vk_video_encode.c`, RADV's `VK_KHR_video_encode_h264` and `_h265`) is darrenintr's. It comes from pull request #51,
which was made for the old plug-in and offered it by rewriting the import tables of every program that is not Apple's.

- **Off by default.** `RN_VT_ENCODE=1` turns it on for one process, the file `/Users/Shared/rednavi-vtenc-on` for all, and `RN_VT_ENCODE=0` wins over the file. It is never
  registered in WindowServer, nor without `vcn-ready`.
- H.264 and HEVC, 8 bit, no B frames. It takes `420v` and `BGRA`; VideoToolbox converts the rest. It has a Vulkan device of its own (`rn_vk_venc_device.c`).
- When a picture fails, the session reports the error and no new session is made in that process: VideoToolbox falls back to Apple's software encoder.
- **It waits for the picture.** ScreenCaptureKit hands a picture over before the card has drawn it, and locking its surface does not wait for the card. The encoder first waits for
  an empty job on the graphics queue, 1.4 ms on average.
- **A key frame is limited** to 0.3 s of the bit rate. Without the limit one was up to 396 kB at a rate that had fallen to 1.5 Mbit/s, and the receiver asked for the next.
- **Discord's Electron client.** VideoToolbox refuses `EnableLowLatencyRateControl` with -12902 before it asks a registered encoder, as its rate control looks for Apple's own
  hardware. The Rust client (2.0.102170) asks again without it. The Electron client (0.0.429) encodes VP8 on the CPU instead. `RedNaviVideo/rn_vt_lowlatency.m` asks again for it: it
  rebinds that one function, and only where the main bundle is `com.hnc.Discord*`. `RN_VT_ENCODE_LOW_LATENCY=0` turns it off.
  This changes the running Discord client, which Discord's terms may not allow.

**Measured on the RX 7700 XT** (Ryzen 5 7500F, macOS 26.7.5, 3440x1440), without a queue reset:

| Test | Result |
|---|---|
| H.264, 3440x1440, 60 pictures a second (`tools/rn_vt_encode_test.m`) | 7.8 ms to the callback, worst 19.2 ms, before the wait was added |
| H.264, 4096x1714, 60 pictures a second, low latency asked for | 6.9 ms, worst 12.8 ms |
| HEVC, 1920x1080, as fast as it goes | 429 pictures a second |
| Pictures of the screen encoded with an old content (`tools/rn_vt_encode_screen_test.m`) | 222 of 225 without the wait, 0 of 225 with it |

A share of the whole screen in Discord while a window is moved, at most 9 Mbit/s; the quality is Discord's own estimate (VMAF, 0 to 100):

| Client | Encoder | Pictures a second | Quality | CPU for encoding |
|---|---|---|---|---|
| Rust, 3440x1440 | Apple's, in software | 14 to 39 | 36 to 99 | about 255 % of a core |
| Rust, 3440x1440 | the card | 47 to 60 | 90 to 98, once 68 | Discord as a whole: 32 % |
| Electron, 4096x1714 | VP8, in software | 13 to 55 | not read | 129 % (its voice process) |
| Electron, 4096x1714 | the card | 58 to 60 | 60 to 86 | 33 % (its voice process) |
| Electron, 2560x1070 | the card | 60 | 71 to 86 | 23 % (its voice process) |

These are single runs of one to three minutes, by hand, so the movement was not the same in each.

**On the RX 7800 XT** (macOS 26.7.3, 2026-12-29) the same test programs pass, at 60 pictures a second where they are paced:

| Test | Median to the callback | Worst |
|---|---|---|
| H.264, 2560x1440 | 6.6 ms | 18.5 ms |
| H.264, 3840x2160 | 13.5 ms | 32.4 ms |
| H.264, 2560x1440, while the VCN decodes H.264 and HEVC clips | 6.9 ms | 16.7 ms |
| H.264, 2560x1440, under a compute load (`gpu_bench`) | 23.5 ms | 226.7 ms |

HEVC at 3840x2160 reaches 83 pictures a second. Of 334 pictures of the screen, none was encoded with an old content.

**Without a card** `make vt-encode-test` runs the VideoToolbox side with Apple's software encoder behind the same functions, under the address and undefined-behaviour sanitizers.

**Not checked:** a share of more than a few minutes, a share next to a game, HEVC and BGRA pictures of the screen, OBS and browsers, the RX 7600. The VCN queue still has no reset: if a
job hangs, encoding and decoding are gone until the next boot. The copy through VRAM of pull request #51 (e5d0f95) is not taken over.
