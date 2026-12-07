// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Written by darrenintr for RedNavi_navi33; ported to the RX 7800 XT tree on 2026-12-07.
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
} rn_vk_venc_frame_type_t;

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

// Encoded bitstream output buffer (caller-supplied).
typedef struct {
    uint8_t *bitstream;
    size_t   bitstream_cap;
    size_t   bitstream_size;
    bool     is_keyframe;
    int64_t  pts;
    int64_t  dts;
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
} rn_vk_venc_gop_t;

typedef struct {
    rn_vk_venc_frame_type_t frame_type;
    bool     is_keyframe;
    uint32_t idr_pic_id;
    uint32_t frame_num;
    int32_t  poc;
    int32_t  setup_slot;
    int32_t  ref_slot;       // -1 for IDR
    int32_t  ref_poc;
    uint32_t ref_frame_num;
} rn_vk_venc_frame_plan_t;

typedef struct rn_vk_venc_ctx rn_vk_venc_ctx_t;
typedef struct rn_vk_venc_session rn_vk_venc_session_t;

// Pure host-testable contract helpers.
int rn_vk_venc_validate_config(const rn_vk_venc_config_t *cfg, rn_vk_venc_config_t *normalized_out);
void rn_vk_venc_gop_init(rn_vk_venc_gop_t *gop, uint32_t gop_length, uint32_t max_dpb_slots);
rn_vk_venc_frame_plan_t rn_vk_venc_gop_next(rn_vk_venc_gop_t *gop, bool force_keyframe);
rn_vk_venc_rc_mode_t rn_vk_venc_select_rc(rn_vk_venc_rc_mode_t requested, uint32_t hw_rc_mask);
uint32_t rn_vk_venc_qp_to_av1_qindex(int32_t qp, uint32_t min_q, uint32_t max_q);

// Convert an Annex-B encoded bitstream (00 00 00 01 / 00 00 01 start codes) into
// 4-byte length-prefixed AVCC/HVCC NALUs (matching CMSampleBuffer expectations).
// Returns bytes written or negative errno.
int rn_vk_venc_annexb_to_length_prefixed(const uint8_t *src, size_t src_size,
                                         uint8_t *dst, size_t dst_cap,
                                         uint32_t *nalu_count_out);

// Build minimal ISO/IEC 14496-15 avcC or hvcC extradata boxes from an Annex-B
// parameter-set buffer (e.g. returned by vkGetEncodedVideoSessionParametersKHR).
int rn_vk_venc_build_avcc_from_annexb(const uint8_t *annexb, size_t annexb_size,
                                      uint8_t *avcc_out, size_t avcc_cap);
int rn_vk_venc_build_hvcc_from_annexb(const uint8_t *annexb, size_t annexb_size,
                                      uint8_t *hvcc_out, size_t hvcc_cap);

// Runtime Vulkan Video encode context & session lifecycle (shares VkDevice with RedNaviMTL).
rn_vk_venc_ctx_t *rn_vk_venc_open_shared(const rn_vk_video_shared_device_t *shared,
                                         rn_vk_venc_caps_t *caps_out);
void rn_vk_venc_close(rn_vk_venc_ctx_t *ctx);
const rn_vk_venc_caps_t *rn_vk_venc_caps(const rn_vk_venc_ctx_t *ctx);

int rn_vk_venc_session_create(rn_vk_venc_ctx_t *ctx, const rn_vk_venc_config_t *cfg,
                              rn_vk_venc_session_t **out_session);
void rn_vk_venc_session_destroy(rn_vk_venc_session_t *session);

// Fetch hardware-encoded parameter-set headers (Annex-B SPS/PPS or VPS/SPS/PPS).
int rn_vk_venc_get_headers(rn_vk_venc_session_t *session, uint8_t *dst, size_t dst_cap, size_t *out_size);

// Encode a single NV12/P010 frame into Annex-B bitstream output.
int rn_vk_venc_encode_frame(rn_vk_venc_session_t *session,
                            const rn_vk_venc_frame_in_t *in_frame,
                            rn_vk_venc_frame_out_t *out_frame);

#ifdef __cplusplus
}
#endif

#endif
