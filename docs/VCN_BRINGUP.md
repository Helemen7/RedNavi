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

## Video encode (2026-12-23)

The VCN of the RX 7800 XT encodes. `tools/rn_venc_test.c` opens a Vulkan device of its own on RADV, encodes a moving NV12 picture with `RedNaviVideo/rn_vk_video_encode.c` and writes the stream; FFmpeg's software decoder read every stream back. 8 Mbit/s target, one frame at a time:

| Codec | Size | Time per frame | CPU per frame | Worst luma PSNR |
| --- | --- | --- | --- | --- |
| H.264 | 1920x1080 | 4.2 ms | 0.6 ms | 54.3 dB |
| HEVC | 1920x1080 | 4.2 ms | 0.6 ms | 51.6 dB |
| H.264 | 2560x1440 | 7.9 ms | 1.1 ms | 50.1 dB |
| HEVC | 2560x1440 | 7.9 ms | 1.1 ms | 51.0 dB |

The picture is synthetic and easy to predict, so the PSNR shows that the pixels come through right, not what the quality of a film would be. Compare raw frames: FFmpeg's `psnr` filter converts the colours when only one of its inputs is tagged BT.709, and then reports 27 dB for an exact copy.

RADV's encode queue takes no transfer commands (queue family flags 0x40). The first copy of the encoder in this tree recorded the picture upload on it; darrenintr's current version uploads on the graphics queue, and that is the one in the tree now. The old one was never run here.

### Offered to applications

The plug-in offers the encoder to the VideoToolbox clients of its process (`RedNaviMTL/rn_vt_bridge.m`, after darrenintr's bridge). At load it rebinds the `VTCompressionSession` calls of the images that are not Apple's; a session is a VCN session when the codec, size and pixel format fit, and VideoToolbox's own in every other case. The encoder has a Vulkan device of its own, opened by the first session. A picture is accepted at once and its result reaches the callback on another thread, at most three wait. After a picture the card did not finish, new sessions get VideoToolbox's encoder. `RN_VT_ENCODE_DISABLE=1` or the file `/Users/Shared/rednavi-vtenc-off` turns it off. System frameworks (AVFoundation, ReplayKit, QuickTime Player) are not rebound and still encode in software.

Why it matters: a WebRTC client asks for a low latency H.264 session, VideoToolbox answers -12902 without a hardware encoder, and the client falls back to VP8 on the CPU. A Discord share of 2560x1440 at 60 fps took 1.8 to 2.6 cores that way.

Checked on the 7800 XT with a program that sets up the session as Discord does (H.264 Main, low latency, 9 Mbit/s, 60 pictures a second):

| Input | Size | Time to the callback | Worst luma PSNR | Worst chroma PSNR |
| --- | --- | --- | --- | --- |
| NV12 | 1280x720 | 3.9 ms | 53.6 dB | 50.7 dB |
| BGRA | 1280x720 | 4.7 ms | 57.3 dB | 53.9 dB |
| NV12 | 2560x1440 | 9.6 ms | not compared | not compared |
| BGRA | 2560x1440 | 15.4 ms | not compared | not compared |

Two sessions at once (1440p BGRA and 720p NV12) both kept 60 fps. Not run: full range input (the stream is always marked video range), 10-bit, AV1, B frames, a change of size during a session.

Discord with this build (2026-12-23, 2560x1440 at 60 fps, macOS 26): its log reports `H264 (VideoToolbox)`, 58 to 59 frames encoded a second, one key frame, no CPU limit, and 0.4 to 0.8 of a core in the process that encodes, where VP8 took 1.8 to 2.6. Its own picture quality measurement gave VMAF 95. The colours have not been judged by a viewer.
