// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Written by darrenintr for RedNavi_navi33; ported to the RX 7800 XT tree on 2026-12-07.
//
// RedNaviVideo: Vulkan Video (RADV VCN 4.0) hardware decode backend for macOS
// VideoToolbox and MediaExtension. Probes VK_QUEUE_VIDEO_DECODE_BIT_KHR on the
// bundled RADV ICD, manages VkVideoSessionKHR + DPB + bitstream buffers, converts
// MP4/AVCC/HVCC payloads to Annex-B NALUs, and decodes NV12/P010 planes ready for
// IOSurface-backed CVPixelBuffers.
#ifndef REDNAVI_RN_VK_VIDEO_H
#define REDNAVI_RN_VK_VIDEO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RN_VDEC_H264 = 0,
    RN_VDEC_HEVC = 1,
    RN_VDEC_VP9  = 2,
    RN_VDEC_AV1  = 3,
    RN_VDEC_CODEC_COUNT = 4
} rn_vk_video_codec_t;

#define RN_VDEC_MASK_H264 (1u << RN_VDEC_H264)
#define RN_VDEC_MASK_HEVC (1u << RN_VDEC_HEVC)
#define RN_VDEC_MASK_VP9  (1u << RN_VDEC_VP9)
#define RN_VDEC_MASK_AV1  (1u << RN_VDEC_AV1)

typedef struct {
    bool     icd_loaded;
    bool     device_opened;
    bool     has_video_queue;
    uint32_t video_queue_family;
    uint32_t transfer_queue_family;
    uint32_t codecs_mask;                         // RN_VDEC_MASK_*
    uint32_t max_width[RN_VDEC_CODEC_COUNT];
    uint32_t max_height[RN_VDEC_CODEC_COUNT];
    uint32_t max_dpb_slots[RN_VDEC_CODEC_COUNT];
    bool     nv12_supported[RN_VDEC_CODEC_COUNT];
    bool     p010_supported[RN_VDEC_CODEC_COUNT];
    bool     coincide_dpb[RN_VDEC_CODEC_COUNT];
    bool     distinct_dpb[RN_VDEC_CODEC_COUNT];
    char     device_name[128];
    char     icd_path[512];
    char     status_reason[256];
} rn_vk_video_caps_t;

typedef struct rn_vk_video_ctx rn_vk_video_ctx_t;
typedef struct rn_vk_video_session rn_vk_video_session_t;

// Open RADV ICD and probe Vulkan Video decode capabilities.
// Never crashes when VCN is disabled in the kernel; populates caps.status_reason cleanly.
rn_vk_video_ctx_t *rn_vk_video_open(const char *vk_dir_override, rn_vk_video_caps_t *caps_out);

// Borrow an already-open RADV VkDevice (zero extra hardware VMIDs, used by RedNaviMTLDriver).
typedef struct {
    void *instance;
    void *physical_device;
    void *device;
    void *gipa;
    int   tx_queue_family;
    int   decode_queue_family;
    uint32_t video_codec_ops;
    const char *const *enabled_dev_extensions;
    uint32_t enabled_dev_extension_count;
    const void *device_features2;
} rn_vk_video_shared_device_t;

rn_vk_video_ctx_t *rn_vk_video_open_shared(const rn_vk_video_shared_device_t *shared,
                                           const char *av_dir_override,
                                           rn_vk_video_caps_t *caps_out);
void rn_vk_video_close(rn_vk_video_ctx_t *ctx);
const rn_vk_video_caps_t *rn_vk_video_caps(const rn_vk_video_ctx_t *ctx);

// Parsed codec configuration (SPS/PPS/VPS/AV1/VP9 extradata from CMVideoFormatDescription).
typedef struct {
    rn_vk_video_codec_t codec;
    uint32_t width;
    uint32_t height;
    uint32_t bit_depth;                           // 8 (NV12) or 10 (P010)
    uint32_t max_dpb_slots;
    uint8_t  nal_length_size;                     // 1..4 for AVCC/HVCC length-prefixed frames, 0 = Annex-B
    const uint8_t *extradata;                     // avcC / hvcC / vpcC / av1C bytes (optional)
    size_t   extradata_size;
} rn_vk_video_config_t;

// Output NV12/P010 plane pointers (typically locked CVPixelBuffer IOSurface planes).
typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t bit_depth;                           // 8 = NV12 ('420v'), 10 = P010 ('x420')
    uint8_t *y_plane;
    size_t   y_stride;
    uint8_t *uv_plane;
    size_t   uv_stride;
} rn_vk_video_frame_out_t;

// Optional output for callers supplying their own planes. The picture is valid
// for the duration of the callback unless detached with rn_vk_video_picture_detach().
// Supply allocation/allocation_bytes for two planes in one host allocation, or NULL/0
// for separate planes or unknown allocation bounds. When their layout and the device's
// host-pointer alignments make a bounded import eligible, one reference to the owner is
// held until the backend releases the mapping (which may stay cached across pooled
// frames until eviction or session destroy); the backend may still stage the transfer
// if it declines the import. Otherwise (or without alignment data) the frame is
// downloaded and copied row by row.
// Eligibility does not imply the buffer is mapped as shared VRAM.
typedef struct rn_vk_video_picture rn_vk_video_picture_t;
typedef int (*rn_vk_video_picture_fn)(void *user_ctx, void *frame_opaque,
                                      rn_vk_video_picture_t *picture,
                                      uint32_t width, uint32_t height, uint32_t depth);
int rn_vk_video_transfer_picture(rn_vk_video_picture_t *picture,
                                 const rn_vk_video_frame_out_t *out,
                                 void *allocation, size_t allocation_bytes, void *owner,
                                 void (*retain)(void *), void (*release)(void *));

typedef struct {
    uint32_t surface_id;      // in: IOSurfaceGetID(io) (0 disables VRAM twin)
    uint32_t fourcc;          // in: 'x420', 'xf20', '420v', '420f'
    bool     force_host_copy; // in: true when caller requires valid CPU IOSurface bytes
    bool     twin_written;    // out: true if VRAM twin holds this decoded frame
    bool     host_skipped;    // out: true if Phase 2 skipped Copy #2 (RN_SHARE_HOST_STALE)
    uint64_t token_hi;        // out
    uint64_t token_lo;        // out
} rn_vk_video_vram_share_t;

int rn_vk_video_transfer_picture_vram(rn_vk_video_picture_t *picture,
                                      const rn_vk_video_frame_out_t *out,
                                      void *allocation, size_t allocation_bytes, void *owner,
                                      void (*retain)(void *), void (*release)(void *),
                                      rn_vk_video_vram_share_t *share_io);
int rn_vk_video_publish_vram_twin(rn_vk_video_picture_t *picture,
                                  const rn_vk_video_vram_share_t *share,
                                  uint32_t post_unlock_seed);
int rn_vk_video_materialize_vram_twin(rn_vk_video_session_t *session,
                                      uint32_t surface_id,
                                      rn_vk_video_frame_out_t *out);
// Detach a picture inside picture_output so rn_vk_video_transfer_picture() can run
// asynchronously on a dedicated transfer queue while decoding the next packet.
// Release all detached pictures with rn_vk_video_picture_release() before destroying
// the session.
rn_vk_video_picture_t *rn_vk_video_picture_detach(rn_vk_video_picture_t *picture);
void rn_vk_video_picture_release(rn_vk_video_picture_t *picture);
// Set before submitting packets. Applies to both submission and EOS drain,
// taking precedence over the legacy plane callback.
void rn_vk_video_set_picture_output(rn_vk_video_session_t *session,
                                    rn_vk_video_picture_fn output, void *user_ctx);

// Session lifecycle (requires caps->has_video_queue && codec supported).
int rn_vk_video_session_create(rn_vk_video_ctx_t *ctx, const rn_vk_video_config_t *cfg,
                               rn_vk_video_session_t **out_session);
void rn_vk_video_session_destroy(rn_vk_video_session_t *session);

// Decode one compressed video frame (AVCC/HVCC/Annex-B/OBU/VP9 frame) into NV12/P010 output.
// Returns 0 on success, -EAGAIN when buffered (B-frame reordering), or negative errno on error.
int rn_vk_video_decode_frame(rn_vk_video_session_t *session,
                             const uint8_t *sample_data, size_t sample_size,
                             bool is_keyframe, uint64_t pts_ns,
                             rn_vk_video_frame_out_t *out_frame);

// Streaming / B-frame-preserving decode callback API (used by VideoToolbox bridge).
// Each submitted packet carries an opaque pointer + optional release callback; the decoder
// invokes emit_cb in display order with the exact frame_opaque matching each decoded picture.
typedef void (*rn_vk_video_opaque_release_fn)(void *frame_opaque);
typedef void (*rn_vk_video_emit_fn)(void *user_ctx,
                                    void *frame_opaque,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t bit_depth,
                                    const uint8_t *y_plane, size_t y_stride,
                                    const uint8_t *uv_plane, size_t uv_stride);

int rn_vk_video_decode_submit(rn_vk_video_session_t *session,
                              const uint8_t *sample_data, size_t sample_size,
                              bool is_keyframe, int64_t pts,
                              void *frame_opaque,
                              rn_vk_video_opaque_release_fn opaque_release,
                              rn_vk_video_emit_fn emit_cb,
                              void *user_ctx);

// PTS and DTS share a time base. INT64_MIN represents an unknown timestamp.
int rn_vk_video_decode_submit_timed(rn_vk_video_session_t *session,
                              const uint8_t *sample_data, size_t sample_size,
                              bool is_keyframe, int64_t pts, int64_t dts,
                              void *frame_opaque,
                              rn_vk_video_opaque_release_fn opaque_release,
                              rn_vk_video_emit_fn emit_cb,
                              void *user_ctx);

// Drain all delayed B-frames in display order and reset decoder state for reuse.
int rn_vk_video_decode_flush(rn_vk_video_session_t *session,
                             rn_vk_video_emit_fn emit_cb,
                             void *user_ctx);

// Pure host-testable bitstream helpers (AVCC/HVCC extradata parsing & Annex-B conversion).
typedef struct {
    uint8_t  nal_length_size;                     // 1..4
    uint32_t sps_count;
    uint32_t pps_count;
    uint32_t vps_count;
    uint8_t  profile_idc;
    uint8_t  level_idc;
    size_t   annexb_header_bytes;
} rn_vk_video_extradata_info_t;

// Parse MP4 avcC (H.264) or hvcC (HEVC) extradata and optionally emit Annex-B parameter sets.
int rn_vk_video_parse_extradata(rn_vk_video_codec_t codec,
                                const uint8_t *extradata, size_t extradata_size,
                                uint8_t *annexb_out, size_t annexb_cap,
                                rn_vk_video_extradata_info_t *info_out);

// Convert length-prefixed AVCC/HVCC sample data into Annex-B (00 00 00 01 prefixed) stream,
// recording slice offsets if slice_offsets_out is provided. Returns bytes written or < 0.
int rn_vk_video_length_prefixed_to_annexb(const uint8_t *src, size_t src_size,
                                          uint8_t nal_length_size,
                                          uint8_t *dst, size_t dst_cap,
                                          uint32_t *slice_offsets_out, uint32_t max_slices,
                                          uint32_t *slice_count_out);

#ifdef __cplusplus
}
#endif

#endif
