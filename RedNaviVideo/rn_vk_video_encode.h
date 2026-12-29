// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Written by darrenintr for RedNavi_navi33; taken over unchanged on 2026-12-23.
//
// RedNaviVideo: Vulkan Video (RADV VCN 4.0.4) hardware video encode backend
// supporting VK_KHR_video_encode_queue, VK_KHR_video_encode_h264,
// VK_KHR_video_encode_h265, and VK_KHR_video_encode_av1.
#ifndef REDNAVI_RN_VK_VIDEO_ENCODE_H
#define REDNAVI_RN_VK_VIDEO_ENCODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "rn_vk_video.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RN_VENC_H264 = 0,
    RN_VENC_HEVC = 1,
    RN_VENC_AV1  = 2,
    RN_VENC_CODEC_COUNT = 3
} rn_vk_venc_codec_t;

#define RN_VENC_MASK_H264 (1u << RN_VENC_H264)
#define RN_VENC_MASK_HEVC (1u << RN_VENC_HEVC)
#define RN_VENC_MASK_AV1  (1u << RN_VENC_AV1)

typedef enum {
    RN_VENC_RC_DEFAULT  = 0,
    RN_VENC_RC_DISABLED = 1, // constant QP
    RN_VENC_RC_CBR      = 2,
    RN_VENC_RC_VBR      = 3,
} rn_vk_venc_rc_mode_t;

typedef enum {
    RN_VENC_FRAME_IDR = 0,
    RN_VENC_FRAME_I   = 1,
    RN_VENC_FRAME_P   = 2,
    RN_VENC_FRAME_B   = 3,
} rn_vk_venc_frame_type_t;

typedef enum {
    RN_VENC_RGB_BGRA8 = 0, // little-endian [B,G,R,A] (kCVPixelFormatType_32BGRA)
    RN_VENC_RGB_ARGB8 = 1, // big-endian    [A,R,G,B] (kCVPixelFormatType_32ARGB)
} rn_vk_venc_rgb_format_t;

typedef struct {
    bool     device_opened;
    bool     has_encode_queue;
    uint32_t encode_queue_family;
    uint32_t transfer_queue_family;
    uint32_t codecs_mask;                         // RN_VENC_MASK_*
    uint32_t max_width[RN_VENC_CODEC_COUNT];
    uint32_t max_height[RN_VENC_CODEC_COUNT];
    uint32_t max_dpb_slots[RN_VENC_CODEC_COUNT];
    uint32_t rc_modes_mask[RN_VENC_CODEC_COUNT];  // bitmask of VkVideoEncodeRateControlModeFlagBitsKHR
    uint64_t max_bitrate[RN_VENC_CODEC_COUNT];
    bool     nv12_supported[RN_VENC_CODEC_COUNT];
    bool     p010_supported[RN_VENC_CODEC_COUNT];
    bool     gpu_csc_supported;
    bool     host_import_supported;
    bool     bframes_supported;
    char     status_reason[256];
} rn_vk_venc_caps_t;

typedef struct {
    rn_vk_venc_codec_t   codec;
    uint32_t             width;
    uint32_t             height;
    uint32_t             bit_depth;          // 8 (NV12) or 10 (P010)
    uint32_t             fps_num;            // e.g. 60
    uint32_t             fps_den;            // e.g. 1
    uint32_t             gop_length;         // IDR interval in frames (default 60)
    rn_vk_venc_rc_mode_t rc_mode;
    uint64_t             target_bitrate_bps; // e.g. 8000000
    uint64_t             max_bitrate_bps;    // e.g. 12000000
    int32_t              constant_qp;        // used when rc_mode == RN_VENC_RC_DISABLED (default 26)
    bool                 low_latency;
    uint32_t             max_b_frames;       // 0..2; forced 0 when low_latency is true
    bool                 allow_frame_reordering;
    uint32_t             max_frame_ms;       // no picture larger than what target_bitrate_bps sends in this time; 0 = no limit
} rn_vk_venc_config_t;

// Input NV12/P010 planes for encoding.
typedef struct {
    uint32_t       width;
    uint32_t       height;
    uint32_t       bit_depth; // 8 or 10
    const uint8_t *y_plane;
    size_t         y_stride;
    const uint8_t *uv_plane;
    size_t         uv_stride;
    int64_t        pts;
    bool           force_keyframe;
} rn_vk_venc_frame_in_t;

// Input packed RGB32 frame for GPU compute color-space conversion -> NV12/P010.
typedef struct {
    uint32_t                width;
    uint32_t                height;
    rn_vk_venc_rgb_format_t format;
    bool                    bt601;          // false = BT.709 (default), true = BT.601
    const uint8_t          *rgb_plane;
    size_t                  rgb_stride;     // bytes per row (must be multiple of 4 for GPU CSC)
    size_t                  rgb_alloc_size; // optional backing size for zero-copy host import
    int64_t                 pts;
    bool                    force_keyframe;
} rn_vk_venc_rgb_frame_in_t;

// Encoded bitstream output buffer (caller-supplied).
typedef struct {
    uint8_t                 *bitstream;
    size_t                   bitstream_cap;
    size_t                   bitstream_size;
    bool                     is_keyframe;
    int64_t                  pts;
    int64_t                  dts;
    rn_vk_venc_frame_type_t  frame_type;
} rn_vk_venc_frame_out_t;

// Pure host-testable frame & DPB planner state.
typedef struct {
    uint32_t gop_length;
    uint32_t max_dpb_slots;
    uint64_t frame_index;
    uint32_t idr_pic_id;
    uint32_t frame_num;
    int32_t  poc;
    int32_t  active_ref_slot; // -1 if no reference frame yet
    int32_t  next_setup_slot;
    uint32_t max_b_frames;
    int32_t  prev_anchor_slot;
    int32_t  prev_anchor_poc;
    uint32_t prev_anchor_fnum;
    int32_t  golden_slot;
    int32_t  golden_poc;
    uint32_t golden_fnum;
    uint64_t coding_index;
} rn_vk_venc_gop_t;

typedef struct {
    rn_vk_venc_frame_type_t frame_type;
    bool     is_keyframe;
    uint32_t idr_pic_id;
    uint32_t frame_num;
    int32_t  poc;
    int32_t  setup_slot;
    int32_t  ref_slot;       // -1 for IDR (L0 past reference)
    int32_t  ref_poc;
    uint32_t ref_frame_num;
    int32_t  ref_l1_slot;    // -1 unless B-frame (L1 future reference)
    int32_t  ref_l1_poc;
    uint32_t ref_l1_frame_num;
    int32_t  golden_slot;    // AV1 multi-ref GOLDEN/ALTREF slot (-1 if unused)
    bool     is_reference;   // true for IDR/I/P, false for non-reference B
    uint64_t display_order;
    uint64_t coding_order;
} rn_vk_venc_frame_plan_t;

typedef struct rn_vk_venc_ctx rn_vk_venc_ctx_t;
typedef struct rn_vk_venc_session rn_vk_venc_session_t;

// Pure host-testable contract helpers.
int rn_vk_venc_validate_config(const rn_vk_venc_config_t *cfg, rn_vk_venc_config_t *normalized_out);
void rn_vk_venc_gop_init(rn_vk_venc_gop_t *gop, uint32_t gop_length, uint32_t max_dpb_slots);
void rn_vk_venc_gop_init_ex(rn_vk_venc_gop_t *gop, uint32_t gop_length,
                            uint32_t max_dpb_slots, uint32_t max_b_frames);
rn_vk_venc_frame_plan_t rn_vk_venc_gop_next(rn_vk_venc_gop_t *gop, bool force_keyframe);
uint32_t rn_vk_venc_gop_plan_minigop(rn_vk_venc_gop_t *gop, uint32_t b_count, bool force_keyframe,
                                     rn_vk_venc_frame_plan_t *plans_out, uint32_t plans_cap);
rn_vk_venc_rc_mode_t rn_vk_venc_select_rc(rn_vk_venc_rc_mode_t requested, uint32_t hw_rc_mask);
uint32_t rn_vk_venc_qp_to_av1_qindex(int32_t qp, uint32_t min_q, uint32_t max_q);

// Convert an Annex-B encoded bitstream (00 00 00 01 / 00 00 01 start codes) into
// 4-byte length-prefixed AVCC/HVCC NALUs (matching CMSampleBuffer expectations).
// Returns bytes written or negative errno.
int rn_vk_venc_annexb_to_length_prefixed(const uint8_t *src, size_t src_size,
                                         uint8_t *dst, size_t dst_cap,
                                         uint32_t *nalu_count_out);

// Convert an Annex-B encoded bitstream into 4-byte length-prefixed AVCC/HVCC NALUs
// while stripping out-of-band parameter sets (H.264 SPS/PPS, HEVC VPS/SPS/PPS) that
// already live in CMVideoFormatDescription (matching Apple VideoToolbox CMSampleBuffer).
// Returns bytes written or negative errno.
int rn_vk_venc_annexb_to_length_prefixed_vcl(const uint8_t *src, size_t src_size,
                                             rn_vk_venc_codec_t codec,
                                             uint8_t *dst, size_t dst_cap,
                                             uint32_t *nalu_count_out);

// Extract raw parameter-set NALU pointers/lengths (H.264 SPS/PPS, HEVC VPS/SPS/PPS)
// from an Annex-B header buffer. Returns count written or negative errno.
int rn_vk_venc_extract_param_sets(rn_vk_venc_codec_t codec,
                                  const uint8_t *annexb, size_t annexb_size,
                                  const uint8_t **ptrs_out, size_t *lens_out,
                                  size_t max_sets);

// Build minimal ISO/IEC 14496-15 avcC/hvcC or ISO/IEC 14496-12 av1C extradata
// boxes from hardware-encoded parameter-set headers.
int rn_vk_venc_build_avcc_from_annexb(const uint8_t *annexb, size_t annexb_size,
                                      uint8_t *avcc_out, size_t avcc_cap);
int rn_vk_venc_build_hvcc_from_annexb(const uint8_t *annexb, size_t annexb_size,
                                      uint8_t *hvcc_out, size_t hvcc_cap);
int rn_vk_venc_build_av1c(const uint8_t *seq_obu, size_t seq_obu_size,
                          uint32_t bit_depth, uint8_t seq_level_idx,
                          uint8_t *av1c_out, size_t av1c_cap);

// Runtime Vulkan Video encode context & session lifecycle (shares VkDevice with RedNaviMTL).
rn_vk_venc_ctx_t *rn_vk_venc_open_shared(const rn_vk_video_shared_device_t *shared,
                                         rn_vk_venc_caps_t *caps_out);
void rn_vk_venc_close(rn_vk_venc_ctx_t *ctx);
const rn_vk_venc_caps_t *rn_vk_venc_caps(const rn_vk_venc_ctx_t *ctx);

int rn_vk_venc_session_create(rn_vk_venc_ctx_t *ctx, const rn_vk_venc_config_t *cfg,
                              rn_vk_venc_session_t **out_session);
void rn_vk_venc_session_destroy(rn_vk_venc_session_t *session);

// Dynamically update rate control, frame rate, and/or GOP length on an active session.
// Zero values leave the corresponding parameter unchanged.
int rn_vk_venc_update_rate_control(rn_vk_venc_session_t *session,
                                   uint64_t target_bitrate_bps,
                                   uint64_t max_bitrate_bps,
                                   uint32_t fps_num,
                                   uint32_t fps_den,
                                   uint32_t gop_length);

// Fetch hardware-encoded parameter-set headers (Annex-B SPS/PPS, VPS/SPS/PPS, or AV1 Sequence Header OBU).
int rn_vk_venc_get_headers(rn_vk_venc_session_t *session, uint8_t *dst, size_t dst_cap, size_t *out_size);
uint8_t rn_vk_venc_session_av1_level(const rn_vk_venc_session_t *session);

// Wait until the graphics work that was submitted before this call is done, that of other processes too: the kext runs it in the order it comes. A picture from another process (a captured
// screen) may still be on its way into its surface when we are handed it, and no lock of the surface waits for the card. 0 when it is done, or when there is no such queue.
int rn_vk_venc_wait_writers(rn_vk_venc_session_t *session);

// Encode a single NV12/P010 frame into Annex-B bitstream output.
// When B-frame reordering is active (max_b_frames > 0), returns 0 with
// out_frame->bitstream_size == 0 while buffering; drain ready frames via
// rn_vk_venc_flush_next().
int rn_vk_venc_encode_frame(rn_vk_venc_session_t *session,
                            const rn_vk_venc_frame_in_t *in_frame,
                            rn_vk_venc_frame_out_t *out_frame);

// Encode a single packed BGRA8/ARGB8 frame using GPU compute CSC (with zero-copy
// VK_EXT_external_memory_host import when page-aligned, or staging fallback, or CPU fallback).
int rn_vk_venc_encode_frame_rgb(rn_vk_venc_session_t *session,
                                const rn_vk_venc_rgb_frame_in_t *in_frame,
                                rn_vk_venc_frame_out_t *out_frame);

// Pipelined multi-slot async submission (for max_b_frames == 0 streams):
// submits in_frame to the next ring slot without blocking on VCN4 completion,
// reaping the oldest in-flight slot into out_ready_frame when the ring is full.
// Returns 1 if out_ready_frame was populated, 0 if submitted with no frame reaped yet,
// or negative errno.
int rn_vk_venc_submit_frame_async(rn_vk_venc_session_t *session,
                                  const rn_vk_venc_frame_in_t *in_frame,
                                  rn_vk_venc_frame_out_t *out_ready_frame);

// Drain the next ready encoded frame from the B-frame reorder queue or async ring.
// Set flush_reorder = true at EOS to promote buffered B-frames into a final mini-GOP.
// Returns 1 if out_frame was populated, 0 when completely drained, or negative errno.
int rn_vk_venc_flush_next(rn_vk_venc_session_t *session,
                          bool flush_reorder,
                          rn_vk_venc_frame_out_t *out_frame);

// Returns true if the session initialized the GPU compute CSC pipeline.
bool rn_vk_venc_session_uses_gpu_csc(const rn_vk_venc_session_t *session);

#ifdef __cplusplus
}
#endif

#endif
