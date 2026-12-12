# VCN hardware video encode

Status: **written and built, not run on hardware.** Nothing in this document has been tried on the RX 7800 XT. The host test (`make test`) drives the encode library against a mock Vulkan device; it checks the control flow and the structures handed to Vulkan, not the pictures or the shader.

## What is here

`RedNaviVideo/rn_vk_video_encode.{c,h}` encodes with Vulkan Video on RADV (`VK_KHR_video_encode_{queue,h264,h265,av1}`, the VCN 4.0 block). `RedNaviMTL/rn_vt_bridge.m` exposes it as a `VTCompressionSession` when `RN_VT_ENCODE_ENABLE=1`.

This pass ports darrenintr's encode work from the `darren33` remote (his `RedNavi_navi33` fork, an RX 7600) to the RX 7800 XT tree:

| Feature | From | Notes |
| --- | --- | --- |
| GPU colour conversion BGRA/ARGB to NV12/P010 | 7d00319 | New shader source, see below. Zero-copy host import where the pages allow it, staging copy or CPU conversion otherwise. |
| B-frames (mini-GOP planner, reorder buffer, DTS) | 7d00319 | Library: `max_b_frames` 0 to 2. Bridge: opt-in, see below. |
| HEVC transform hierarchy depth | 3db08e1 | Fixed unconditionally: `max_transform_hierarchy_depth = ctb_diff + 1`. |
| AV1 encode (golden and multi-reference slots, sequence header, av1C) | 189afa5 | The bridge now builds av1C from the encoder's sequence header and level instead of fixed bytes. |
| Pipelined submit ring (2 slots) | 189afa5 | Library only (`rn_vk_venc_submit_frame_async`); the bridge still encodes one frame at a time. |
| Rate-control update on a live session | 189afa5 | `rn_vk_venc_update_rate_control`. Not yet wired to `VTSessionSetProperty`. |
| Standalone encode device | new | `rn_vk_venc_open_standalone`: own Vulkan instance and device with an encode queue. |

Differences from Darren's code:

- The colour-conversion shader is `RedNaviVideo/rn_venc_csc.comp`, written for this tree with the same interface and the same integer arithmetic as the CPU reference (`cpu_rgb_to_yuv_into_buf`). `rn_venc_csc_spv.h` is generated: `sh scripts/gen_venc_csc_spv.sh` (glslangValidator from MacPorts, then `spirv-val`). Both passed on the host; the shader has never executed.
- `rn_vk_venc_encode_frame` and `rn_vk_venc_submit_frame_async` refuse an input stride shorter than one row (`-EINVAL`). The synchronous calls return `-EBUSY` while async slots are in flight.
- The encode device is reachable. The shared device of the Metal plug-in does not enable the encode extensions (`rn_vk_get_video_device_info` reports no video queue), so the bridge opens its own device the first time a session is created.

## Switches

| Switch | Default | Effect |
| --- | --- | --- |
| `RN_VT_ENCODE_ENABLE=1` | off | Hooks `VTCompressionSession*` in the process. Existing. |
| `RN_VT_ENCODE_BFRAMES=1` or `2` | off | Encode with up to that many B-frames between anchors. Output order and decode timestamps then differ from input order, and the last frames come out in `VTCompressionSessionCompleteFrames`. |
| `RN_VK_DIR` | bundle's `vk` directory | Where `libvulkan_radeon.dylib` is looked for. Existing. |

Packed `32BGRA` and `32ARGB` pixel buffers are now accepted (converted on the GPU, BT.709, limited range, 8-bit). They were refused before, so no existing client changes. Biplanar NV12/P010 behave as before: one frame in, one frame out, decode time equal to presentation time.

## Left out

- The MediaExtension packaging and the planar shared-VRAM handoff from 189afa5: they belong to the decode side (`RedNaviVideo/rn_vt_decoder.m`, `RedNaviVideoDecoder.m`), which is handled separately.
- Darren's bridge-side source-pixel-buffer pool, and out-of-band parameter sets in the sample buffers: they depend on bridge infrastructure this tree does not have, and the inline parameter sets still decode correctly. Worth a second pass once the first hardware run works.
- Bounce pipelining in the bridge, and `VTSessionSetProperty` forwarding to the rate-control update.

## Test on the desktop

Not done yet. In order, from a build of this branch with RADV in the bundle:

1. `RN_VT_ENCODE_ENABLE=1` and a small VideoToolbox client (for example `ffmpeg -f lavfi -i testsrc=size=1280x720:rate=30 -t 3 -c:v h264_videotoolbox out.mp4`). The log should print `hardware encode ready on its own device`. If it prints `unavailable`, the reason is in the line.
2. The same for `hevc_videotoolbox`, then AV1 if the driver exposes it. Check that the file plays and that the first frame is a keyframe.
3. A BGRA source (`-pix_fmt bgra`) to exercise the shader. Compare against the NV12 run by eye, then with a PSNR check against the CPU path.
4. `RN_VT_ENCODE_BFRAMES=2`: check decode order and timestamps with `ffprobe -show_frames`, and that the last frames are not lost.
5. Watch the kernel log for GPU faults after every step. A hang on the first encode submit would be the video queue, not this code's logic.

Risks the first run may show: the layout transitions of the encode images, which are kept as Darren wrote them, the descriptor and push-constant layout of the shader, and the DPB slot choice for B-frames.
