// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host tests for RedNaviVideo Vulkan Video hardware encode contract:
// config validation, GOP/DPB planning, rate-control selection, Annex-B -> AVCC/HVCC
// conversion, and graceful rejection when no Vulkan Video encode queue is present.
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>

#include "rn_vk_video_encode.h"

static void testConfigValidation(void) {
    rn_vk_venc_config_t in, out;
    memset(&in, 0, sizeof(in));
    in.codec = RN_VENC_H264;
    in.width = 1920;
    in.height = 1080;
    assert(rn_vk_venc_validate_config(&in, &out) == 0);
    assert(out.bit_depth == 8u);
    assert(out.fps_num == 60u && out.fps_den == 1u);
    assert(out.gop_length == 60u);
    assert(out.target_bitrate_bps == 8000000ull);
    assert(out.max_bitrate_bps >= out.target_bitrate_bps);

    // H.264 10-bit rejected (VCN 4.0 H.264 encode is 8-bit).
    in.bit_depth = 10u;
    assert(rn_vk_venc_validate_config(&in, &out) == -EINVAL);

    // HEVC 10-bit 8K accepted; exceeding 8192x4352 rejected.
    in.codec = RN_VENC_HEVC;
    in.width = 7680;
    in.height = 4320;
    in.bit_depth = 10u;
    assert(rn_vk_venc_validate_config(&in, &out) == 0);
    in.width = 8200;
    assert(rn_vk_venc_validate_config(&in, &out) == -EINVAL);

    // Odd dimensions rejected.
    in.width = 1921;
    in.height = 1080;
    assert(rn_vk_venc_validate_config(&in, &out) == -EINVAL);

    // B-frame / frame reordering normalization.
    memset(&in, 0, sizeof(in));
    in.codec = RN_VENC_H264;
    in.width = 1920; in.height = 1080;
    in.allow_frame_reordering = true;
    in.max_b_frames = 5u; // clamped to 2
    assert(rn_vk_venc_validate_config(&in, &out) == 0);
    assert(out.allow_frame_reordering && out.max_b_frames == 2u);
    in.low_latency = true; // forces B-frames off
    assert(rn_vk_venc_validate_config(&in, &out) == 0);
    assert(!out.allow_frame_reordering && out.max_b_frames == 0u);
}

static void testGopAndRateControl(void) {
    rn_vk_venc_gop_t gop;
    rn_vk_venc_gop_init(&gop, 3u, 2u);

    // Frame 0: IDR -> slot 0, no ref.
    rn_vk_venc_frame_plan_t f0 = rn_vk_venc_gop_next(&gop, false);
    assert(f0.frame_type == RN_VENC_FRAME_IDR && f0.is_keyframe);
    assert(f0.setup_slot == 0 && f0.ref_slot == -1 && f0.poc == 0 && f0.frame_num == 0);

    // Frame 1: P -> ref slot 0, setup slot 1.
    rn_vk_venc_frame_plan_t f1 = rn_vk_venc_gop_next(&gop, false);
    assert(f1.frame_type == RN_VENC_FRAME_P && !f1.is_keyframe);
    assert(f1.ref_slot == 0 && f1.setup_slot == 1 && f1.poc == 2 && f1.frame_num == 1);

    // Frame 2: P -> ref slot 1, setup slot 0.
    rn_vk_venc_frame_plan_t f2 = rn_vk_venc_gop_next(&gop, false);
    assert(f2.frame_type == RN_VENC_FRAME_P && f2.ref_slot == 1 && f2.setup_slot == 0 && f2.poc == 4);

    // Frame 3: periodic IDR (gop_length == 3).
    rn_vk_venc_frame_plan_t f3 = rn_vk_venc_gop_next(&gop, false);
    assert(f3.frame_type == RN_VENC_FRAME_IDR && f3.is_keyframe && f3.idr_pic_id == 1u && f3.ref_slot == -1);

    // Frame 4: forced IDR resets POC and increments idr_pic_id.
    rn_vk_venc_frame_plan_t f4 = rn_vk_venc_gop_next(&gop, true);
    assert(f4.frame_type == RN_VENC_FRAME_IDR && f4.idr_pic_id == 2u && f4.poc == 0);

    // Rate-control fallback policy.
    assert(rn_vk_venc_select_rc(RN_VENC_RC_CBR, 0x02u /* CBR */) == RN_VENC_RC_CBR);
    assert(rn_vk_venc_select_rc(RN_VENC_RC_CBR, 0x04u /* VBR only */) == RN_VENC_RC_VBR);
    assert(rn_vk_venc_select_rc(RN_VENC_RC_VBR, 0x01u /* DISABLED only */) == RN_VENC_RC_DISABLED);
}

static void testBitstreamConversion(void) {
    // Annex-B H.264 SPS (0x67) + PPS (0x68) + IDR slice (0x65).
    const uint8_t h264_annexb[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28, 0xac,
        0x00, 0x00, 0x01,       0x68, 0xee, 0x3c, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21,
    };
    uint8_t avcc_stream[128] = {0};
    uint32_t nalus = 0;
    int len = rn_vk_venc_annexb_to_length_prefixed(h264_annexb, sizeof(h264_annexb),
                                                   avcc_stream, sizeof(avcc_stream), &nalus);
    assert(len == (4 + 5) + (4 + 4) + (4 + 4));
    assert(nalus == 3u);
    assert(avcc_stream[3] == 5u && avcc_stream[4] == 0x67u);
    assert(avcc_stream[12] == 4u && avcc_stream[13] == 0x68u);

    // VCL-only conversion strips SPS/PPS so CMSampleBuffer payload matches Apple VideoToolbox.
    uint8_t avcc_vcl[128] = {0};
    uint32_t vcl_nalus = 0;
    int vcl_len = rn_vk_venc_annexb_to_length_prefixed_vcl(h264_annexb, sizeof(h264_annexb),
                                                           RN_VENC_H264, avcc_vcl, sizeof(avcc_vcl), &vcl_nalus);
    assert(vcl_len == 4 + 4 && vcl_nalus == 1u);
    assert(avcc_vcl[3] == 4u && avcc_vcl[4] == 0x65u);

    const uint8_t *h264_ps[4] = {0};
    size_t h264_ps_lens[4] = {0};
    assert(rn_vk_venc_extract_param_sets(RN_VENC_H264, h264_annexb, sizeof(h264_annexb),
                                         h264_ps, h264_ps_lens, 4u) == 2);
    assert(h264_ps_lens[0] == 5u && h264_ps[0][0] == 0x67u);
    assert(h264_ps_lens[1] == 4u && h264_ps[1][0] == 0x68u);

    uint8_t avcc_box[64] = {0};
    int box_len = rn_vk_venc_build_avcc_from_annexb(h264_annexb, sizeof(h264_annexb),
                                                    avcc_box, sizeof(avcc_box));
    assert(box_len == 7 + (2 + 5) + (2 + 4));
    assert(avcc_box[0] == 0x01u && avcc_box[1] == 0x64u && avcc_box[4] == 0xffu);

    // Annex-B HEVC VPS (32 -> 0x40) + SPS (33 -> 0x42) + PPS (34 -> 0x44) + IDR_W_RADL (19 -> 0x26).
    const uint8_t hevc_annexb[] = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01,
        0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01,
        0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc0, 0xf2,
        0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xaf, 0x01,
    };
    uint8_t hvcc_vcl[128] = {0};
    uint32_t hevc_vcl_nalus = 0;
    int hevc_vcl_len = rn_vk_venc_annexb_to_length_prefixed_vcl(hevc_annexb, sizeof(hevc_annexb),
                                                                RN_VENC_HEVC, hvcc_vcl, sizeof(hvcc_vcl), &hevc_vcl_nalus);
    assert(hevc_vcl_len == 4 + 4 && hevc_vcl_nalus == 1u);
    assert(hvcc_vcl[3] == 4u && ((hvcc_vcl[4] >> 1) & 0x3fu) == 19u);

    const uint8_t *hevc_ps[6] = {0};
    size_t hevc_ps_lens[6] = {0};
    assert(rn_vk_venc_extract_param_sets(RN_VENC_HEVC, hevc_annexb, sizeof(hevc_annexb),
                                         hevc_ps, hevc_ps_lens, 6u) == 3);
    assert(((hevc_ps[0][0] >> 1) & 0x3fu) == 32u);
    assert(((hevc_ps[1][0] >> 1) & 0x3fu) == 33u);
    assert(((hevc_ps[2][0] >> 1) & 0x3fu) == 34u);

    uint8_t hvcc_box[128] = {0};
    int hlen = rn_vk_venc_build_hvcc_from_annexb(hevc_annexb, sizeof(hevc_annexb),
                                                 hvcc_box, sizeof(hvcc_box));
    assert(hlen == 23 + 3 * (3 + 2 + 4));
    assert(hvcc_box[0] == 1u && hvcc_box[13] == 0xf0u && hvcc_box[15] == 0xfcu);
    assert(hvcc_box[16] == 0xfdu && hvcc_box[17] == 0xf8u && hvcc_box[18] == 0xf8u);
    assert(hvcc_box[21] == 0xffu && hvcc_box[22] == 3u);
}

static void testInvalidSharedDevice(void) {
    rn_vk_venc_caps_t caps;
    assert(rn_vk_venc_open_shared(NULL, &caps) == NULL);
    assert(!caps.has_encode_queue);
    assert(caps.status_reason[0] != '\0');
}

// -----------------------------------------------------------------------------
// Mock Vulkan Video AV1 encode driver to exercise full AV1 session & frame path
// -----------------------------------------------------------------------------
static struct {
    bool saw_av1_profile;
    bool saw_av1_session_ci;
    bool saw_av1_params_ci;
    bool saw_av1_rc_info;
    uint32_t encoded_frames;
    StdVideoAV1FrameType last_frame_type;
    VkVideoEncodeAV1PredictionModeKHR last_pred_mode;
    int32_t last_ref0_slot;
    uint8_t last_order_hint;
    uint8_t last_refresh_flags;
    uint32_t last_q_index;
    bool saw_setup_dpb_info;
    bool saw_ref_dpb_info;
    bool separate_queues;
    bool saw_concurrent_src;
    uint32_t tx_submits;
    uint32_t enc_submits;
    uint32_t copy_cmds;
    VkCommandBuffer last_copy_cb;
    VkCommandBuffer last_enc_cb;
    uint32_t begin_rc_frames;
    uint32_t rc_control_calls;
    uint64_t last_rc_avg_bps;
    uint64_t last_rc_max_bps;
    uint32_t last_rc_fps_num;
    uint32_t last_rc_gop;
    VkVideoCodecOperationFlagsKHR mock_codec_ops;
    VkVideoCodecOperationFlagBitsKHR active_codec_op;
    bool saw_h265_params;
    uint8_t h265_ctb_diff;
    uint8_t h265_tb_diff;
    uint8_t h265_max_merge_cand;
    uint8_t h265_pic_output_flag;
    bool h265_had_rps;
    uint16_t h265_rps_delta_minus1;
    bool saw_h264_params;
    uint32_t h264_last_frame_num;
    uint32_t h264_last_ref_frame_num;
    int32_t h264_last_poc;
    uint8_t h264_last_idr_flag;
    StdVideoH264PictureType h264_last_pic_type;
    uint8_t h264_last_is_ref;
    uint8_t h264_last_l1_slot;
    StdVideoH265PictureType h265_last_pic_type;
    uint8_t h265_rps_num_neg;
    uint8_t h265_rps_num_pos;
    uint16_t h265_rps_pos_delta_minus1;
    int32_t av1_last_golden_slot;
    int32_t av1_last_bwdref_slot;
    bool enable_csc_and_sem;
    bool enable_host_import;
    uint32_t sem_creates;
    uint32_t sem_wait_submits;
    uint32_t csc_dispatches;
    uint32_t host_import_allocs;
    uint32_t last_csc_pc[6];
    uint8_t *bs_slots[2];
    uint32_t bs_slot_count;
    uint8_t *bs_backing;
    uint8_t *upload_backing;
} g_mock_av1;

static const uint8_t kMockAv1SeqObu[] = { 0x0au, 0x05u, 0x00u, 0x00u, 0x00u, 0x24u, 0xc6u };
static const uint8_t kMockAv1KeyObu[] = { 0x32u, 0x04u, 0x10u, 0x01u, 0x02u, 0x03u };
static const uint8_t kMockAv1InterObu[] = { 0x32u, 0x03u, 0x20u, 0x04u, 0x05u };
static const uint8_t kMockHevcHdr[] = {
    0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01,
    0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01,
    0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc0, 0xf2,
};
static const uint8_t kMockHevcSlice[] = { 0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xaf, 0x01 };
static const uint8_t kMockH264Hdr[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x4d, 0x00, 0x33,
    0x00, 0x00, 0x00, 0x01, 0x68, 0xee, 0x3c, 0x80,
};
static const uint8_t kMockH264Slice[] = { 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21 };

static void VKAPI_CALL mockGetQueueProps2(VkPhysicalDevice pd, uint32_t *count, VkQueueFamilyProperties2 *props) {
    (void)pd;
    const VkVideoCodecOperationFlagsKHR ops = g_mock_av1.mock_codec_ops
        ? g_mock_av1.mock_codec_ops : VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    if (g_mock_av1.separate_queues) {
        if (!props) { *count = 2u; return; }
        assert(*count >= 2u);
        props[0].queueFamilyProperties.queueFlags = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        props[0].queueFamilyProperties.queueCount = 1u;
        props[1].queueFamilyProperties.queueFlags = VK_QUEUE_VIDEO_ENCODE_BIT_KHR;
        props[1].queueFamilyProperties.queueCount = 1u;
        VkQueueFamilyVideoPropertiesKHR *vp = (VkQueueFamilyVideoPropertiesKHR *)props[1].pNext;
        if (vp && vp->sType == VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR)
            vp->videoCodecOperations = ops;
        return;
    }
    if (!props) { *count = 1u; return; }
    assert(*count >= 1u);
    props[0].queueFamilyProperties.queueFlags = VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT;
    props[0].queueFamilyProperties.queueCount = 1u;
    VkQueueFamilyVideoPropertiesKHR *vp = (VkQueueFamilyVideoPropertiesKHR *)props[0].pNext;
    if (vp && vp->sType == VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR) {
        vp->videoCodecOperations = ops;
    }
}

static void VKAPI_CALL mockGetMemProps(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *mp) {
    (void)pd;
    memset(mp, 0, sizeof(*mp));
    mp->memoryTypeCount = 2u;
    mp->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    mp->memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    mp->memoryHeapCount = 1u;
    mp->memoryHeaps[0].size = 256ull * 1024ull * 1024ull;
}

static VkResult VKAPI_CALL mockGetVideoCaps(VkPhysicalDevice pd, const VkVideoProfileInfoKHR *prof,
                                            VkVideoCapabilitiesKHR *caps) {
    (void)pd;
    const VkVideoCodecOperationFlagsKHR ops = g_mock_av1.mock_codec_ops
        ? g_mock_av1.mock_codec_ops : VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    if (!(ops & prof->videoCodecOperation))
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    caps->maxCodedExtent.width = (prof->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) ? 4096u : 8192u;
    caps->maxCodedExtent.height = (prof->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) ? 4096u : 4352u;
    caps->maxDpbSlots = 17u;
    caps->pictureAccessGranularity.width = (prof->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) ? 16u : 64u;
    caps->pictureAccessGranularity.height = 16u;
    VkVideoEncodeCapabilitiesKHR *ec = (VkVideoEncodeCapabilitiesKHR *)caps->pNext;
    if (ec && ec->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR) {
        ec->rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR |
                               VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR |
                               VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
        ec->maxBitrate = 100000000u;
        if (prof->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
            VkVideoEncodeAV1CapabilitiesKHR *ac = (VkVideoEncodeAV1CapabilitiesKHR *)ec->pNext;
            if (ac && ac->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR) {
                ac->maxLevel = STD_VIDEO_AV1_LEVEL_5_1;
                ac->superblockSizes = VK_VIDEO_ENCODE_AV1_SUPERBLOCK_SIZE_64_BIT_KHR;
                ac->minQIndex = 12u;
                ac->maxQIndex = 240u;
            }
        } else if (prof->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
            VkVideoEncodeH265CapabilitiesKHR *hc = (VkVideoEncodeH265CapabilitiesKHR *)ec->pNext;
            if (hc && hc->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR) {
                hc->maxLevelIdc = STD_VIDEO_H265_LEVEL_IDC_5_1;
                hc->ctbSizes = VK_VIDEO_ENCODE_H265_CTB_SIZE_64_BIT_KHR;
                hc->transformBlockSizes = VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_4_BIT_KHR |
                                          VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_8_BIT_KHR |
                                          VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_16_BIT_KHR |
                                          VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_32_BIT_KHR;
            }
        } else if (prof->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
            VkVideoEncodeH264CapabilitiesKHR *hc = (VkVideoEncodeH264CapabilitiesKHR *)ec->pNext;
            if (hc && hc->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR) {
                hc->maxLevelIdc = STD_VIDEO_H264_LEVEL_IDC_5_1;
            }
        }
    }
    return VK_SUCCESS;
}

static void VKAPI_CALL mockGetDeviceQueue(VkDevice dev, uint32_t qf, uint32_t qi, VkQueue *q) {
    (void)dev; (void)qi;
    *q = (VkQueue)(uintptr_t)(0x1001u + qf);
}

static VkResult VKAPI_CALL mockCreateSession(VkDevice dev, const VkVideoSessionCreateInfoKHR *ci,
                                             const VkAllocationCallbacks *ac, VkVideoSessionKHR *out) {
    (void)dev; (void)ac;
    assert(ci->pVideoProfile != NULL);
    g_mock_av1.active_codec_op = ci->pVideoProfile->videoCodecOperation;
    if (ci->pVideoProfile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
        const VkVideoEncodeAV1ProfileInfoKHR *ap = (const VkVideoEncodeAV1ProfileInfoKHR *)ci->pVideoProfile->pNext;
        assert(ap && ap->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR);
        assert(ap->stdProfile == STD_VIDEO_AV1_PROFILE_MAIN);
        g_mock_av1.saw_av1_profile = true;
        const VkVideoEncodeAV1SessionCreateInfoKHR *asci = (const VkVideoEncodeAV1SessionCreateInfoKHR *)ci->pNext;
        assert(asci && asci->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_CREATE_INFO_KHR);
        assert(asci->useMaxLevel == VK_TRUE && asci->maxLevel == STD_VIDEO_AV1_LEVEL_5_1);
        g_mock_av1.saw_av1_session_ci = true;
    }
    *out = (VkVideoSessionKHR)(uintptr_t)0x2001u;
    return VK_SUCCESS;
}

static void VKAPI_CALL mockDestroySession(VkDevice d, VkVideoSessionKHR s, const VkAllocationCallbacks *a) {
    (void)d; (void)s; (void)a;
    g_mock_av1.bs_slots[0] = NULL;
    g_mock_av1.bs_slots[1] = NULL;
    g_mock_av1.bs_slot_count = 0u;
}

static VkResult VKAPI_CALL mockGetSessionMemReqs(VkDevice d, VkVideoSessionKHR s, uint32_t *cnt,
                                                 VkVideoSessionMemoryRequirementsKHR *reqs) {
    (void)d; (void)s; (void)reqs;
    *cnt = 0u;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mockBindSessionMem(VkDevice d, VkVideoSessionKHR s, uint32_t cnt,
                                              const VkBindVideoSessionMemoryInfoKHR *binds) {
    (void)d; (void)s; (void)cnt; (void)binds;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mockCreateParams(VkDevice d, const VkVideoSessionParametersCreateInfoKHR *ci,
                                            const VkAllocationCallbacks *a, VkVideoSessionParametersKHR *out) {
    (void)d; (void)a;
    if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
        const VkVideoEncodeAV1SessionParametersCreateInfoKHR *apci =
            (const VkVideoEncodeAV1SessionParametersCreateInfoKHR *)ci->pNext;
        assert(apci && apci->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR);
        assert(apci->pStdSequenceHeader != NULL);
        assert(apci->pStdSequenceHeader->seq_profile == STD_VIDEO_AV1_PROFILE_MAIN);
        assert(apci->pStdSequenceHeader->max_frame_width_minus_1 == 255u);
        assert(apci->pStdSequenceHeader->max_frame_height_minus_1 == 127u);
        assert(apci->pStdSequenceHeader->pColorConfig != NULL && apci->pStdSequenceHeader->pColorConfig->BitDepth == 10u);
        assert(apci->stdOperatingPointCount == 1u && apci->pStdOperatingPoints != NULL);
        g_mock_av1.saw_av1_params_ci = true;
    } else if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
        const VkVideoEncodeH265SessionParametersCreateInfoKHR *hpci =
            (const VkVideoEncodeH265SessionParametersCreateInfoKHR *)ci->pNext;
        assert(hpci && hpci->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR);
        assert(hpci->pParametersAddInfo && hpci->pParametersAddInfo->stdSPSCount == 1u &&
               hpci->pParametersAddInfo->stdPPSCount == 1u && hpci->pParametersAddInfo->stdVPSCount == 1u);
        const StdVideoH265SequenceParameterSet *sps = hpci->pParametersAddInfo->pStdSPSs;
        const StdVideoH265PictureParameterSet *pps = hpci->pParametersAddInfo->pStdPPSs;
        assert(sps->pProfileTierLevel && sps->pProfileTierLevel->flags.general_progressive_source_flag == 1u);
        assert(sps->pDecPicBufMgr != NULL);
        assert(sps->max_transform_hierarchy_depth_inter == 4u && sps->max_transform_hierarchy_depth_intra == 4u);
        assert(pps->flags.cu_qp_delta_enabled_flag == 1u && pps->flags.deblocking_filter_control_present_flag == 1u);
        g_mock_av1.h265_ctb_diff = sps->log2_diff_max_min_luma_coding_block_size;
        g_mock_av1.h265_tb_diff = sps->log2_diff_max_min_luma_transform_block_size;
        g_mock_av1.saw_h265_params = true;
    } else if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
        const VkVideoEncodeH264SessionParametersCreateInfoKHR *hpci =
            (const VkVideoEncodeH264SessionParametersCreateInfoKHR *)ci->pNext;
        assert(hpci && hpci->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR);
        assert(hpci->pParametersAddInfo && hpci->pParametersAddInfo->stdSPSCount == 1u);
        const StdVideoH264SequenceParameterSet *sps = hpci->pParametersAddInfo->pStdSPSs;
        assert(sps->log2_max_frame_num_minus4 == 4u && sps->log2_max_pic_order_cnt_lsb_minus4 == 4u);
        assert(sps->flags.vui_parameters_present_flag == 1u && sps->pSequenceParameterSetVui != NULL);
        g_mock_av1.saw_h264_params = true;
    }
    *out = (VkVideoSessionParametersKHR)(uintptr_t)0x3001u;
    return VK_SUCCESS;
}

static void VKAPI_CALL mockDestroyParams(VkDevice d, VkVideoSessionParametersKHR p, const VkAllocationCallbacks *a) {
    (void)d; (void)p; (void)a;
}

static VkResult VKAPI_CALL mockGetEncodedParams(VkDevice d, const VkVideoEncodeSessionParametersGetInfoKHR *gi,
                                                VkVideoEncodeSessionParametersFeedbackInfoKHR *fb,
                                                size_t *sz, void *data) {
    (void)d; (void)fb;
    assert(gi && gi->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR);
    const uint8_t *src = kMockAv1SeqObu;
    size_t slen = sizeof(kMockAv1SeqObu);
    if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
        src = kMockHevcHdr; slen = sizeof(kMockHevcHdr);
    } else if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
        src = kMockH264Hdr; slen = sizeof(kMockH264Hdr);
    }
    assert(*sz >= slen);
    memcpy(data, src, slen);
    *sz = slen;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mockCreateCmdPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *o) {
    (void)d; (void)a; *o = (VkCommandPool)(uintptr_t)(0x4001u + ci->queueFamilyIndex); return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyCmdPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VkResult VKAPI_CALL mockAllocCmdBufs(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *o) {
    (void)d; *o = (VkCommandBuffer)(uintptr_t)(0x4100u + ((uintptr_t)ai->commandPool & 0xffu)); return VK_SUCCESS;
}
static VkResult VKAPI_CALL mockResetCmdBuf(VkCommandBuffer cb, VkCommandBufferResetFlags f) { (void)cb; (void)f; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockBeginCmdBuf(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) { (void)cb; (void)bi; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockEndCmdBuf(VkCommandBuffer cb) { (void)cb; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) {
    (void)n; (void)f;
    if (s && s->waitSemaphoreCount > 0u) g_mock_av1.sem_wait_submits++;
    if (g_mock_av1.separate_queues) {
        if ((uintptr_t)q == 0x1001u) g_mock_av1.tx_submits++;
        else if ((uintptr_t)q == 0x1002u) g_mock_av1.enc_submits++;
    } else {
        g_mock_av1.enc_submits++;
    }
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL mockCreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo *ci, const VkAllocationCallbacks *a, VkSemaphore *o) {
    (void)d; (void)ci; (void)a; g_mock_av1.sem_creates++; *o = (VkSemaphore)(uintptr_t)(0x5500u + g_mock_av1.sem_creates); return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroySemaphore(VkDevice d, VkSemaphore s, const VkAllocationCallbacks *a) { (void)d; (void)s; (void)a; }
static VkResult VKAPI_CALL mockCreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *o) {
    (void)d; (void)a; assert(ci->codeSize >= 20u && ci->pCode[0] == 0x07230203u); *o = (VkShaderModule)(uintptr_t)0xa001u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) { (void)d; (void)m; (void)a; }
static VkResult VKAPI_CALL mockCreateDsl(VkDevice d, const VkDescriptorSetLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorSetLayout *o) {
    (void)d; (void)ci; (void)a; *o = (VkDescriptorSetLayout)(uintptr_t)0xa002u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyDsl(VkDevice d, VkDescriptorSetLayout l, const VkAllocationCallbacks *a) { (void)d; (void)l; (void)a; }
static VkResult VKAPI_CALL mockCreatePipeLayout(VkDevice d, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineLayout *o) {
    (void)d; (void)ci; (void)a; *o = (VkPipelineLayout)(uintptr_t)0xa003u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyPipeLayout(VkDevice d, VkPipelineLayout l, const VkAllocationCallbacks *a) { (void)d; (void)l; (void)a; }
static VkResult VKAPI_CALL mockCreateComputePipes(VkDevice d, VkPipelineCache pc, uint32_t cnt, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *o) {
    (void)d; (void)pc; (void)cnt; (void)ci; (void)a; *o = (VkPipeline)(uintptr_t)0xa004u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VkResult VKAPI_CALL mockCreateDescPool(VkDevice d, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorPool *o) {
    (void)d; (void)ci; (void)a; *o = (VkDescriptorPool)(uintptr_t)0xa005u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyDescPool(VkDevice d, VkDescriptorPool p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VkResult VKAPI_CALL mockAllocDescSets(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *o) {
    (void)d; (void)ai; *o = (VkDescriptorSet)(uintptr_t)0xa006u; return VK_SUCCESS;
}
static void VKAPI_CALL mockUpdateDescSets(VkDevice d, uint32_t wc, const VkWriteDescriptorSet *w, uint32_t cc, const VkCopyDescriptorSet *c) {
    (void)d; (void)wc; (void)w; (void)cc; (void)c;
}
static void VKAPI_CALL mockCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) { (void)cb; (void)bp; (void)p; }
static void VKAPI_CALL mockCmdBindDescSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t fs, uint32_t sc, const VkDescriptorSet *ds, uint32_t doc, const uint32_t *doff) {
    (void)cb; (void)bp; (void)l; (void)fs; (void)sc; (void)ds; (void)doc; (void)doff;
}
static void VKAPI_CALL mockCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags sf, uint32_t off, uint32_t sz, const void *vals) {
    (void)cb; (void)l; (void)sf; (void)off;
    if (sz == sizeof(g_mock_av1.last_csc_pc)) memcpy(g_mock_av1.last_csc_pc, vals, sz);
}
static void VKAPI_CALL mockCmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    (void)cb; assert(x > 0u && y > 0u && z == 1u); g_mock_av1.csc_dispatches++;
}
static VkResult VKAPI_CALL mockGetMemHostPtrProps(VkDevice d, VkExternalMemoryHandleTypeFlagBits ht, const void *ptr, VkMemoryHostPointerPropertiesEXT *props) {
    (void)d; (void)ht; (void)ptr;
    props->memoryTypeBits = 0x2u;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL mockQueueWaitIdle(VkQueue q) { (void)q; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockCreateFence(VkDevice d, const VkFenceCreateInfo *ci, const VkAllocationCallbacks *a, VkFence *o) {
    (void)d; (void)ci; (void)a; *o = (VkFence)(uintptr_t)0x5001u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyFence(VkDevice d, VkFence f, const VkAllocationCallbacks *a) { (void)d; (void)f; (void)a; }
static VkResult VKAPI_CALL mockWaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t t) {
    (void)d; (void)n; (void)f; (void)all; (void)t; return VK_SUCCESS;
}
static VkResult VKAPI_CALL mockResetFences(VkDevice d, uint32_t n, const VkFence *f) { (void)d; (void)n; (void)f; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockCreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *o) {
    (void)d; (void)a;
    if (ci->usage & VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR) *o = (VkBuffer)(uintptr_t)0x6002u;
    else if (ci->pNext && ((const VkExternalMemoryBufferCreateInfo *)ci->pNext)->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO)
        *o = (VkBuffer)(uintptr_t)0x6003u;
    else *o = (VkBuffer)(uintptr_t)0x6001u;
    return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) { (void)d; (void)b; (void)a; }
static void VKAPI_CALL mockGetBufMemReqs(VkDevice d, VkBuffer b, VkMemoryRequirements *r) {
    (void)d;
    if ((uintptr_t)b == 0x6002u) r->size = 4u * 1024u * 1024u;
    else if ((uintptr_t)b == 0x6003u) r->size = 256u * 128u * 4u;
    else r->size = 256u * 128u * 4u;
    r->alignment = 256u;
    r->memoryTypeBits = 0x3u;
}
static VkResult VKAPI_CALL mockBindBufMem(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize o) { (void)d; (void)b; (void)m; (void)o; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockCreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *o) {
    (void)d; (void)a;
    if ((ci->usage & VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR) && ci->sharingMode == VK_SHARING_MODE_CONCURRENT)
        g_mock_av1.saw_concurrent_src = true;
    *o = (VkImage)(uintptr_t)0x7001u;
    return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyImage(VkDevice d, VkImage i, const VkAllocationCallbacks *a) { (void)d; (void)i; (void)a; }
static void VKAPI_CALL mockGetImgMemReqs(VkDevice d, VkImage i, VkMemoryRequirements *r) {
    (void)d; (void)i; r->size = 65536u; r->alignment = 256u; r->memoryTypeBits = 0x1u;
}
static VkResult VKAPI_CALL mockBindImgMem(VkDevice d, VkImage i, VkDeviceMemory m, VkDeviceSize o) { (void)d; (void)i; (void)m; (void)o; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockCreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *o) {
    (void)d; (void)ci; (void)a; *o = (VkImageView)(uintptr_t)0x7101u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) { (void)d; (void)v; (void)a; }
static VkResult VKAPI_CALL mockAllocMem(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *o) {
    (void)d; (void)a;
    if (ai->pNext && ((const VkImportMemoryHostPointerInfoEXT *)ai->pNext)->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) {
        g_mock_av1.host_import_allocs++;
        *o = (VkDeviceMemory)(uintptr_t)0x8002u;
        return VK_SUCCESS;
    }
    if (ai->memoryTypeIndex == 1u) {
        void *p = calloc(1, (size_t)ai->allocationSize);
        assert(p != NULL);
        *o = (VkDeviceMemory)(uintptr_t)p;
    } else {
        *o = (VkDeviceMemory)(uintptr_t)0x8001u;
    }
    return VK_SUCCESS;
}
static void VKAPI_CALL mockFreeMem(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if ((uintptr_t)m != 0x8001u && (uintptr_t)m != 0x8002u && m != VK_NULL_HANDLE) free((void *)(uintptr_t)m);
}
static VkResult VKAPI_CALL mockMapMem(VkDevice d, VkDeviceMemory m, VkDeviceSize off, VkDeviceSize sz, VkMemoryMapFlags f, void **pp) {
    (void)d; (void)off; (void)f;
    *pp = (void *)(uintptr_t)m;
    if (sz == 4u * 1024u * 1024u) {
        g_mock_av1.bs_backing = (uint8_t *)*pp;
        if (g_mock_av1.bs_slot_count < 2u) g_mock_av1.bs_slots[g_mock_av1.bs_slot_count++] = (uint8_t *)*pp;
    } else {
        g_mock_av1.upload_backing = (uint8_t *)*pp;
    }
    return VK_SUCCESS;
}
static void VKAPI_CALL mockUnmapMem(VkDevice d, VkDeviceMemory m) { (void)d; (void)m; }
static VkResult VKAPI_CALL mockCreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkQueryPool *o) {
    (void)d; (void)ci; (void)a; *o = (VkQueryPool)(uintptr_t)0x9001u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyQueryPool(VkDevice d, VkQueryPool qp, const VkAllocationCallbacks *a) { (void)d; (void)qp; (void)a; }
static VkResult VKAPI_CALL mockGetQueryResults(VkDevice d, VkQueryPool qp, uint32_t fq, uint32_t qc,
                                               size_t ds, void *data, VkDeviceSize st, VkQueryResultFlags f) {
    (void)d; (void)qp; (void)qc; (void)st; (void)f;
    assert(ds >= 12u);
    uint32_t *out = (uint32_t *)data;
    const uint8_t *payload = (g_mock_av1.last_frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY) ? kMockAv1KeyObu : kMockAv1InterObu;
    uint32_t plen = (g_mock_av1.last_frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY)
                  ? (uint32_t)sizeof(kMockAv1KeyObu) : (uint32_t)sizeof(kMockAv1InterObu);
    if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
        payload = kMockHevcSlice; plen = (uint32_t)sizeof(kMockHevcSlice);
    } else if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
        payload = kMockH264Slice; plen = (uint32_t)sizeof(kMockH264Slice);
    }
    uint8_t *dst_bs = (fq < 2u && g_mock_av1.bs_slots[fq]) ? g_mock_av1.bs_slots[fq] : g_mock_av1.bs_backing;
    memcpy(dst_bs, payload, plen);
    out[0] = 0u;
    out[1] = plen;
    out[2] = 1u;
    return VK_SUCCESS;
}
static void VKAPI_CALL mockCmdBarrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f,
                                      uint32_t mc, const VkMemoryBarrier *mb, uint32_t bc, const VkBufferMemoryBarrier *bb,
                                      uint32_t ic, const VkImageMemoryBarrier *ib) {
    (void)cb; (void)s; (void)d; (void)f; (void)mc; (void)mb; (void)bc; (void)bb; (void)ic; (void)ib;
}
static void VKAPI_CALL mockCmdCopyBufToImg(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t c, const VkBufferImageCopy *r) {
    (void)b; (void)i; (void)l; (void)c; (void)r;
    g_mock_av1.copy_cmds++;
    g_mock_av1.last_copy_cb = cb;
}
static void VKAPI_CALL mockCmdResetQueryPool(VkCommandBuffer cb, VkQueryPool qp, uint32_t fq, uint32_t qc) { (void)cb; (void)qp; (void)fq; (void)qc; }
static void VKAPI_CALL mockCmdBeginQuery(VkCommandBuffer cb, VkQueryPool qp, uint32_t q, VkQueryControlFlags f) { (void)cb; (void)qp; (void)q; (void)f; }
static void VKAPI_CALL mockCmdEndQuery(VkCommandBuffer cb, VkQueryPool qp, uint32_t q) { (void)cb; (void)qp; (void)q; }
static void VKAPI_CALL mockCmdBeginVideo(VkCommandBuffer cb, const VkVideoBeginCodingInfoKHR *bi) {
    (void)cb;
    if (bi && bi->pNext &&
        ((const VkVideoEncodeRateControlInfoKHR *)bi->pNext)->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR) {
        g_mock_av1.begin_rc_frames++;
    }
}
static void VKAPI_CALL mockCmdControlVideo(VkCommandBuffer cb, const VkVideoCodingControlInfoKHR *ci) {
    (void)cb;
    const VkVideoEncodeRateControlInfoKHR *rc = (const VkVideoEncodeRateControlInfoKHR *)ci->pNext;
    assert(rc && rc->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR);
    g_mock_av1.rc_control_calls++;
    if (rc->layerCount > 0u && rc->pLayers) {
        g_mock_av1.last_rc_avg_bps = rc->pLayers[0].averageBitrate;
        g_mock_av1.last_rc_max_bps = rc->pLayers[0].maxBitrate;
        g_mock_av1.last_rc_fps_num = rc->pLayers[0].frameRateNumerator;
    }
    if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
        const VkVideoEncodeAV1RateControlInfoKHR *arc = (const VkVideoEncodeAV1RateControlInfoKHR *)rc->pNext;
        assert(arc && arc->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_INFO_KHR);
        assert(arc->gopFrameCount == 4u && arc->keyFramePeriod == 4u && arc->temporalLayerCount == 1u);
        g_mock_av1.last_rc_gop = arc->gopFrameCount;
        g_mock_av1.saw_av1_rc_info = true;
    } else if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
        const VkVideoEncodeH265RateControlInfoKHR *hrc = (const VkVideoEncodeH265RateControlInfoKHR *)rc->pNext;
        assert(hrc && hrc->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_INFO_KHR);
        assert(hrc->subLayerCount == 1u);
        g_mock_av1.last_rc_gop = hrc->gopFrameCount;
    } else if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
        const VkVideoEncodeH264RateControlInfoKHR *hrc = (const VkVideoEncodeH264RateControlInfoKHR *)rc->pNext;
        assert(hrc && hrc->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_INFO_KHR);
        assert(hrc->temporalLayerCount == 1u);
        g_mock_av1.last_rc_gop = hrc->gopFrameCount;
    }
}
static void VKAPI_CALL mockCmdEncodeVideo(VkCommandBuffer cb, const VkVideoEncodeInfoKHR *ei) {
    g_mock_av1.last_enc_cb = cb;
    g_mock_av1.encoded_frames++;
    if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
        const VkVideoEncodeAV1PictureInfoKHR *pi = (const VkVideoEncodeAV1PictureInfoKHR *)ei->pNext;
        assert(pi && pi->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR);
        assert(pi->pStdPictureInfo != NULL);
        g_mock_av1.last_frame_type = pi->pStdPictureInfo->frame_type;
        g_mock_av1.last_pred_mode = pi->predictionMode;
        g_mock_av1.last_ref0_slot = pi->referenceNameSlotIndices[0];
        g_mock_av1.av1_last_golden_slot = pi->referenceNameSlotIndices[3];
        g_mock_av1.av1_last_bwdref_slot = pi->referenceNameSlotIndices[4];
        g_mock_av1.last_order_hint = pi->pStdPictureInfo->order_hint;
        g_mock_av1.last_refresh_flags = pi->pStdPictureInfo->refresh_frame_flags;
        g_mock_av1.last_q_index = pi->constantQIndex;
        g_mock_av1.saw_setup_dpb_info = (ei->pSetupReferenceSlot && ei->pSetupReferenceSlot->pNext &&
            ((const VkVideoEncodeAV1DpbSlotInfoKHR *)ei->pSetupReferenceSlot->pNext)->sType ==
            VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR);
        g_mock_av1.saw_ref_dpb_info = (ei->referenceSlotCount > 0u && ei->pReferenceSlots && ei->pReferenceSlots[0].pNext &&
            ((const VkVideoEncodeAV1DpbSlotInfoKHR *)ei->pReferenceSlots[0].pNext)->sType ==
            VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR);
    } else if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
        const VkVideoEncodeH265PictureInfoKHR *pi = (const VkVideoEncodeH265PictureInfoKHR *)ei->pNext;
        assert(pi && pi->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR);
        assert(pi->pStdPictureInfo && pi->naluSliceSegmentEntryCount == 1u &&
               pi->pNaluSliceSegmentEntries && pi->pNaluSliceSegmentEntries[0].pStdSliceSegmentHeader);
        g_mock_av1.h265_last_pic_type = pi->pStdPictureInfo->pic_type;
        g_mock_av1.h265_max_merge_cand = pi->pNaluSliceSegmentEntries[0].pStdSliceSegmentHeader->MaxNumMergeCand;
        g_mock_av1.h265_pic_output_flag = pi->pStdPictureInfo->flags.pic_output_flag;
        g_mock_av1.h265_had_rps = (pi->pStdPictureInfo->pShortTermRefPicSet != NULL);
        g_mock_av1.h265_rps_num_neg = g_mock_av1.h265_had_rps ? pi->pStdPictureInfo->pShortTermRefPicSet->num_negative_pics : 0u;
        g_mock_av1.h265_rps_num_pos = g_mock_av1.h265_had_rps ? pi->pStdPictureInfo->pShortTermRefPicSet->num_positive_pics : 0u;
        g_mock_av1.h265_rps_delta_minus1 = g_mock_av1.h265_had_rps
            ? pi->pStdPictureInfo->pShortTermRefPicSet->delta_poc_s0_minus1[0] : 0u;
        g_mock_av1.h265_rps_pos_delta_minus1 = (g_mock_av1.h265_had_rps && g_mock_av1.h265_rps_num_pos > 0u)
            ? pi->pStdPictureInfo->pShortTermRefPicSet->delta_poc_s1_minus1[0] : 0u;
    } else if (g_mock_av1.active_codec_op == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
        const VkVideoEncodeH264PictureInfoKHR *pi = (const VkVideoEncodeH264PictureInfoKHR *)ei->pNext;
        assert(pi && pi->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR);
        assert(pi->pStdPictureInfo != NULL);
        g_mock_av1.h264_last_frame_num = pi->pStdPictureInfo->frame_num;
        g_mock_av1.h264_last_poc = pi->pStdPictureInfo->PicOrderCnt;
        g_mock_av1.h264_last_idr_flag = pi->pStdPictureInfo->flags.IdrPicFlag;
        g_mock_av1.h264_last_pic_type = pi->pStdPictureInfo->primary_pic_type;
        g_mock_av1.h264_last_is_ref = pi->pStdPictureInfo->flags.is_reference;
        g_mock_av1.h264_last_l1_slot = pi->pStdPictureInfo->pRefLists ? pi->pStdPictureInfo->pRefLists->RefPicList1[0] : 0xFFu;
        g_mock_av1.h264_last_ref_frame_num = 0u;
        if (ei->referenceSlotCount > 0u && ei->pReferenceSlots && ei->pReferenceSlots[0].pNext) {
            const VkVideoEncodeH264DpbSlotInfoKHR *rd =
                (const VkVideoEncodeH264DpbSlotInfoKHR *)ei->pReferenceSlots[0].pNext;
            assert(rd->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR && rd->pStdReferenceInfo);
            g_mock_av1.h264_last_ref_frame_num = rd->pStdReferenceInfo->FrameNum;
        }
    }
}
static void VKAPI_CALL mockCmdEndVideo(VkCommandBuffer cb, const VkVideoEndCodingInfoKHR *ei) { (void)cb; (void)ei; }

static PFN_vkVoidFunction VKAPI_CALL mockGetDevProc(VkDevice dev, const char *name);

static PFN_vkVoidFunction VKAPI_CALL mockGetInstProc(VkInstance inst, const char *name) {
    (void)inst;
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)mockGetDevProc;
    if (strcmp(name, "vkGetPhysicalDeviceQueueFamilyProperties2") == 0) return (PFN_vkVoidFunction)mockGetQueueProps2;
    if (strcmp(name, "vkGetPhysicalDeviceMemoryProperties") == 0) return (PFN_vkVoidFunction)mockGetMemProps;
    if (strcmp(name, "vkGetPhysicalDeviceVideoCapabilitiesKHR") == 0) return (PFN_vkVoidFunction)mockGetVideoCaps;
    return NULL;
}

static PFN_vkVoidFunction VKAPI_CALL mockGetDevProc(VkDevice dev, const char *name) {
    (void)dev;
    if (strcmp(name, "vkGetDeviceQueue") == 0) return (PFN_vkVoidFunction)mockGetDeviceQueue;
    if (strcmp(name, "vkCreateVideoSessionKHR") == 0) return (PFN_vkVoidFunction)mockCreateSession;
    if (strcmp(name, "vkDestroyVideoSessionKHR") == 0) return (PFN_vkVoidFunction)mockDestroySession;
    if (strcmp(name, "vkGetVideoSessionMemoryRequirementsKHR") == 0) return (PFN_vkVoidFunction)mockGetSessionMemReqs;
    if (strcmp(name, "vkBindVideoSessionMemoryKHR") == 0) return (PFN_vkVoidFunction)mockBindSessionMem;
    if (strcmp(name, "vkCreateVideoSessionParametersKHR") == 0) return (PFN_vkVoidFunction)mockCreateParams;
    if (strcmp(name, "vkDestroyVideoSessionParametersKHR") == 0) return (PFN_vkVoidFunction)mockDestroyParams;
    if (strcmp(name, "vkGetEncodedVideoSessionParametersKHR") == 0) return (PFN_vkVoidFunction)mockGetEncodedParams;
    if (strcmp(name, "vkCreateCommandPool") == 0) return (PFN_vkVoidFunction)mockCreateCmdPool;
    if (strcmp(name, "vkDestroyCommandPool") == 0) return (PFN_vkVoidFunction)mockDestroyCmdPool;
    if (strcmp(name, "vkAllocateCommandBuffers") == 0) return (PFN_vkVoidFunction)mockAllocCmdBufs;
    if (strcmp(name, "vkResetCommandBuffer") == 0) return (PFN_vkVoidFunction)mockResetCmdBuf;
    if (strcmp(name, "vkBeginCommandBuffer") == 0) return (PFN_vkVoidFunction)mockBeginCmdBuf;
    if (strcmp(name, "vkEndCommandBuffer") == 0) return (PFN_vkVoidFunction)mockEndCmdBuf;
    if (strcmp(name, "vkQueueSubmit") == 0) return (PFN_vkVoidFunction)mockQueueSubmit;
    if (strcmp(name, "vkQueueWaitIdle") == 0) return (PFN_vkVoidFunction)mockQueueWaitIdle;
    if (strcmp(name, "vkCreateFence") == 0) return (PFN_vkVoidFunction)mockCreateFence;
    if (strcmp(name, "vkDestroyFence") == 0) return (PFN_vkVoidFunction)mockDestroyFence;
    if (strcmp(name, "vkWaitForFences") == 0) return (PFN_vkVoidFunction)mockWaitForFences;
    if (strcmp(name, "vkResetFences") == 0) return (PFN_vkVoidFunction)mockResetFences;
    if (strcmp(name, "vkCreateBuffer") == 0) return (PFN_vkVoidFunction)mockCreateBuffer;
    if (strcmp(name, "vkDestroyBuffer") == 0) return (PFN_vkVoidFunction)mockDestroyBuffer;
    if (strcmp(name, "vkGetBufferMemoryRequirements") == 0) return (PFN_vkVoidFunction)mockGetBufMemReqs;
    if (strcmp(name, "vkBindBufferMemory") == 0) return (PFN_vkVoidFunction)mockBindBufMem;
    if (strcmp(name, "vkCreateImage") == 0) return (PFN_vkVoidFunction)mockCreateImage;
    if (strcmp(name, "vkDestroyImage") == 0) return (PFN_vkVoidFunction)mockDestroyImage;
    if (strcmp(name, "vkGetImageMemoryRequirements") == 0) return (PFN_vkVoidFunction)mockGetImgMemReqs;
    if (strcmp(name, "vkBindImageMemory") == 0) return (PFN_vkVoidFunction)mockBindImgMem;
    if (strcmp(name, "vkCreateImageView") == 0) return (PFN_vkVoidFunction)mockCreateImageView;
    if (strcmp(name, "vkDestroyImageView") == 0) return (PFN_vkVoidFunction)mockDestroyImageView;
    if (strcmp(name, "vkAllocateMemory") == 0) return (PFN_vkVoidFunction)mockAllocMem;
    if (strcmp(name, "vkFreeMemory") == 0) return (PFN_vkVoidFunction)mockFreeMem;
    if (strcmp(name, "vkMapMemory") == 0) return (PFN_vkVoidFunction)mockMapMem;
    if (strcmp(name, "vkUnmapMemory") == 0) return (PFN_vkVoidFunction)mockUnmapMem;
    if (strcmp(name, "vkCreateQueryPool") == 0) return (PFN_vkVoidFunction)mockCreateQueryPool;
    if (strcmp(name, "vkDestroyQueryPool") == 0) return (PFN_vkVoidFunction)mockDestroyQueryPool;
    if (strcmp(name, "vkGetQueryPoolResults") == 0) return (PFN_vkVoidFunction)mockGetQueryResults;
    if (strcmp(name, "vkCmdPipelineBarrier") == 0) return (PFN_vkVoidFunction)mockCmdBarrier;
    if (strcmp(name, "vkCmdCopyBufferToImage") == 0) return (PFN_vkVoidFunction)mockCmdCopyBufToImg;
    if (strcmp(name, "vkCmdResetQueryPool") == 0) return (PFN_vkVoidFunction)mockCmdResetQueryPool;
    if (strcmp(name, "vkCmdBeginQuery") == 0) return (PFN_vkVoidFunction)mockCmdBeginQuery;
    if (strcmp(name, "vkCmdEndQuery") == 0) return (PFN_vkVoidFunction)mockCmdEndQuery;
    if (strcmp(name, "vkCmdBeginVideoCodingKHR") == 0) return (PFN_vkVoidFunction)mockCmdBeginVideo;
    if (strcmp(name, "vkCmdControlVideoCodingKHR") == 0) return (PFN_vkVoidFunction)mockCmdControlVideo;
    if (strcmp(name, "vkCmdEncodeVideoKHR") == 0) return (PFN_vkVoidFunction)mockCmdEncodeVideo;
    if (strcmp(name, "vkCmdEndVideoCodingKHR") == 0) return (PFN_vkVoidFunction)mockCmdEndVideo;
    if (g_mock_av1.enable_csc_and_sem) {
        if (strcmp(name, "vkCreateSemaphore") == 0) return (PFN_vkVoidFunction)mockCreateSemaphore;
        if (strcmp(name, "vkDestroySemaphore") == 0) return (PFN_vkVoidFunction)mockDestroySemaphore;
        if (strcmp(name, "vkCreateShaderModule") == 0) return (PFN_vkVoidFunction)mockCreateShaderModule;
        if (strcmp(name, "vkDestroyShaderModule") == 0) return (PFN_vkVoidFunction)mockDestroyShaderModule;
        if (strcmp(name, "vkCreateDescriptorSetLayout") == 0) return (PFN_vkVoidFunction)mockCreateDsl;
        if (strcmp(name, "vkDestroyDescriptorSetLayout") == 0) return (PFN_vkVoidFunction)mockDestroyDsl;
        if (strcmp(name, "vkCreatePipelineLayout") == 0) return (PFN_vkVoidFunction)mockCreatePipeLayout;
        if (strcmp(name, "vkDestroyPipelineLayout") == 0) return (PFN_vkVoidFunction)mockDestroyPipeLayout;
        if (strcmp(name, "vkCreateComputePipelines") == 0) return (PFN_vkVoidFunction)mockCreateComputePipes;
        if (strcmp(name, "vkDestroyPipeline") == 0) return (PFN_vkVoidFunction)mockDestroyPipeline;
        if (strcmp(name, "vkCreateDescriptorPool") == 0) return (PFN_vkVoidFunction)mockCreateDescPool;
        if (strcmp(name, "vkDestroyDescriptorPool") == 0) return (PFN_vkVoidFunction)mockDestroyDescPool;
        if (strcmp(name, "vkAllocateDescriptorSets") == 0) return (PFN_vkVoidFunction)mockAllocDescSets;
        if (strcmp(name, "vkUpdateDescriptorSets") == 0) return (PFN_vkVoidFunction)mockUpdateDescSets;
        if (strcmp(name, "vkCmdBindPipeline") == 0) return (PFN_vkVoidFunction)mockCmdBindPipeline;
        if (strcmp(name, "vkCmdBindDescriptorSets") == 0) return (PFN_vkVoidFunction)mockCmdBindDescSets;
        if (strcmp(name, "vkCmdPushConstants") == 0) return (PFN_vkVoidFunction)mockCmdPushConstants;
        if (strcmp(name, "vkCmdDispatch") == 0) return (PFN_vkVoidFunction)mockCmdDispatch;
    }
    if (g_mock_av1.enable_host_import && strcmp(name, "vkGetMemoryHostPointerPropertiesEXT") == 0)
        return (PFN_vkVoidFunction)mockGetMemHostPtrProps;
    return NULL;
}

static void testAv1MockSessionAndEncode(void) {
    // QP -> AV1 q_index clamping contract.
    assert(rn_vk_venc_qp_to_av1_qindex(0, 12u, 240u) == 128u);
    assert(rn_vk_venc_qp_to_av1_qindex(1, 12u, 240u) == 12u);
    assert(rn_vk_venc_qp_to_av1_qindex(26, 12u, 240u) == 130u);
    assert(rn_vk_venc_qp_to_av1_qindex(51, 12u, 240u) == 240u);

    memset(&g_mock_av1, 0, sizeof(g_mock_av1));
    static const char *const exts[] = {
        VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME,
    };
    rn_vk_video_shared_device_t sh;
    memset(&sh, 0, sizeof(sh));
    sh.instance = (void *)(uintptr_t)0x1u;
    sh.physical_device = (void *)(uintptr_t)0x2u;
    sh.device = (void *)(uintptr_t)0x3u;
    sh.gipa = (void *)(uintptr_t)mockGetInstProc;
    sh.tx_queue_family = 0;
    sh.enabled_dev_extensions = exts;
    sh.enabled_dev_extension_count = 2u;

    rn_vk_venc_caps_t caps;
    rn_vk_venc_ctx_t *ctx = rn_vk_venc_open_shared(&sh, &caps);
    assert(ctx != NULL && caps.has_encode_queue);
    assert((caps.codecs_mask & RN_VENC_MASK_AV1) != 0u);
    assert(caps.p010_supported[RN_VENC_AV1]);

    rn_vk_venc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = RN_VENC_AV1;
    cfg.width = 256u;
    cfg.height = 128u;
    cfg.bit_depth = 10u;
    cfg.gop_length = 4u;
    cfg.rc_mode = RN_VENC_RC_VBR;
    cfg.constant_qp = 26;

    rn_vk_venc_session_t *sess = NULL;
    assert(rn_vk_venc_session_create(ctx, &cfg, &sess) == 0 && sess != NULL);
    assert(g_mock_av1.saw_av1_profile && g_mock_av1.saw_av1_session_ci && g_mock_av1.saw_av1_params_ci);

    uint8_t hdr[64] = {0};
    size_t hdr_sz = 0;
    assert(rn_vk_venc_get_headers(sess, hdr, sizeof(hdr), &hdr_sz) == 0);
    assert(hdr_sz == sizeof(kMockAv1SeqObu) && memcmp(hdr, kMockAv1SeqObu, hdr_sz) == 0);

    uint8_t *y_plane = (uint8_t *)calloc(256u * 128u, 2u);
    uint8_t *uv_plane = (uint8_t *)calloc(256u * 64u, 2u);
    assert(y_plane && uv_plane);
    uint8_t bs_out[128] = {0};

    rn_vk_venc_frame_in_t fin;
    memset(&fin, 0, sizeof(fin));
    fin.width = 256u; fin.height = 128u; fin.bit_depth = 10u;
    fin.y_plane = y_plane; fin.y_stride = 512u;
    fin.uv_plane = uv_plane; fin.uv_stride = 512u;
    fin.pts = 1000;

    rn_vk_venc_frame_out_t fout;
    memset(&fout, 0, sizeof(fout));
    fout.bitstream = bs_out;
    fout.bitstream_cap = sizeof(bs_out);

    // Frame 0: KEY frame prepends Sequence Header OBU.
    assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
    assert(g_mock_av1.saw_av1_rc_info && g_mock_av1.encoded_frames == 1u);
    assert(g_mock_av1.last_frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY);
    assert(g_mock_av1.last_pred_mode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR);
    assert(g_mock_av1.last_ref0_slot == -1 && g_mock_av1.last_order_hint == 0u);
    assert(g_mock_av1.last_refresh_flags == 0xffu && g_mock_av1.last_q_index == 130u);
    assert(g_mock_av1.saw_setup_dpb_info && !g_mock_av1.saw_ref_dpb_info);
    assert(fout.is_keyframe && fout.bitstream_size == sizeof(kMockAv1SeqObu) + sizeof(kMockAv1KeyObu));
    assert(memcmp(bs_out, kMockAv1SeqObu, sizeof(kMockAv1SeqObu)) == 0);
    assert(memcmp(bs_out + sizeof(kMockAv1SeqObu), kMockAv1KeyObu, sizeof(kMockAv1KeyObu)) == 0);

    // A stride shorter than one row (256 samples * 2 bytes) must be refused, not read past.
    {
        rn_vk_venc_frame_in_t bad = fin;
        bad.y_stride = 256u;
        assert(rn_vk_venc_encode_frame(sess, &bad, &fout) == -EINVAL);
        bad = fin;
        bad.uv_stride = 511u;
        assert(rn_vk_venc_encode_frame(sess, &bad, &fout) == -EINVAL);
        assert(g_mock_av1.encoded_frames == 1u);
    }

    // Frame 1: INTER frame references slot 0 (LAST_FRAME) and does not prepend Sequence Header OBU.
    fin.pts = 2000;
    assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
    assert(g_mock_av1.encoded_frames == 2u);
    assert(g_mock_av1.last_frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTER);
    assert(g_mock_av1.last_pred_mode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR);
    assert(g_mock_av1.last_ref0_slot == 0 && g_mock_av1.last_order_hint == 1u);
    assert(g_mock_av1.last_refresh_flags == 0x02u);
    assert(g_mock_av1.saw_setup_dpb_info && g_mock_av1.saw_ref_dpb_info);
    assert(!fout.is_keyframe && fout.bitstream_size == sizeof(kMockAv1InterObu));
    assert(memcmp(bs_out, kMockAv1InterObu, sizeof(kMockAv1InterObu)) == 0);
    assert(g_mock_av1.begin_rc_frames == 2u);

    // av1C record builder matches ISO/IEC 14496-12 layout.
    uint8_t av1c[64] = {0};
    int av1c_len = rn_vk_venc_build_av1c(hdr, hdr_sz, 10u, rn_vk_venc_session_av1_level(sess), av1c, sizeof(av1c));
    assert(av1c_len == (int)(4u + hdr_sz));
    assert(av1c[0] == 0x81u && av1c[1] == (uint8_t)STD_VIDEO_AV1_LEVEL_5_1 && av1c[2] == 0x4cu && av1c[3] == 0x00u);
    assert(memcmp(av1c + 4u, kMockAv1SeqObu, hdr_sz) == 0);

    free(y_plane);
    free(uv_plane);
    rn_vk_venc_session_destroy(sess);
    rn_vk_venc_close(ctx);

    // Separate transfer (qf=0) and encode (qf=1) queues: upload runs on transfer queue, encode on encode queue.
    memset(&g_mock_av1, 0, sizeof(g_mock_av1));
    g_mock_av1.separate_queues = true;
    ctx = rn_vk_venc_open_shared(&sh, &caps);
    assert(ctx != NULL && caps.has_encode_queue);
    assert(caps.transfer_queue_family == 0u && caps.encode_queue_family == 1u);
    sess = NULL;
    assert(rn_vk_venc_session_create(ctx, &cfg, &sess) == 0 && sess != NULL);
    assert(g_mock_av1.saw_concurrent_src);
    y_plane = (uint8_t *)calloc(256u * 128u, 2u);
    uv_plane = (uint8_t *)calloc(256u * 64u, 2u);
    assert(y_plane && uv_plane);
    fin.y_plane = y_plane;
    fin.uv_plane = uv_plane;
    assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
    assert(g_mock_av1.tx_submits == 1u && g_mock_av1.enc_submits == 2u);
    assert(g_mock_av1.copy_cmds == 1u && g_mock_av1.last_copy_cb != g_mock_av1.last_enc_cb);
    free(y_plane);
    free(uv_plane);
    rn_vk_venc_session_destroy(sess);
    rn_vk_venc_close(ctx);
}

static void testHevcAndH264MockEncode(void) {
    static const char *const exts[] = {
        VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
    };
    rn_vk_video_shared_device_t sh;
    memset(&sh, 0, sizeof(sh));
    sh.instance = (void *)(uintptr_t)0x1u;
    sh.physical_device = (void *)(uintptr_t)0x2u;
    sh.device = (void *)(uintptr_t)0x3u;
    sh.gipa = (void *)(uintptr_t)mockGetInstProc;
    sh.tx_queue_family = 0;
    sh.enabled_dev_extensions = exts;
    sh.enabled_dev_extension_count = 3u;

    memset(&g_mock_av1, 0, sizeof(g_mock_av1));
    g_mock_av1.mock_codec_ops = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR |
                                VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;

    rn_vk_venc_caps_t caps;
    rn_vk_venc_ctx_t *ctx = rn_vk_venc_open_shared(&sh, &caps);
    assert(ctx != NULL && caps.has_encode_queue);
    assert((caps.codecs_mask & RN_VENC_MASK_H264) != 0u);
    assert((caps.codecs_mask & RN_VENC_MASK_HEVC) != 0u);

    // 1. HEVC: verify 64x64 CTB, 32x32 MaxTB, MaxNumMergeCand=5, P-frame RPS, and live RC update.
    rn_vk_venc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = RN_VENC_HEVC;
    cfg.width = 256u;
    cfg.height = 128u;
    cfg.bit_depth = 8u;
    cfg.fps_num = 60u;
    cfg.fps_den = 1u;
    cfg.gop_length = 60u;
    cfg.rc_mode = RN_VENC_RC_VBR;
    cfg.target_bitrate_bps = 8000000ull;
    cfg.max_bitrate_bps = 12000000ull;
    cfg.low_latency = true;

    rn_vk_venc_session_t *sess = NULL;
    assert(rn_vk_venc_session_create(ctx, &cfg, &sess) == 0 && sess != NULL);
    assert(g_mock_av1.saw_h265_params && g_mock_av1.h265_ctb_diff == 3u && g_mock_av1.h265_tb_diff == 3u);

    uint8_t *y_plane = (uint8_t *)calloc(256u * 128u, 1u);
    uint8_t *uv_plane = (uint8_t *)calloc(256u * 64u, 1u);
    assert(y_plane && uv_plane);
    uint8_t bs_out[256] = {0};

    rn_vk_venc_frame_in_t fin;
    memset(&fin, 0, sizeof(fin));
    fin.width = 256u; fin.height = 128u; fin.bit_depth = 8u;
    fin.y_plane = y_plane; fin.y_stride = 256u;
    fin.uv_plane = uv_plane; fin.uv_stride = 256u;

    rn_vk_venc_frame_out_t fout;
    memset(&fout, 0, sizeof(fout));
    fout.bitstream = bs_out;
    fout.bitstream_cap = sizeof(bs_out);

    // Frame 0 (IDR)
    assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
    assert(fout.is_keyframe && g_mock_av1.h265_max_merge_cand == 5u && g_mock_av1.h265_pic_output_flag == 1u);
    assert(!g_mock_av1.h265_had_rps && g_mock_av1.rc_control_calls == 1u);

    // Frame 1 (P): must attach short-term RPS with delta_poc = 2 (delta_minus1 = 1).
    assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
    assert(!fout.is_keyframe && g_mock_av1.h265_max_merge_cand == 5u && g_mock_av1.h265_pic_output_flag == 1u);
    assert(g_mock_av1.h265_had_rps && g_mock_av1.h265_rps_delta_minus1 == 1u);
    assert(g_mock_av1.rc_control_calls == 1u);

    // Dynamic rate control update -> next frame must issue vkCmdControlVideoCodingKHR.
    assert(rn_vk_venc_update_rate_control(sess, 4000000ull, 6000000ull, 30u, 1u, 120u) == 0);
    assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
    assert(g_mock_av1.rc_control_calls == 2u);
    assert(g_mock_av1.last_rc_avg_bps == 4000000ull && g_mock_av1.last_rc_max_bps == 6000000ull);
    assert(g_mock_av1.last_rc_fps_num == 30u && g_mock_av1.last_rc_gop == 120u);
    rn_vk_venc_session_destroy(sess);

    // 2. H.264: verify SPS VUI/MaxFrameNum=256 and clean frame_num wrap past 256 P-frames.
    cfg.codec = RN_VENC_H264;
    cfg.gop_length = 300u;
    sess = NULL;
    assert(rn_vk_venc_session_create(ctx, &cfg, &sess) == 0 && sess != NULL);
    assert(g_mock_av1.saw_h264_params);
    for (uint32_t i = 0; i < 260u; i++) {
        assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
        if (i == 0u) {
            assert(fout.is_keyframe && g_mock_av1.h264_last_idr_flag == 1u && g_mock_av1.h264_last_frame_num == 0u);
        } else if (i == 255u) {
            assert(!fout.is_keyframe && g_mock_av1.h264_last_frame_num == 255u && g_mock_av1.h264_last_ref_frame_num == 254u);
        } else if (i == 256u) {
            assert(!fout.is_keyframe && g_mock_av1.h264_last_idr_flag == 0u);
            assert(g_mock_av1.h264_last_frame_num == 0u && g_mock_av1.h264_last_ref_frame_num == 255u);
            assert(g_mock_av1.h264_last_poc == 512);
        }
    }

    free(y_plane);
    free(uv_plane);
    rn_vk_venc_session_destroy(sess);
    rn_vk_venc_close(ctx);
}

static void testBFramesMultiRefAndGpuCsc(void) {
    // 1. Pure B-frame + multi-ref GOP planner (I B B P B B P).
    rn_vk_venc_gop_t gop;
    rn_vk_venc_gop_init_ex(&gop, 12u, 4u, 2u);
    rn_vk_venc_frame_plan_t plans[4];
    assert(rn_vk_venc_gop_plan_minigop(&gop, 0u, false, plans, 4u) == 1u);
    assert(plans[0].frame_type == RN_VENC_FRAME_IDR && plans[0].setup_slot == 0 && plans[0].poc == 0 && plans[0].is_reference);

    assert(rn_vk_venc_gop_plan_minigop(&gop, 2u, false, plans, 4u) == 3u);
    // Anchor P coded first (disp=3, poc=6, fnum=1, setup=1, L0=0)
    assert(plans[0].frame_type == RN_VENC_FRAME_P && plans[0].display_order == 3u && plans[0].poc == 6 &&
           plans[0].frame_num == 1u && plans[0].setup_slot == 1 && plans[0].ref_slot == 0 && plans[0].is_reference);
    // B0 (disp=1, poc=2, fnum=2, non-ref, L0=0, L1=1) and B1 (disp=2, poc=4, fnum=2, non-ref, L0=0, L1=1)
    assert(plans[1].frame_type == RN_VENC_FRAME_B && !plans[1].is_reference && plans[1].setup_slot == -1 &&
           plans[1].poc == 2 && plans[1].frame_num == 2u && plans[1].ref_slot == 0 && plans[1].ref_l1_slot == 1);
    assert(plans[2].frame_type == RN_VENC_FRAME_B && !plans[2].is_reference && plans[2].setup_slot == -1 &&
           plans[2].poc == 4 && plans[2].frame_num == 2u && plans[2].ref_slot == 0 && plans[2].ref_l1_slot == 1);

    // Next mini-GOP: anchor P2 -> slot 2 (L0=1, golden=0 retained!)
    assert(rn_vk_venc_gop_plan_minigop(&gop, 2u, false, plans, 4u) == 3u);
    assert(plans[0].frame_type == RN_VENC_FRAME_P && plans[0].setup_slot == 2 &&
           plans[0].ref_slot == 1 && plans[0].golden_slot == 0 && plans[0].frame_num == 2u);
    assert(plans[1].frame_type == RN_VENC_FRAME_B && plans[1].ref_slot == 1 && plans[1].ref_l1_slot == 2);

    // 2. Mock HEVC B-frame reordering + EOS drain + strictly monotonic DTS <= PTS.
    static const char *const exts[] = {
        VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
    };
    rn_vk_video_shared_device_t sh;
    memset(&sh, 0, sizeof(sh));
    sh.instance = (void *)(uintptr_t)0x1u;
    sh.physical_device = (void *)(uintptr_t)0x2u;
    sh.device = (void *)(uintptr_t)0x3u;
    sh.gipa = (void *)(uintptr_t)mockGetInstProc;
    sh.tx_queue_family = 0;
    sh.enabled_dev_extensions = exts;
    sh.enabled_dev_extension_count = 5u;

    memset(&g_mock_av1, 0, sizeof(g_mock_av1));
    g_mock_av1.separate_queues = true;
    g_mock_av1.enable_csc_and_sem = true;
    g_mock_av1.enable_host_import = true;
    g_mock_av1.mock_codec_ops = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR |
                                VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR |
                                VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;

    rn_vk_venc_caps_t caps;
    rn_vk_venc_ctx_t *ctx = rn_vk_venc_open_shared(&sh, &caps);
    assert(ctx && caps.gpu_csc_supported && caps.host_import_supported && caps.bframes_supported);

    rn_vk_venc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = RN_VENC_HEVC;
    cfg.width = 256u; cfg.height = 128u; cfg.bit_depth = 8u;
    cfg.gop_length = 12u; cfg.rc_mode = RN_VENC_RC_VBR;
    cfg.allow_frame_reordering = true;
    cfg.max_b_frames = 2u;

    rn_vk_venc_session_t *sess = NULL;
    assert(rn_vk_venc_session_create(ctx, &cfg, &sess) == 0 && sess != NULL);
    assert(rn_vk_venc_session_uses_gpu_csc(sess));

    uint8_t *y_plane = (uint8_t *)calloc(256u * 128u, 1u);
    uint8_t *uv_plane = (uint8_t *)calloc(256u * 64u, 1u);
    uint8_t bs_out[256] = {0};
    rn_vk_venc_frame_in_t fin;
    memset(&fin, 0, sizeof(fin));
    fin.width = 256u; fin.height = 128u; fin.bit_depth = 8u;
    fin.y_plane = y_plane; fin.y_stride = 256u;
    fin.uv_plane = uv_plane; fin.uv_stride = 256u;

    rn_vk_venc_frame_out_t fout;
    memset(&fout, 0, sizeof(fout));
    fout.bitstream = bs_out; fout.bitstream_cap = sizeof(bs_out);

    int64_t prev_dts = -100000;
    uint32_t total_out = 0;
    uint32_t saw_b = 0;
    // Submit 6 frames (PTS = 0, 100, 200, 300, 400, 500) -> 0=IDR, [1=B,2=B,3=P], [4=B,5=P on flush]
    for (int i = 0; i < 6; i++) {
        fin.pts = (int64_t)i * 100;
        assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
        if (fout.bitstream_size > 0u) {
            assert(fout.dts <= fout.pts && fout.dts > prev_dts);
            prev_dts = fout.dts;
            if (fout.frame_type == RN_VENC_FRAME_B) {
                saw_b++;
                assert(g_mock_av1.h265_last_pic_type == STD_VIDEO_H265_PICTURE_TYPE_B);
                assert(g_mock_av1.h265_rps_num_neg == 1u && g_mock_av1.h265_rps_num_pos == 1u);
            }
            total_out++;
        }
        while (rn_vk_venc_flush_next(sess, false, &fout) == 1) {
            assert(fout.bitstream_size > 0u && fout.dts <= fout.pts && fout.dts > prev_dts);
            prev_dts = fout.dts;
            if (fout.frame_type == RN_VENC_FRAME_B) {
                saw_b++;
                assert(g_mock_av1.h265_last_pic_type == STD_VIDEO_H265_PICTURE_TYPE_B);
                assert(g_mock_av1.h265_rps_num_neg == 1u && g_mock_av1.h265_rps_num_pos == 1u);
            }
            total_out++;
        }
    }
    while (rn_vk_venc_flush_next(sess, true, &fout) == 1) {
        assert(fout.bitstream_size > 0u && fout.dts <= fout.pts && fout.dts > prev_dts);
        prev_dts = fout.dts;
        if (fout.frame_type == RN_VENC_FRAME_B) saw_b++;
        total_out++;
    }
    assert(total_out == 6u && saw_b == 3u);
    assert(g_mock_av1.sem_wait_submits >= 5u); // GPU-side semaphore chaining active!
    rn_vk_venc_session_destroy(sess);

    // 3. Mock 2-slot pipelined async submit + flush & GPU CSC zero-copy host import + staging fallback.
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = RN_VENC_H264;
    cfg.width = 256u; cfg.height = 128u; cfg.bit_depth = 8u;
    cfg.gop_length = 30u; cfg.rc_mode = RN_VENC_RC_VBR;
    g_mock_av1.bs_slot_count = 0u;
    g_mock_av1.csc_dispatches = 0u;
    g_mock_av1.host_import_allocs = 0u;
    assert(rn_vk_venc_session_create(ctx, &cfg, &sess) == 0 && sess != NULL);

    // 3a. 2-slot async pipeline (submit 3 frames -> 3rd reaps 1st; flush_next reaps 2nd and 3rd).
    fin.pts = 10;
    assert(rn_vk_venc_submit_frame_async(sess, &fin, &fout) == 0);
    fin.pts = 20;
    assert(rn_vk_venc_submit_frame_async(sess, &fin, &fout) == 0);
    fin.pts = 30;
    assert(rn_vk_venc_submit_frame_async(sess, &fin, &fout) == 1);
    assert(fout.pts == 10 && fout.is_keyframe && fout.bitstream_size > 0u);
    assert(rn_vk_venc_flush_next(sess, false, &fout) == 1 && fout.pts == 20 && !fout.is_keyframe);
    assert(rn_vk_venc_flush_next(sess, false, &fout) == 1 && fout.pts == 30 && !fout.is_keyframe);
    assert(rn_vk_venc_flush_next(sess, false, &fout) == 0);

    // 3b. Zero-copy RGB host import (4096-byte page-aligned pointer) -> GPU CSC compute dispatch.
    void *aligned_rgb = NULL;
    assert(posix_memalign(&aligned_rgb, 4096u, 256u * 128u * 4u + 4096u) == 0 && aligned_rgb != NULL);
    memset(aligned_rgb, 0x7f, 256u * 128u * 4u + 4096u);
    rn_vk_venc_rgb_frame_in_t rgbin;
    memset(&rgbin, 0, sizeof(rgbin));
    rgbin.width = 256u; rgbin.height = 128u;
    rgbin.format = RN_VENC_RGB_BGRA8;
    rgbin.rgb_plane = (const uint8_t *)aligned_rgb;
    rgbin.rgb_stride = 256u * 4u;
    rgbin.rgb_alloc_size = 256u * 128u * 4u;
    rgbin.pts = 40;
    assert(rn_vk_venc_encode_frame_rgb(sess, &rgbin, &fout) == 0 && fout.bitstream_size > 0u);
    assert(g_mock_av1.csc_dispatches == 1u && g_mock_av1.host_import_allocs == 1u);
    assert(g_mock_av1.last_csc_pc[0] == 256u && g_mock_av1.last_csc_pc[1] == 128u && g_mock_av1.last_csc_pc[5] == 0u);

    // 3c. Unaligned RGB pointer -> falls back to mapped RGB staging buffer, still uses GPU CSC.
    rgbin.format = RN_VENC_RGB_ARGB8;
    rgbin.bt601 = true;
    rgbin.rgb_plane = ((const uint8_t *)aligned_rgb) + 64u;
    rgbin.rgb_alloc_size = 0u;
    rgbin.pts = 50;
    assert(rn_vk_venc_encode_frame_rgb(sess, &rgbin, &fout) == 0 && fout.bitstream_size > 0u);
    assert(g_mock_av1.csc_dispatches == 2u && g_mock_av1.host_import_allocs == 1u);
    assert(g_mock_av1.last_csc_pc[5] == (1u | 4u)); // is_argb | is_bt601

    free(aligned_rgb);
    free(y_plane);
    free(uv_plane);
    rn_vk_venc_session_destroy(sess);
    rn_vk_venc_close(ctx);
}

static void testStandaloneWithoutIcd(void) {
    rn_vk_venc_caps_t caps;
    // No ICD in this directory: the opener must fail cleanly with a reason, not crash.
    rn_vk_venc_ctx_t *c = rn_vk_venc_open_standalone("/nonexistent-rednavi-vk-dir", &caps);
    if (c) { // a developer machine with RADV installed under the default search path
        rn_vk_venc_close(c);
        return;
    }
    assert(caps.status_reason[0] != '\0');
}

int main(void) {
    testStandaloneWithoutIcd();
    testConfigValidation();
    testGopAndRateControl();
    testBitstreamConversion();
    testInvalidSharedDevice();
    testAv1MockSessionAndEncode();
    testHevcAndH264MockEncode();
    testBFramesMultiRefAndGpuCsc();
    printf("rn_vk_video_encode_test: PASS\n");
    return 0;
}
