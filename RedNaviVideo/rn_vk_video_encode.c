// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Written by darrenintr for RedNavi_navi33; ported to the RX 7800 XT tree on 2026-12-07.
//
// RedNaviVideo: Vulkan Video (RADV VCN 4.0.4) hardware encode backend.
// Implements capability probing, GOP/rate-control/DPB planning, Annex-B <-> AVCC/HVCC
// conversion, and VK_KHR_video_encode_{queue,h264,h265,av1} session & frame execution.

#include "rn_vk_video_encode.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>

// -----------------------------------------------------------------------------
// Pure host-testable configuration, GOP, rate-control, and bitstream helpers
// -----------------------------------------------------------------------------

int rn_vk_venc_validate_config(const rn_vk_venc_config_t *cfg, rn_vk_venc_config_t *normalized_out) {
    if (!cfg || !normalized_out) return -EINVAL;
    if (cfg->codec >= RN_VENC_CODEC_COUNT) return -EINVAL;
    if (cfg->width < 64u || cfg->height < 64u || (cfg->width & 1u) || (cfg->height & 1u))
        return -EINVAL;
    if (cfg->codec == RN_VENC_H264 && (cfg->width > 4096u || cfg->height > 4096u))
        return -EINVAL;
    if ((cfg->codec == RN_VENC_HEVC || cfg->codec == RN_VENC_AV1) &&
        (cfg->width > 8192u || cfg->height > 4352u))
        return -EINVAL;
    uint32_t bd = cfg->bit_depth ? cfg->bit_depth : 8u;
    if (bd != 8u && bd != 10u) return -EINVAL;
    if (cfg->codec == RN_VENC_H264 && bd != 8u) return -EINVAL; // VCN 4.0 H.264 encode is 8-bit

    rn_vk_venc_config_t out = *cfg;
    out.bit_depth = bd;
    if (!out.fps_num) out.fps_num = 60u;
    if (!out.fps_den) out.fps_den = 1u;
    if (!out.gop_length) out.gop_length = 60u;
    if (out.constant_qp <= 0 || out.constant_qp > 51) out.constant_qp = 26;
    if (!out.target_bitrate_bps) out.target_bitrate_bps = 8000000ull;
    if (out.max_bitrate_bps < out.target_bitrate_bps)
        out.max_bitrate_bps = (out.target_bitrate_bps * 3ull) / 2ull;
    *normalized_out = out;
    return 0;
}

void rn_vk_venc_gop_init(rn_vk_venc_gop_t *gop, uint32_t gop_length, uint32_t max_dpb_slots) {
    if (!gop) return;
    memset(gop, 0, sizeof(*gop));
    gop->gop_length = gop_length ? gop_length : 60u;
    gop->max_dpb_slots = (max_dpb_slots >= 2u && max_dpb_slots <= 16u) ? max_dpb_slots : 2u;
    gop->active_ref_slot = -1;
    gop->next_setup_slot = 0;
}

rn_vk_venc_frame_plan_t rn_vk_venc_gop_next(rn_vk_venc_gop_t *gop, bool force_keyframe) {
    rn_vk_venc_frame_plan_t p;
    memset(&p, 0, sizeof(p));
    if (!gop) return p;

    const bool is_idr = force_keyframe || gop->active_ref_slot < 0 ||
                        (gop->gop_length > 0u && (gop->frame_index % gop->gop_length) == 0ull);
    const int32_t prev_slot = gop->active_ref_slot;
    const int32_t prev_poc = gop->poc;
    const uint32_t prev_fnum = gop->frame_num;

    if (is_idr) {
        p.frame_type = RN_VENC_FRAME_IDR;
        p.is_keyframe = true;
        p.idr_pic_id = gop->idr_pic_id;
        p.frame_num = 0u;
        p.poc = 0;
        p.setup_slot = 0;
        p.ref_slot = -1;
        gop->idr_pic_id = (gop->idr_pic_id + 1u) & 0xffffu;
        gop->frame_num = 0u;
        gop->poc = 0;
        gop->active_ref_slot = 0;
        gop->next_setup_slot = (gop->max_dpb_slots > 1u) ? 1 : 0;
    } else {
        p.frame_type = RN_VENC_FRAME_P;
        p.is_keyframe = false;
        p.idr_pic_id = gop->idr_pic_id;
        gop->frame_num = (gop->frame_num + 1u) & 0xffffu;
        gop->poc += 2;
        p.frame_num = gop->frame_num;
        p.poc = gop->poc;
        p.ref_slot = prev_slot;
        p.ref_poc = prev_poc;
        p.ref_frame_num = prev_fnum;
        p.setup_slot = gop->next_setup_slot;
        gop->active_ref_slot = p.setup_slot;
        gop->next_setup_slot = (p.setup_slot + 1) % (int32_t)gop->max_dpb_slots;
    }
    gop->frame_index++;
    return p;
}

rn_vk_venc_rc_mode_t rn_vk_venc_select_rc(rn_vk_venc_rc_mode_t requested, uint32_t hw_rc_mask) {
    if (requested == RN_VENC_RC_CBR && (hw_rc_mask & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR))
        return RN_VENC_RC_CBR;
    if (requested == RN_VENC_RC_VBR && (hw_rc_mask & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR))
        return RN_VENC_RC_VBR;
    if (requested == RN_VENC_RC_DISABLED && (hw_rc_mask & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR))
        return RN_VENC_RC_DISABLED;
    if (hw_rc_mask & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) return RN_VENC_RC_VBR;
    if (hw_rc_mask & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) return RN_VENC_RC_CBR;
    if (hw_rc_mask & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) return RN_VENC_RC_DISABLED;
    return RN_VENC_RC_DEFAULT;
}

uint32_t rn_vk_venc_qp_to_av1_qindex(int32_t qp, uint32_t min_q, uint32_t max_q) {
    if (max_q == 0u || max_q > 255u) max_q = 255u;
    if (min_q > max_q) min_q = 0u;
    uint32_t q = (qp <= 0) ? 128u : (uint32_t)(qp * 5);
    if (q < min_q) q = min_q;
    if (q > max_q) q = max_q;
    return q;
}

static uint8_t av1_dim_bits_minus_1(uint32_t dim) {
    uint32_t v = (dim > 1u) ? (dim - 1u) : 1u;
    uint8_t bits = 0u;
    while (v > 0u && bits < 16u) {
        bits++;
        v >>= 1u;
    }
    return bits > 0u ? (uint8_t)(bits - 1u) : 0u;
}

static const uint8_t *find_start_code(const uint8_t *p, const uint8_t *end, size_t *sc_len_out) {
    while (p + 3 <= end) {
        if (p[0] == 0x00u && p[1] == 0x00u) {
            if (p[2] == 0x01u) {
                if (sc_len_out) *sc_len_out = 3u;
                return p;
            }
            if (p + 4 <= end && p[2] == 0x00u && p[3] == 0x01u) {
                if (sc_len_out) *sc_len_out = 4u;
                return p;
            }
        }
        p++;
    }
    return NULL;
}

int rn_vk_venc_annexb_to_length_prefixed(const uint8_t *src, size_t src_size,
                                         uint8_t *dst, size_t dst_cap,
                                         uint32_t *nalu_count_out) {
    if (!src || !src_size || !dst) return -EINVAL;
    const uint8_t *end = src + src_size;
    size_t sc_len = 0;
    const uint8_t *cur = find_start_code(src, end, &sc_len);
    if (!cur) return -EINVAL;

    size_t written = 0;
    uint32_t count = 0;
    while (cur) {
        const uint8_t *nalu = cur + sc_len;
        size_t next_sc_len = 0;
        const uint8_t *next = find_start_code(nalu, end, &next_sc_len);
        const uint8_t *nalu_end = next ? next : end;
        // Trim trailing zero padding bytes before next start code.
        while (nalu_end > nalu && nalu_end[-1] == 0x00u && next != NULL) nalu_end--;
        const size_t nalu_len = (size_t)(nalu_end - nalu);
        if (nalu_len > 0) {
            if (written + 4u + nalu_len > dst_cap) return -ENOSPC;
            dst[written + 0u] = (uint8_t)((nalu_len >> 24) & 0xffu);
            dst[written + 1u] = (uint8_t)((nalu_len >> 16) & 0xffu);
            dst[written + 2u] = (uint8_t)((nalu_len >> 8) & 0xffu);
            dst[written + 3u] = (uint8_t)(nalu_len & 0xffu);
            memcpy(dst + written + 4u, nalu, nalu_len);
            written += 4u + nalu_len;
            count++;
        }
        cur = next;
        sc_len = next_sc_len;
    }
    if (nalu_count_out) *nalu_count_out = count;
    return (int)written;
}

int rn_vk_venc_build_avcc_from_annexb(const uint8_t *annexb, size_t annexb_size,
                                      uint8_t *avcc_out, size_t avcc_cap) {
    if (!annexb || !annexb_size || !avcc_out) return -EINVAL;
    const uint8_t *sps_ptr[8] = {0}, *pps_ptr[8] = {0};
    size_t sps_len[8] = {0}, pps_len[8] = {0};
    uint32_t sps_n = 0, pps_n = 0;

    const uint8_t *end = annexb + annexb_size;
    size_t sc_len = 0;
    const uint8_t *cur = find_start_code(annexb, end, &sc_len);
    while (cur) {
        const uint8_t *nalu = cur + sc_len;
        size_t next_sc = 0;
        const uint8_t *next = find_start_code(nalu, end, &next_sc);
        const uint8_t *nalu_end = next ? next : end;
        if (nalu_end > nalu) {
            const uint8_t ntype = nalu[0] & 0x1fu;
            const size_t nlen = (size_t)(nalu_end - nalu);
            if (ntype == 7u && sps_n < 8u) { sps_ptr[sps_n] = nalu; sps_len[sps_n] = nlen; sps_n++; }
            else if (ntype == 8u && pps_n < 8u) { pps_ptr[pps_n] = nalu; pps_len[pps_n] = nlen; pps_n++; }
        }
        cur = next;
        sc_len = next_sc;
    }
    if (sps_n == 0u || pps_n == 0u) return -ENOENT;

    size_t need = 7u;
    for (uint32_t i = 0; i < sps_n; i++) need += 2u + sps_len[i];
    for (uint32_t i = 0; i < pps_n; i++) need += 2u + pps_len[i];
    if (need > avcc_cap) return -ENOSPC;

    size_t off = 0;
    avcc_out[off++] = 0x01u;
    avcc_out[off++] = sps_len[0] > 1u ? sps_ptr[0][1] : 0x64u;
    avcc_out[off++] = sps_len[0] > 2u ? sps_ptr[0][2] : 0x00u;
    avcc_out[off++] = sps_len[0] > 3u ? sps_ptr[0][3] : 0x28u;
    avcc_out[off++] = 0xffu; // 4-byte NALU lengths
    avcc_out[off++] = (uint8_t)(0xe0u | (sps_n & 0x1fu));
    for (uint32_t i = 0; i < sps_n; i++) {
        avcc_out[off++] = (uint8_t)((sps_len[i] >> 8) & 0xffu);
        avcc_out[off++] = (uint8_t)(sps_len[i] & 0xffu);
        memcpy(avcc_out + off, sps_ptr[i], sps_len[i]);
        off += sps_len[i];
    }
    avcc_out[off++] = (uint8_t)pps_n;
    for (uint32_t i = 0; i < pps_n; i++) {
        avcc_out[off++] = (uint8_t)((pps_len[i] >> 8) & 0xffu);
        avcc_out[off++] = (uint8_t)(pps_len[i] & 0xffu);
        memcpy(avcc_out + off, pps_ptr[i], pps_len[i]);
        off += pps_len[i];
    }
    return (int)off;
}

int rn_vk_venc_build_hvcc_from_annexb(const uint8_t *annexb, size_t annexb_size,
                                      uint8_t *hvcc_out, size_t hvcc_cap) {
    if (!annexb || !annexb_size || !hvcc_out) return -EINVAL;
    const uint8_t *ptrs[3][4] = {{0}};
    size_t lens[3][4] = {{0}};
    uint32_t counts[3] = {0};
    static const uint8_t kTypes[3] = {32u, 33u, 34u}; // VPS, SPS, PPS

    const uint8_t *end = annexb + annexb_size;
    size_t sc_len = 0;
    const uint8_t *cur = find_start_code(annexb, end, &sc_len);
    while (cur) {
        const uint8_t *nalu = cur + sc_len;
        size_t next_sc = 0;
        const uint8_t *next = find_start_code(nalu, end, &next_sc);
        const uint8_t *nalu_end = next ? next : end;
        if (nalu_end > nalu) {
            const uint8_t ntype = (uint8_t)((nalu[0] >> 1) & 0x3fu);
            const size_t nlen = (size_t)(nalu_end - nalu);
            for (int k = 0; k < 3; k++) {
                if (ntype == kTypes[k] && counts[k] < 4u) {
                    ptrs[k][counts[k]] = nalu;
                    lens[k][counts[k]] = nlen;
                    counts[k]++;
                }
            }
        }
        cur = next;
        sc_len = next_sc;
    }
    if (!counts[0] || !counts[1] || !counts[2]) return -ENOENT;

    size_t need = 23u;
    uint8_t n_arrays = 0u;
    for (int k = 0; k < 3; k++) {
        if (!counts[k]) continue;
        n_arrays++;
        need += 3u;
        for (uint32_t i = 0; i < counts[k]; i++) need += 2u + lens[k][i];
    }
    if (need > hvcc_cap) return -ENOSPC;

    memset(hvcc_out, 0, 23u);
    hvcc_out[0] = 1u;
    hvcc_out[1] = 1u; // Main profile
    hvcc_out[12] = 93u;
    hvcc_out[21] = 0xffu; // 4-byte NALU lengths
    hvcc_out[22] = n_arrays;
    size_t off = 23u;
    for (int k = 0; k < 3; k++) {
        if (!counts[k]) continue;
        hvcc_out[off++] = (uint8_t)(0x80u | kTypes[k]);
        hvcc_out[off++] = (uint8_t)((counts[k] >> 8) & 0xffu);
        hvcc_out[off++] = (uint8_t)(counts[k] & 0xffu);
        for (uint32_t i = 0; i < counts[k]; i++) {
            hvcc_out[off++] = (uint8_t)((lens[k][i] >> 8) & 0xffu);
            hvcc_out[off++] = (uint8_t)(lens[k][i] & 0xffu);
            memcpy(hvcc_out + off, ptrs[k][i], lens[k][i]);
            off += lens[k][i];
        }
    }
    return (int)off;
}

// -----------------------------------------------------------------------------
// Vulkan Video Encode runtime context & session execution
// -----------------------------------------------------------------------------

struct rn_vk_venc_ctx {
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties2 pfnGetQueueProps2;
    PFN_vkGetPhysicalDeviceMemoryProperties pfnGetMemProps;
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR pfnGetVideoCaps;
    PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR pfnGetVideoFmts;
    PFN_vkGetDeviceQueue pfnGetDeviceQueue;
    PFN_vkCreateVideoSessionKHR pfnCreateSession;
    PFN_vkDestroyVideoSessionKHR pfnDestroySession;
    PFN_vkGetVideoSessionMemoryRequirementsKHR pfnGetSessionMemReqs;
    PFN_vkBindVideoSessionMemoryKHR pfnBindSessionMem;
    PFN_vkCreateVideoSessionParametersKHR pfnCreateParams;
    PFN_vkDestroyVideoSessionParametersKHR pfnDestroyParams;
    PFN_vkGetEncodedVideoSessionParametersKHR pfnGetEncodedParams;
    PFN_vkCreateCommandPool pfnCreateCmdPool;
    PFN_vkDestroyCommandPool pfnDestroyCmdPool;
    PFN_vkAllocateCommandBuffers pfnAllocCmdBufs;
    PFN_vkResetCommandBuffer pfnResetCmdBuf;
    PFN_vkBeginCommandBuffer pfnBeginCmdBuf;
    PFN_vkEndCommandBuffer pfnEndCmdBuf;
    PFN_vkQueueSubmit pfnQueueSubmit;
    PFN_vkQueueWaitIdle pfnQueueWaitIdle;
    PFN_vkCreateFence pfnCreateFence;
    PFN_vkDestroyFence pfnDestroyFence;
    PFN_vkWaitForFences pfnWaitForFences;
    PFN_vkResetFences pfnResetFences;
    PFN_vkCreateBuffer pfnCreateBuffer;
    PFN_vkDestroyBuffer pfnDestroyBuffer;
    PFN_vkGetBufferMemoryRequirements pfnGetBufMemReqs;
    PFN_vkBindBufferMemory pfnBindBufMem;
    PFN_vkCreateImage pfnCreateImage;
    PFN_vkDestroyImage pfnDestroyImage;
    PFN_vkGetImageMemoryRequirements pfnGetImgMemReqs;
    PFN_vkBindImageMemory pfnBindImgMem;
    PFN_vkCreateImageView pfnCreateImageView;
    PFN_vkDestroyImageView pfnDestroyImageView;
    PFN_vkAllocateMemory pfnAllocMem;
    PFN_vkFreeMemory pfnFreeMem;
    PFN_vkMapMemory pfnMapMem;
    PFN_vkUnmapMemory pfnUnmapMem;
    PFN_vkCreateQueryPool pfnCreateQueryPool;
    PFN_vkDestroyQueryPool pfnDestroyQueryPool;
    PFN_vkGetQueryPoolResults pfnGetQueryResults;
    PFN_vkCmdPipelineBarrier pfnCmdBarrier;
    PFN_vkCmdCopyBufferToImage pfnCmdCopyBufToImg;
    PFN_vkCmdResetQueryPool pfnCmdResetQueryPool;
    PFN_vkCmdBeginQuery pfnCmdBeginQuery;
    PFN_vkCmdEndQuery pfnCmdEndQuery;
    PFN_vkCmdBeginVideoCodingKHR pfnCmdBeginVideo;
    PFN_vkCmdControlVideoCodingKHR pfnCmdControlVideo;
    PFN_vkCmdEncodeVideoKHR pfnCmdEncodeVideo;
    PFN_vkCmdEndVideoCodingKHR pfnCmdEndVideo;
    VkPhysicalDeviceMemoryProperties mem_props;
    VkQueue encode_queue;
    VkQueue transfer_queue;
    rn_vk_venc_caps_t caps;
    StdVideoAV1Level av1_max_level;
    VkVideoEncodeAV1SuperblockSizeFlagsKHR av1_superblock_sizes;
    uint32_t av1_min_q_index;
    uint32_t av1_max_q_index;
    VkVideoEncodeAV1StdFlagsKHR av1_std_syntax_flags;
};

struct rn_vk_venc_session {
    rn_vk_venc_ctx_t *ctx;
    rn_vk_venc_config_t cfg;
    rn_vk_venc_rc_mode_t active_rc;
    rn_vk_venc_gop_t gop;
    uint8_t av1_slot_order_hint[4];
    uint32_t av1_slot_frame_id[4];
    VkVideoSessionKHR session;
    VkVideoSessionParametersKHR params;
    VkDeviceMemory session_mems[8];
    uint32_t session_mem_count;
    VkCommandPool enc_pool;
    VkCommandBuffer enc_cmd;
    VkFence fence;
    VkQueryPool query_pool;
    VkImage src_image;
    VkImageView src_view;
    VkDeviceMemory src_mem;
    VkImage dpb_image;
    VkImageView dpb_views[4];
    VkDeviceMemory dpb_mem;
    uint32_t dpb_slots;
    VkBuffer upload_buf;
    VkDeviceMemory upload_mem;
    void *upload_ptr;
    size_t upload_size;
    VkBuffer bs_buf;
    VkDeviceMemory bs_mem;
    void *bs_ptr;
    size_t bs_size;
    bool initialized_coding;
    uint8_t headers[512];
    size_t headers_size;
};

static bool has_ext(const rn_vk_video_shared_device_t *sh, const char *name) {
    if (!sh || !sh->enabled_dev_extensions) return false;
    for (uint32_t i = 0; i < sh->enabled_dev_extension_count; i++) {
        if (sh->enabled_dev_extensions[i] && strcmp(sh->enabled_dev_extensions[i], name) == 0)
            return true;
    }
    return false;
}

static int find_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t type_bits,
                         VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && ((mp->memoryTypes[i].propertyFlags & want) == want))
            return (int)i;
    }
    return -1;
}

static void probe_codec_profile(rn_vk_venc_ctx_t *c, rn_vk_venc_codec_t codec) {
    if (!c->pfnGetVideoCaps) return;
    VkVideoProfileInfoKHR prof;
    memset(&prof, 0, sizeof(prof));
    prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
    prof.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    prof.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    prof.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

    VkVideoEncodeH264ProfileInfoKHR h264_prof;
    VkVideoEncodeH265ProfileInfoKHR h265_prof;
    VkVideoEncodeAV1ProfileInfoKHR av1_prof;
    memset(&h264_prof, 0, sizeof(h264_prof));
    memset(&h265_prof, 0, sizeof(h265_prof));
    memset(&av1_prof, 0, sizeof(av1_prof));

    VkVideoEncodeH264CapabilitiesKHR h264_caps;
    VkVideoEncodeH265CapabilitiesKHR h265_caps;
    VkVideoEncodeAV1CapabilitiesKHR av1_caps;
    memset(&h264_caps, 0, sizeof(h264_caps));
    memset(&h265_caps, 0, sizeof(h265_caps));
    memset(&av1_caps, 0, sizeof(av1_caps));

    VkVideoEncodeCapabilitiesKHR enc_caps;
    memset(&enc_caps, 0, sizeof(enc_caps));
    enc_caps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR;

    if (codec == RN_VENC_H264) {
        prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
        h264_prof.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR;
        h264_prof.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_MAIN;
        prof.pNext = &h264_prof;
        h264_caps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR;
        enc_caps.pNext = &h264_caps;
    } else if (codec == RN_VENC_HEVC) {
        prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        h265_prof.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR;
        h265_prof.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
        prof.pNext = &h265_prof;
        h265_caps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR;
        enc_caps.pNext = &h265_caps;
    } else {
        prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
        av1_prof.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR;
        av1_prof.stdProfile = STD_VIDEO_AV1_PROFILE_MAIN;
        prof.pNext = &av1_prof;
        av1_caps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR;
        enc_caps.pNext = &av1_caps;
    }

    VkVideoCapabilitiesKHR vcaps;
    memset(&vcaps, 0, sizeof(vcaps));
    vcaps.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
    vcaps.pNext = &enc_caps;

    if (c->pfnGetVideoCaps(c->phys, &prof, &vcaps) != VK_SUCCESS) return;
    c->caps.codecs_mask |= (1u << codec);
    c->caps.max_width[codec] = vcaps.maxCodedExtent.width;
    c->caps.max_height[codec] = vcaps.maxCodedExtent.height;
    c->caps.max_dpb_slots[codec] = vcaps.maxDpbSlots;
    c->caps.rc_modes_mask[codec] = enc_caps.rateControlModes;
    c->caps.max_bitrate[codec] = enc_caps.maxBitrate;
    c->caps.nv12_supported[codec] = true;
    c->caps.p010_supported[codec] = (codec != RN_VENC_H264);
    if (codec == RN_VENC_AV1) {
        c->av1_max_level = av1_caps.maxLevel;
        c->av1_superblock_sizes = av1_caps.superblockSizes;
        c->av1_min_q_index = av1_caps.minQIndex;
        c->av1_max_q_index = av1_caps.maxQIndex ? av1_caps.maxQIndex : 255u;
        c->av1_std_syntax_flags = av1_caps.stdSyntaxFlags;
    }
}

rn_vk_venc_ctx_t *rn_vk_venc_open_shared(const rn_vk_video_shared_device_t *shared,
                                         rn_vk_venc_caps_t *caps_out) {
    if (caps_out) memset(caps_out, 0, sizeof(*caps_out));
    if (!shared || !shared->instance || !shared->physical_device || !shared->device || !shared->gipa) {
        if (caps_out) snprintf(caps_out->status_reason, sizeof(caps_out->status_reason), "invalid shared Vulkan device");
        return NULL;
    }
    rn_vk_venc_ctx_t *c = (rn_vk_venc_ctx_t *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->instance = (VkInstance)shared->instance;
    c->phys = (VkPhysicalDevice)shared->physical_device;
    c->device = (VkDevice)shared->device;
    c->gipa = (PFN_vkGetInstanceProcAddr)shared->gipa;
    c->caps.device_opened = true;

#define LOAD_I(field, name) c->field = (PFN_##name)c->gipa(c->instance, #name)
    LOAD_I(gdpa, vkGetDeviceProcAddr);
    LOAD_I(pfnGetQueueProps2, vkGetPhysicalDeviceQueueFamilyProperties2);
    LOAD_I(pfnGetMemProps, vkGetPhysicalDeviceMemoryProperties);
    LOAD_I(pfnGetVideoCaps, vkGetPhysicalDeviceVideoCapabilitiesKHR);
    LOAD_I(pfnGetVideoFmts, vkGetPhysicalDeviceVideoFormatPropertiesKHR);
#undef LOAD_I

    if (!c->gdpa || !c->pfnGetQueueProps2 || !c->pfnGetMemProps) {
        snprintf(c->caps.status_reason, sizeof(c->caps.status_reason), "missing core Vulkan entry points");
        if (caps_out) *caps_out = c->caps;
        free(c);
        return NULL;
    }
    c->pfnGetMemProps(c->phys, &c->mem_props);

    if (!has_ext(shared, VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME)) {
        snprintf(c->caps.status_reason, sizeof(c->caps.status_reason),
                 "VK_KHR_video_encode_queue not enabled on shared device");
        if (caps_out) *caps_out = c->caps;
        return c;
    }

    // Discover a queue family exposing VK_QUEUE_VIDEO_ENCODE_BIT_KHR.
    uint32_t qf_count = 0;
    c->pfnGetQueueProps2(c->phys, &qf_count, NULL);
    int enc_qf = -1;
    uint32_t enc_ops = 0;
    if (qf_count > 0 && qf_count <= 32u) {
        VkQueueFamilyProperties2 qprops[32];
        VkQueueFamilyVideoPropertiesKHR vprops[32];
        memset(qprops, 0, sizeof(qprops));
        memset(vprops, 0, sizeof(vprops));
        for (uint32_t i = 0; i < qf_count; i++) {
            qprops[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
            vprops[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
            qprops[i].pNext = &vprops[i];
        }
        c->pfnGetQueueProps2(c->phys, &qf_count, qprops);
        for (uint32_t i = 0; i < qf_count; i++) {
            if (qprops[i].queueFamilyProperties.queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) {
                enc_qf = (int)i;
                enc_ops = vprops[i].videoCodecOperations;
                break;
            }
        }
    }
    if (enc_qf < 0) {
        snprintf(c->caps.status_reason, sizeof(c->caps.status_reason),
                 "no VK_QUEUE_VIDEO_ENCODE_BIT_KHR queue family");
        if (caps_out) *caps_out = c->caps;
        return c;
    }

#define LOAD_D(field, name) c->field = (PFN_##name)c->gdpa(c->device, #name)
    LOAD_D(pfnGetDeviceQueue, vkGetDeviceQueue);
    LOAD_D(pfnCreateSession, vkCreateVideoSessionKHR);
    LOAD_D(pfnDestroySession, vkDestroyVideoSessionKHR);
    LOAD_D(pfnGetSessionMemReqs, vkGetVideoSessionMemoryRequirementsKHR);
    LOAD_D(pfnBindSessionMem, vkBindVideoSessionMemoryKHR);
    LOAD_D(pfnCreateParams, vkCreateVideoSessionParametersKHR);
    LOAD_D(pfnDestroyParams, vkDestroyVideoSessionParametersKHR);
    LOAD_D(pfnGetEncodedParams, vkGetEncodedVideoSessionParametersKHR);
    LOAD_D(pfnCreateCmdPool, vkCreateCommandPool);
    LOAD_D(pfnDestroyCmdPool, vkDestroyCommandPool);
    LOAD_D(pfnAllocCmdBufs, vkAllocateCommandBuffers);
    LOAD_D(pfnResetCmdBuf, vkResetCommandBuffer);
    LOAD_D(pfnBeginCmdBuf, vkBeginCommandBuffer);
    LOAD_D(pfnEndCmdBuf, vkEndCommandBuffer);
    LOAD_D(pfnQueueSubmit, vkQueueSubmit);
    LOAD_D(pfnQueueWaitIdle, vkQueueWaitIdle);
    LOAD_D(pfnCreateFence, vkCreateFence);
    LOAD_D(pfnDestroyFence, vkDestroyFence);
    LOAD_D(pfnWaitForFences, vkWaitForFences);
    LOAD_D(pfnResetFences, vkResetFences);
    LOAD_D(pfnCreateBuffer, vkCreateBuffer);
    LOAD_D(pfnDestroyBuffer, vkDestroyBuffer);
    LOAD_D(pfnGetBufMemReqs, vkGetBufferMemoryRequirements);
    LOAD_D(pfnBindBufMem, vkBindBufferMemory);
    LOAD_D(pfnCreateImage, vkCreateImage);
    LOAD_D(pfnDestroyImage, vkDestroyImage);
    LOAD_D(pfnGetImgMemReqs, vkGetImageMemoryRequirements);
    LOAD_D(pfnBindImgMem, vkBindImageMemory);
    LOAD_D(pfnCreateImageView, vkCreateImageView);
    LOAD_D(pfnDestroyImageView, vkDestroyImageView);
    LOAD_D(pfnAllocMem, vkAllocateMemory);
    LOAD_D(pfnFreeMem, vkFreeMemory);
    LOAD_D(pfnMapMem, vkMapMemory);
    LOAD_D(pfnUnmapMem, vkUnmapMemory);
    LOAD_D(pfnCreateQueryPool, vkCreateQueryPool);
    LOAD_D(pfnDestroyQueryPool, vkDestroyQueryPool);
    LOAD_D(pfnGetQueryResults, vkGetQueryPoolResults);
    LOAD_D(pfnCmdBarrier, vkCmdPipelineBarrier);
    LOAD_D(pfnCmdCopyBufToImg, vkCmdCopyBufferToImage);
    LOAD_D(pfnCmdResetQueryPool, vkCmdResetQueryPool);
    LOAD_D(pfnCmdBeginQuery, vkCmdBeginQuery);
    LOAD_D(pfnCmdEndQuery, vkCmdEndQuery);
    LOAD_D(pfnCmdBeginVideo, vkCmdBeginVideoCodingKHR);
    LOAD_D(pfnCmdControlVideo, vkCmdControlVideoCodingKHR);
    LOAD_D(pfnCmdEncodeVideo, vkCmdEncodeVideoKHR);
    LOAD_D(pfnCmdEndVideo, vkCmdEndVideoCodingKHR);
#undef LOAD_D

    c->caps.has_encode_queue = true;
    c->caps.encode_queue_family = (uint32_t)enc_qf;
    c->caps.transfer_queue_family = (shared->tx_queue_family >= 0)
                                  ? (uint32_t)shared->tx_queue_family : (uint32_t)enc_qf;
    if (c->pfnGetDeviceQueue) {
        c->pfnGetDeviceQueue(c->device, c->caps.encode_queue_family, 0, &c->encode_queue);
        c->pfnGetDeviceQueue(c->device, c->caps.transfer_queue_family, 0, &c->transfer_queue);
    }

    if ((enc_ops & VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) &&
        has_ext(shared, VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME))
        probe_codec_profile(c, RN_VENC_H264);
    if ((enc_ops & VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) &&
        has_ext(shared, VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME))
        probe_codec_profile(c, RN_VENC_HEVC);
    if ((enc_ops & VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) &&
        has_ext(shared, VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME))
        probe_codec_profile(c, RN_VENC_AV1);

    snprintf(c->caps.status_reason, sizeof(c->caps.status_reason),
             c->caps.codecs_mask ? "VCN 4.0 hardware video encode ready" : "encode queue has no enabled codec extensions");
    if (caps_out) *caps_out = c->caps;
    return c;
}

void rn_vk_venc_close(rn_vk_venc_ctx_t *ctx) {
    free(ctx);
}

const rn_vk_venc_caps_t *rn_vk_venc_caps(const rn_vk_venc_ctx_t *ctx) {
    return ctx ? &ctx->caps : NULL;
}

static int alloc_host_buffer(rn_vk_venc_ctx_t *c, size_t size, VkBufferUsageFlags usage,
                             const VkVideoProfileListInfoKHR *prof_list,
                             VkBuffer *buf_out, VkDeviceMemory *mem_out, void **ptr_out) {
    VkBufferCreateInfo bci;
    memset(&bci, 0, sizeof(bci));
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.pNext = prof_list;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (c->pfnCreateBuffer(c->device, &bci, NULL, buf_out) != VK_SUCCESS) return -ENOMEM;

    VkMemoryRequirements req;
    c->pfnGetBufMemReqs(c->device, *buf_out, &req);
    int mt = find_mem_type(&c->mem_props, req.memoryTypeBits,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) return -ENOMEM;

    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof(mai));
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = (uint32_t)mt;
    if (c->pfnAllocMem(c->device, &mai, NULL, mem_out) != VK_SUCCESS) return -ENOMEM;
    if (c->pfnBindBufMem(c->device, *buf_out, *mem_out, 0) != VK_SUCCESS) return -EIO;
    if (c->pfnMapMem(c->device, *mem_out, 0, size, 0, ptr_out) != VK_SUCCESS) return -EIO;
    return 0;
}

int rn_vk_venc_session_create(rn_vk_venc_ctx_t *ctx, const rn_vk_venc_config_t *cfg_in,
                              rn_vk_venc_session_t **out_session) {
    if (!ctx || !cfg_in || !out_session) return -EINVAL;
    *out_session = NULL;
    if (!ctx->caps.has_encode_queue || !ctx->pfnCreateSession || !ctx->pfnCmdEncodeVideo)
        return -ENOTSUP;

    rn_vk_venc_config_t cfg;
    int rc = rn_vk_venc_validate_config(cfg_in, &cfg);
    if (rc != 0) return rc;
    if (!(ctx->caps.codecs_mask & (1u << cfg.codec))) return -ENOTSUP;

    rn_vk_venc_session_t *s = (rn_vk_venc_session_t *)calloc(1, sizeof(*s));
    if (!s) return -ENOMEM;
    s->ctx = ctx;
    s->cfg = cfg;
    s->active_rc = rn_vk_venc_select_rc(cfg.rc_mode, ctx->caps.rc_modes_mask[cfg.codec]);
    s->dpb_slots = (ctx->caps.max_dpb_slots[cfg.codec] >= 2u) ? 2u : 1u;
    rn_vk_venc_gop_init(&s->gop, cfg.gop_length, s->dpb_slots);

    const VkFormat fmt = (cfg.bit_depth == 10u)
                       ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
                       : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    VkVideoProfileInfoKHR prof;
    memset(&prof, 0, sizeof(prof));
    prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
    prof.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    prof.lumaBitDepth = (cfg.bit_depth == 10u) ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR
                                               : VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    prof.chromaBitDepth = prof.lumaBitDepth;

    VkVideoEncodeH264ProfileInfoKHR h264_prof;
    VkVideoEncodeH265ProfileInfoKHR h265_prof;
    VkVideoEncodeAV1ProfileInfoKHR av1_prof;
    VkVideoEncodeAV1SessionCreateInfoKHR av1_sci;
    memset(&h264_prof, 0, sizeof(h264_prof));
    memset(&h265_prof, 0, sizeof(h265_prof));
    memset(&av1_prof, 0, sizeof(av1_prof));
    memset(&av1_sci, 0, sizeof(av1_sci));
    VkExtensionProperties std_hdr;
    memset(&std_hdr, 0, sizeof(std_hdr));

    if (cfg.codec == RN_VENC_H264) {
        prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
        h264_prof.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR;
        h264_prof.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_MAIN;
        prof.pNext = &h264_prof;
        snprintf(std_hdr.extensionName, sizeof(std_hdr.extensionName), "%s",
                 VK_STD_VULKAN_VIDEO_CODEC_H264_ENCODE_EXTENSION_NAME);
        std_hdr.specVersion = VK_STD_VULKAN_VIDEO_CODEC_H264_ENCODE_SPEC_VERSION;
    } else if (cfg.codec == RN_VENC_HEVC) {
        prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        h265_prof.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR;
        h265_prof.stdProfileIdc = (cfg.bit_depth == 10u) ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10
                                                         : STD_VIDEO_H265_PROFILE_IDC_MAIN;
        prof.pNext = &h265_prof;
        snprintf(std_hdr.extensionName, sizeof(std_hdr.extensionName), "%s",
                 VK_STD_VULKAN_VIDEO_CODEC_H265_ENCODE_EXTENSION_NAME);
        std_hdr.specVersion = VK_STD_VULKAN_VIDEO_CODEC_H265_ENCODE_SPEC_VERSION;
    } else {
        prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
        av1_prof.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR;
        av1_prof.stdProfile = STD_VIDEO_AV1_PROFILE_MAIN;
        prof.pNext = &av1_prof;
        av1_sci.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_CREATE_INFO_KHR;
        av1_sci.useMaxLevel = VK_TRUE;
        av1_sci.maxLevel = (ctx->av1_max_level != 0 && ctx->av1_max_level < STD_VIDEO_AV1_LEVEL_5_1)
                         ? ctx->av1_max_level : STD_VIDEO_AV1_LEVEL_5_1;
        snprintf(std_hdr.extensionName, sizeof(std_hdr.extensionName), "%s",
                 VK_STD_VULKAN_VIDEO_CODEC_AV1_ENCODE_EXTENSION_NAME);
        std_hdr.specVersion = VK_STD_VULKAN_VIDEO_CODEC_AV1_ENCODE_SPEC_VERSION;
    }

    VkVideoSessionCreateInfoKHR sci;
    memset(&sci, 0, sizeof(sci));
    sci.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR;
    sci.pNext = (cfg.codec == RN_VENC_AV1) ? (const void *)&av1_sci : NULL;
    sci.queueFamilyIndex = ctx->caps.encode_queue_family;
    sci.pVideoProfile = &prof;
    sci.pictureFormat = fmt;
    sci.maxCodedExtent.width = cfg.width;
    sci.maxCodedExtent.height = cfg.height;
    sci.referencePictureFormat = fmt;
    sci.maxDpbSlots = s->dpb_slots;
    sci.maxActiveReferencePictures = 1u;
    sci.pStdHeaderVersion = &std_hdr;

    if (ctx->pfnCreateSession(ctx->device, &sci, NULL, &s->session) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -EIO;
    }

    uint32_t mem_cnt = 0;
    ctx->pfnGetSessionMemReqs(ctx->device, s->session, &mem_cnt, NULL);
    if (mem_cnt > 8u) mem_cnt = 8u;
    if (mem_cnt > 0u) {
        VkVideoSessionMemoryRequirementsKHR reqs[8];
        VkBindVideoSessionMemoryInfoKHR binds[8];
        memset(reqs, 0, sizeof(reqs));
        memset(binds, 0, sizeof(binds));
        for (uint32_t i = 0; i < mem_cnt; i++)
            reqs[i].sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR;
        if (ctx->pfnGetSessionMemReqs(ctx->device, s->session, &mem_cnt, reqs) != VK_SUCCESS) {
            rn_vk_venc_session_destroy(s);
            return -EIO;
        }
        for (uint32_t i = 0; i < mem_cnt; i++) {
            int mt = find_mem_type(&ctx->mem_props, reqs[i].memoryRequirements.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (mt < 0) mt = find_mem_type(&ctx->mem_props, reqs[i].memoryRequirements.memoryTypeBits, 0);
            if (mt < 0) { rn_vk_venc_session_destroy(s); return -ENOMEM; }
            VkMemoryAllocateInfo mai;
            memset(&mai, 0, sizeof(mai));
            mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            mai.allocationSize = reqs[i].memoryRequirements.size;
            mai.memoryTypeIndex = (uint32_t)mt;
            if (ctx->pfnAllocMem(ctx->device, &mai, NULL, &s->session_mems[i]) != VK_SUCCESS) {
                rn_vk_venc_session_destroy(s);
                return -ENOMEM;
            }
            s->session_mem_count = i + 1u;
            binds[i].sType = VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR;
            binds[i].memoryBindIndex = reqs[i].memoryBindIndex;
            binds[i].memory = s->session_mems[i];
            binds[i].memoryOffset = 0;
            binds[i].memorySize = reqs[i].memoryRequirements.size;
        }
        if (ctx->pfnBindSessionMem(ctx->device, s->session, mem_cnt, binds) != VK_SUCCESS) {
            rn_vk_venc_session_destroy(s);
            return -EIO;
        }
    }

    // Create default session parameter sets (H.264 SPS/PPS or HEVC VPS/SPS/PPS).
    VkVideoSessionParametersCreateInfoKHR pci;
    memset(&pci, 0, sizeof(pci));
    pci.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR;
    pci.videoSession = s->session;

    if (cfg.codec == RN_VENC_H264) {
        const uint32_t mb_w = (cfg.width + 15u) / 16u;
        const uint32_t mb_h = (cfg.height + 15u) / 16u;
        StdVideoH264SequenceParameterSet sps;
        StdVideoH264PictureParameterSet pps;
        memset(&sps, 0, sizeof(sps));
        memset(&pps, 0, sizeof(pps));
        sps.profile_idc = STD_VIDEO_H264_PROFILE_IDC_MAIN;
        sps.level_idc = STD_VIDEO_H264_LEVEL_IDC_5_1;
        sps.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
        sps.pic_order_cnt_type = STD_VIDEO_H264_POC_TYPE_0;
        sps.max_num_ref_frames = 1u;
        sps.pic_width_in_mbs_minus1 = mb_w - 1u;
        sps.pic_height_in_map_units_minus1 = mb_h - 1u;
        sps.flags.frame_mbs_only_flag = 1u;
        sps.flags.direct_8x8_inference_flag = 1u;
        if (mb_w * 16u != cfg.width || mb_h * 16u != cfg.height) {
            sps.flags.frame_cropping_flag = 1u;
            sps.frame_crop_right_offset = (mb_w * 16u - cfg.width) / 2u;
            sps.frame_crop_bottom_offset = (mb_h * 16u - cfg.height) / 2u;
        }
        pps.flags.entropy_coding_mode_flag = 1u; // CABAC
        pps.flags.deblocking_filter_control_present_flag = 1u;

        VkVideoEncodeH264SessionParametersAddInfoKHR add_h264;
        VkVideoEncodeH264SessionParametersCreateInfoKHR h264_pci;
        memset(&add_h264, 0, sizeof(add_h264));
        memset(&h264_pci, 0, sizeof(h264_pci));
        add_h264.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR;
        add_h264.stdSPSCount = 1u;
        add_h264.pStdSPSs = &sps;
        add_h264.stdPPSCount = 1u;
        add_h264.pStdPPSs = &pps;
        h264_pci.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR;
        h264_pci.maxStdSPSCount = 1u;
        h264_pci.maxStdPPSCount = 1u;
        h264_pci.pParametersAddInfo = &add_h264;
        pci.pNext = &h264_pci;
        if (ctx->pfnCreateParams(ctx->device, &pci, NULL, &s->params) != VK_SUCCESS) {
            rn_vk_venc_session_destroy(s);
            return -EIO;
        }
        if (ctx->pfnGetEncodedParams) {
            VkVideoEncodeH264SessionParametersGetInfoKHR h264_get;
            memset(&h264_get, 0, sizeof(h264_get));
            h264_get.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR;
            h264_get.writeStdSPS = VK_TRUE;
            h264_get.writeStdPPS = VK_TRUE;
            VkVideoEncodeSessionParametersGetInfoKHR get_info;
            memset(&get_info, 0, sizeof(get_info));
            get_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR;
            get_info.pNext = &h264_get;
            get_info.videoSessionParameters = s->params;
            size_t sz = sizeof(s->headers);
            if (ctx->pfnGetEncodedParams(ctx->device, &get_info, NULL, &sz, s->headers) == VK_SUCCESS)
                s->headers_size = sz;
        }
    } else if (cfg.codec == RN_VENC_HEVC) {
        StdVideoH265ProfileTierLevel ptl;
        StdVideoH265DecPicBufMgr dpb_mgr;
        StdVideoH265VideoParameterSet vps;
        StdVideoH265SequenceParameterSet sps;
        StdVideoH265PictureParameterSet pps;
        memset(&ptl, 0, sizeof(ptl));
        memset(&dpb_mgr, 0, sizeof(dpb_mgr));
        memset(&vps, 0, sizeof(vps));
        memset(&sps, 0, sizeof(sps));
        memset(&pps, 0, sizeof(pps));
        ptl.general_profile_idc = (cfg.bit_depth == 10u) ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10
                                                         : STD_VIDEO_H265_PROFILE_IDC_MAIN;
        ptl.general_level_idc = STD_VIDEO_H265_LEVEL_IDC_5_1;
        dpb_mgr.max_dec_pic_buffering_minus1[0] = 1u;
        vps.pProfileTierLevel = &ptl;
        vps.pDecPicBufMgr = &dpb_mgr;
        sps.chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420;
        sps.pic_width_in_luma_samples = (cfg.width + 15u) & ~15u;
        sps.pic_height_in_luma_samples = (cfg.height + 15u) & ~15u;
        sps.bit_depth_luma_minus8 = (cfg.bit_depth == 10u) ? 2u : 0u;
        sps.bit_depth_chroma_minus8 = sps.bit_depth_luma_minus8;
        sps.log2_max_pic_order_cnt_lsb_minus4 = 4u;
        sps.pProfileTierLevel = &ptl;
        sps.pDecPicBufMgr = &dpb_mgr;
        if (sps.pic_width_in_luma_samples != cfg.width || sps.pic_height_in_luma_samples != cfg.height) {
            sps.flags.conformance_window_flag = 1u;
            sps.conf_win_right_offset = (sps.pic_width_in_luma_samples - cfg.width) / 2u;
            sps.conf_win_bottom_offset = (sps.pic_height_in_luma_samples - cfg.height) / 2u;
        }
        VkVideoEncodeH265SessionParametersAddInfoKHR add_h265;
        VkVideoEncodeH265SessionParametersCreateInfoKHR h265_pci;
        memset(&add_h265, 0, sizeof(add_h265));
        memset(&h265_pci, 0, sizeof(h265_pci));
        add_h265.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR;
        add_h265.stdVPSCount = 1u; add_h265.pStdVPSs = &vps;
        add_h265.stdSPSCount = 1u; add_h265.pStdSPSs = &sps;
        add_h265.stdPPSCount = 1u; add_h265.pStdPPSs = &pps;
        h265_pci.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR;
        h265_pci.maxStdVPSCount = 1u; h265_pci.maxStdSPSCount = 1u; h265_pci.maxStdPPSCount = 1u;
        h265_pci.pParametersAddInfo = &add_h265;
        pci.pNext = &h265_pci;
        if (ctx->pfnCreateParams(ctx->device, &pci, NULL, &s->params) != VK_SUCCESS) {
            rn_vk_venc_session_destroy(s);
            return -EIO;
        }
        if (ctx->pfnGetEncodedParams) {
            VkVideoEncodeH265SessionParametersGetInfoKHR h265_get;
            memset(&h265_get, 0, sizeof(h265_get));
            h265_get.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_GET_INFO_KHR;
            h265_get.writeStdVPS = VK_TRUE;
            h265_get.writeStdSPS = VK_TRUE;
            h265_get.writeStdPPS = VK_TRUE;
            VkVideoEncodeSessionParametersGetInfoKHR get_info;
            memset(&get_info, 0, sizeof(get_info));
            get_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR;
            get_info.pNext = &h265_get;
            get_info.videoSessionParameters = s->params;
            size_t sz = sizeof(s->headers);
            if (ctx->pfnGetEncodedParams(ctx->device, &get_info, NULL, &sz, s->headers) == VK_SUCCESS)
                s->headers_size = sz;
        }
    } else {
        StdVideoAV1ColorConfig color_cfg;
        StdVideoAV1TimingInfo timing_info;
        StdVideoAV1SequenceHeader seq_hdr;
        StdVideoEncodeAV1OperatingPointInfo op_info;
        VkVideoEncodeAV1SessionParametersCreateInfoKHR av1_pci;
        memset(&color_cfg, 0, sizeof(color_cfg));
        memset(&timing_info, 0, sizeof(timing_info));
        memset(&seq_hdr, 0, sizeof(seq_hdr));
        memset(&op_info, 0, sizeof(op_info));
        memset(&av1_pci, 0, sizeof(av1_pci));

        color_cfg.flags.color_description_present_flag = 1u;
        color_cfg.BitDepth = (uint8_t)cfg.bit_depth;
        color_cfg.subsampling_x = 1u;
        color_cfg.subsampling_y = 1u;
        color_cfg.color_primaries = (cfg.bit_depth == 10u) ? STD_VIDEO_AV1_COLOR_PRIMARIES_BT_2020
                                                           : STD_VIDEO_AV1_COLOR_PRIMARIES_BT_709;
        color_cfg.transfer_characteristics = (cfg.bit_depth == 10u) ? STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_BT_2020_10_BIT
                                                                    : STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_BT_709;
        color_cfg.matrix_coefficients = (cfg.bit_depth == 10u) ? STD_VIDEO_AV1_MATRIX_COEFFICIENTS_BT_2020_NCL
                                                               : STD_VIDEO_AV1_MATRIX_COEFFICIENTS_BT_709;
        color_cfg.chroma_sample_position = STD_VIDEO_AV1_CHROMA_SAMPLE_POSITION_UNKNOWN;

        timing_info.flags.equal_picture_interval = 1u;
        timing_info.num_units_in_display_tick = cfg.fps_den;
        timing_info.time_scale = cfg.fps_num;
        timing_info.num_ticks_per_picture_minus_1 = 0u;

        seq_hdr.flags.use_128x128_superblock =
            ((ctx->av1_superblock_sizes & VK_VIDEO_ENCODE_AV1_SUPERBLOCK_SIZE_128_BIT_KHR) &&
             !(ctx->av1_superblock_sizes & VK_VIDEO_ENCODE_AV1_SUPERBLOCK_SIZE_64_BIT_KHR)) ? 1u : 0u;
        seq_hdr.flags.enable_order_hint = 1u;
        seq_hdr.flags.enable_cdef = 1u;
        seq_hdr.flags.timing_info_present_flag = 1u;
        seq_hdr.seq_profile = STD_VIDEO_AV1_PROFILE_MAIN;
        seq_hdr.frame_width_bits_minus_1 = av1_dim_bits_minus_1(cfg.width);
        seq_hdr.frame_height_bits_minus_1 = av1_dim_bits_minus_1(cfg.height);
        seq_hdr.max_frame_width_minus_1 = (uint16_t)(cfg.width - 1u);
        seq_hdr.max_frame_height_minus_1 = (uint16_t)(cfg.height - 1u);
        seq_hdr.order_hint_bits_minus_1 = 6u; // 7-bit order hint (0..127)
        seq_hdr.seq_force_integer_mv = STD_VIDEO_AV1_SELECT_INTEGER_MV;
        seq_hdr.seq_force_screen_content_tools = STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS;
        seq_hdr.pColorConfig = &color_cfg;
        seq_hdr.pTimingInfo = &timing_info;

        op_info.operating_point_idc = 0u;
        op_info.seq_level_idx = (uint8_t)av1_sci.maxLevel;
        op_info.seq_tier = 0u;

        av1_pci.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR;
        av1_pci.pStdSequenceHeader = &seq_hdr;
        av1_pci.stdOperatingPointCount = 1u;
        av1_pci.pStdOperatingPoints = &op_info;
        pci.pNext = &av1_pci;
        if (ctx->pfnCreateParams(ctx->device, &pci, NULL, &s->params) != VK_SUCCESS) {
            rn_vk_venc_session_destroy(s);
            return -EIO;
        }
        if (ctx->pfnGetEncodedParams) {
            VkVideoEncodeSessionParametersGetInfoKHR get_info;
            memset(&get_info, 0, sizeof(get_info));
            get_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR;
            get_info.videoSessionParameters = s->params;
            size_t sz = sizeof(s->headers);
            if (ctx->pfnGetEncodedParams(ctx->device, &get_info, NULL, &sz, s->headers) == VK_SUCCESS)
                s->headers_size = sz;
        }
    }

    // Command pool, command buffer, fence, and encode-feedback query pool.
    VkCommandPoolCreateInfo cpci;
    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = ctx->caps.encode_queue_family;
    if (ctx->pfnCreateCmdPool(ctx->device, &cpci, NULL, &s->enc_pool) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -EIO;
    }
    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = s->enc_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1u;
    if (ctx->pfnAllocCmdBufs(ctx->device, &cbai, &s->enc_cmd) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -EIO;
    }
    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof(fci));
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (ctx->pfnCreateFence(ctx->device, &fci, NULL, &s->fence) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -EIO;
    }

    VkQueryPoolVideoEncodeFeedbackCreateInfoKHR fb_qci;
    memset(&fb_qci, 0, sizeof(fb_qci));
    fb_qci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR;
    fb_qci.pNext = &prof;
    fb_qci.encodeFeedbackFlags = VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR |
                                 VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR;
    VkQueryPoolCreateInfo qpci;
    memset(&qpci, 0, sizeof(qpci));
    qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qpci.pNext = &fb_qci;
    qpci.queryType = VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR;
    qpci.queryCount = 1u;
    if (ctx->pfnCreateQueryPool(ctx->device, &qpci, NULL, &s->query_pool) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -EIO;
    }

    VkVideoProfileListInfoKHR prof_list;
    memset(&prof_list, 0, sizeof(prof_list));
    prof_list.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR;
    prof_list.profileCount = 1u;
    prof_list.pProfiles = &prof;

    const size_t bpp = (cfg.bit_depth == 10u) ? 2u : 1u;
    s->upload_size = ((size_t)cfg.width * cfg.height * 3u / 2u) * bpp;
    s->bs_size = 4u * 1024u * 1024u;
    if (alloc_host_buffer(ctx, s->upload_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, NULL,
                          &s->upload_buf, &s->upload_mem, &s->upload_ptr) != 0 ||
        alloc_host_buffer(ctx, s->bs_size, VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR, &prof_list,
                          &s->bs_buf, &s->bs_mem, &s->bs_ptr) != 0) {
        rn_vk_venc_session_destroy(s);
        return -ENOMEM;
    }

    // Source input image (NV12/P010) and DPB image array.
    VkImageCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.pNext = &prof_list;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent.width = cfg.width;
    ici.extent.height = cfg.height;
    ici.extent.depth = 1u;
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (ctx->pfnCreateImage(ctx->device, &ici, NULL, &s->src_image) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -ENOMEM;
    }
    VkMemoryRequirements ireq;
    ctx->pfnGetImgMemReqs(ctx->device, s->src_image, &ireq);
    int imt = find_mem_type(&ctx->mem_props, ireq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (imt < 0) imt = find_mem_type(&ctx->mem_props, ireq.memoryTypeBits, 0);
    VkMemoryAllocateInfo imai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, ireq.size, (uint32_t)imt };
    if (imt < 0 || ctx->pfnAllocMem(ctx->device, &imai, NULL, &s->src_mem) != VK_SUCCESS ||
        ctx->pfnBindImgMem(ctx->device, s->src_image, s->src_mem, 0) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -ENOMEM;
    }
    VkImageViewCreateInfo ivci;
    memset(&ivci, 0, sizeof(ivci));
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = s->src_image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = fmt;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = 1u;
    ivci.subresourceRange.layerCount = 1u;
    if (ctx->pfnCreateImageView(ctx->device, &ivci, NULL, &s->src_view) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -EIO;
    }

    ici.arrayLayers = s->dpb_slots;
    ici.usage = VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR;
    if (ctx->pfnCreateImage(ctx->device, &ici, NULL, &s->dpb_image) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -ENOMEM;
    }
    ctx->pfnGetImgMemReqs(ctx->device, s->dpb_image, &ireq);
    imt = find_mem_type(&ctx->mem_props, ireq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (imt < 0) imt = find_mem_type(&ctx->mem_props, ireq.memoryTypeBits, 0);
    imai.allocationSize = ireq.size;
    imai.memoryTypeIndex = (uint32_t)imt;
    if (imt < 0 || ctx->pfnAllocMem(ctx->device, &imai, NULL, &s->dpb_mem) != VK_SUCCESS ||
        ctx->pfnBindImgMem(ctx->device, s->dpb_image, s->dpb_mem, 0) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -ENOMEM;
    }
    ivci.image = s->dpb_image;
    for (uint32_t i = 0; i < s->dpb_slots && i < 4u; i++) {
        ivci.subresourceRange.baseArrayLayer = i;
        if (ctx->pfnCreateImageView(ctx->device, &ivci, NULL, &s->dpb_views[i]) != VK_SUCCESS) {
            rn_vk_venc_session_destroy(s);
            return -EIO;
        }
    }

    *out_session = s;
    return 0;
}

void rn_vk_venc_session_destroy(rn_vk_venc_session_t *s) {
    if (!s) return;
    rn_vk_venc_ctx_t *c = s->ctx;
    if (c && c->device) {
        if (c->encode_queue && c->pfnQueueWaitIdle) c->pfnQueueWaitIdle(c->encode_queue);
        for (uint32_t i = 0; i < 4u; i++) {
            if (s->dpb_views[i] && c->pfnDestroyImageView) c->pfnDestroyImageView(c->device, s->dpb_views[i], NULL);
        }
        if (s->dpb_image && c->pfnDestroyImage) c->pfnDestroyImage(c->device, s->dpb_image, NULL);
        if (s->dpb_mem && c->pfnFreeMem) c->pfnFreeMem(c->device, s->dpb_mem, NULL);
        if (s->src_view && c->pfnDestroyImageView) c->pfnDestroyImageView(c->device, s->src_view, NULL);
        if (s->src_image && c->pfnDestroyImage) c->pfnDestroyImage(c->device, s->src_image, NULL);
        if (s->src_mem && c->pfnFreeMem) c->pfnFreeMem(c->device, s->src_mem, NULL);
        if (s->bs_ptr && c->pfnUnmapMem) c->pfnUnmapMem(c->device, s->bs_mem);
        if (s->bs_buf && c->pfnDestroyBuffer) c->pfnDestroyBuffer(c->device, s->bs_buf, NULL);
        if (s->bs_mem && c->pfnFreeMem) c->pfnFreeMem(c->device, s->bs_mem, NULL);
        if (s->upload_ptr && c->pfnUnmapMem) c->pfnUnmapMem(c->device, s->upload_mem);
        if (s->upload_buf && c->pfnDestroyBuffer) c->pfnDestroyBuffer(c->device, s->upload_buf, NULL);
        if (s->upload_mem && c->pfnFreeMem) c->pfnFreeMem(c->device, s->upload_mem, NULL);
        if (s->query_pool && c->pfnDestroyQueryPool) c->pfnDestroyQueryPool(c->device, s->query_pool, NULL);
        if (s->fence && c->pfnDestroyFence) c->pfnDestroyFence(c->device, s->fence, NULL);
        if (s->enc_pool && c->pfnDestroyCmdPool) c->pfnDestroyCmdPool(c->device, s->enc_pool, NULL);
        if (s->params && c->pfnDestroyParams) c->pfnDestroyParams(c->device, s->params, NULL);
        if (s->session && c->pfnDestroySession) c->pfnDestroySession(c->device, s->session, NULL);
        for (uint32_t i = 0; i < s->session_mem_count; i++) {
            if (s->session_mems[i] && c->pfnFreeMem) c->pfnFreeMem(c->device, s->session_mems[i], NULL);
        }
    }
    free(s);
}

int rn_vk_venc_get_headers(rn_vk_venc_session_t *s, uint8_t *dst, size_t dst_cap, size_t *out_size) {
    if (!s || !out_size) return -EINVAL;
    *out_size = s->headers_size;
    if (!s->headers_size) return -ENOENT;
    if (dst) {
        if (dst_cap < s->headers_size) return -ENOSPC;
        memcpy(dst, s->headers, s->headers_size);
    }
    return 0;
}

int rn_vk_venc_encode_frame(rn_vk_venc_session_t *s,
                            const rn_vk_venc_frame_in_t *in_frame,
                            rn_vk_venc_frame_out_t *out_frame) {
    if (!s || !in_frame || !out_frame || !in_frame->y_plane || !in_frame->uv_plane || !out_frame->bitstream)
        return -EINVAL;
    if (in_frame->width != s->cfg.width || in_frame->height != s->cfg.height ||
        in_frame->bit_depth != s->cfg.bit_depth)
        return -EINVAL;

    rn_vk_venc_ctx_t *c = s->ctx;
    const size_t bpp = (s->cfg.bit_depth == 10u) ? 2u : 1u;
    const size_t y_row_bytes = (size_t)s->cfg.width * bpp;
    const size_t uv_h = s->cfg.height / 2u;
    if (in_frame->y_stride < y_row_bytes || in_frame->uv_stride < y_row_bytes) return -EINVAL;   // each row is read whole
    uint8_t *dst_y = (uint8_t *)s->upload_ptr;
    uint8_t *dst_uv = dst_y + y_row_bytes * s->cfg.height;
    for (uint32_t y = 0; y < s->cfg.height; y++)
        memcpy(dst_y + (size_t)y * y_row_bytes, in_frame->y_plane + (size_t)y * in_frame->y_stride, y_row_bytes);
    for (size_t y = 0; y < uv_h; y++)
        memcpy(dst_uv + y * y_row_bytes, in_frame->uv_plane + y * in_frame->uv_stride, y_row_bytes);

    const rn_vk_venc_frame_plan_t plan = rn_vk_venc_gop_next(&s->gop, in_frame->force_keyframe);

    c->pfnResetCmdBuf(s->enc_cmd, 0);
    VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                     VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    if (c->pfnBeginCmdBuf(s->enc_cmd, &cbi) != VK_SUCCESS) return -EIO;

    // Transition src_image UNDEFINED -> TRANSFER_DST, copy Y + UV planes, transition -> VIDEO_ENCODE_SRC.
    VkImageMemoryBarrier bar;
    memset(&bar, 0, sizeof(bar));
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = s->src_image;
    bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bar.subresourceRange.levelCount = 1u;
    bar.subresourceRange.layerCount = 1u;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    c->pfnCmdBarrier(s->enc_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     0, 0, NULL, 0, NULL, 1, &bar);

    VkBufferImageCopy copies[2];
    memset(copies, 0, sizeof(copies));
    copies[0].bufferOffset = 0;
    copies[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    copies[0].imageSubresource.layerCount = 1u;
    copies[0].imageExtent = (VkExtent3D){ s->cfg.width, s->cfg.height, 1u };
    copies[1].bufferOffset = y_row_bytes * s->cfg.height;
    copies[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    copies[1].imageSubresource.layerCount = 1u;
    copies[1].imageExtent = (VkExtent3D){ s->cfg.width / 2u, s->cfg.height / 2u, 1u };
    c->pfnCmdCopyBufToImg(s->enc_cmd, s->upload_buf, s->src_image,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2u, copies);

    bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR;
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_NONE;
    c->pfnCmdBarrier(s->enc_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                     0, 0, NULL, 0, NULL, 1, &bar);

    if (!s->initialized_coding) {
        VkImageMemoryBarrier dpb_bar = bar;
        dpb_bar.image = s->dpb_image;
        dpb_bar.subresourceRange.layerCount = s->dpb_slots;
        dpb_bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        dpb_bar.newLayout = VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR;
        dpb_bar.srcAccessMask = 0;
        dpb_bar.dstAccessMask = 0;
        c->pfnCmdBarrier(s->enc_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &dpb_bar);
    }

    c->pfnCmdResetQueryPool(s->enc_cmd, s->query_pool, 0u, 1u);

    VkVideoPictureResourceInfoKHR setup_pic;
    memset(&setup_pic, 0, sizeof(setup_pic));
    setup_pic.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
    setup_pic.codedExtent = (VkExtent2D){ s->cfg.width, s->cfg.height };
    setup_pic.baseArrayLayer = (uint32_t)plan.setup_slot;
    setup_pic.imageViewBinding = s->dpb_views[plan.setup_slot];

    VkVideoReferenceSlotInfoKHR slots[2];
    memset(slots, 0, sizeof(slots));
    uint32_t slot_count = 0u;
    slots[slot_count].sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
    slots[slot_count].slotIndex = plan.setup_slot;
    slots[slot_count].pPictureResource = &setup_pic;
    slot_count++;

    VkVideoPictureResourceInfoKHR ref_pic;
    memset(&ref_pic, 0, sizeof(ref_pic));
    if (plan.ref_slot >= 0) {
        ref_pic.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
        ref_pic.codedExtent = (VkExtent2D){ s->cfg.width, s->cfg.height };
        ref_pic.baseArrayLayer = (uint32_t)plan.ref_slot;
        ref_pic.imageViewBinding = s->dpb_views[plan.ref_slot];
        slots[slot_count].sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
        slots[slot_count].slotIndex = plan.ref_slot;
        slots[slot_count].pPictureResource = &ref_pic;
        slot_count++;
    }

    VkVideoBeginCodingInfoKHR begin_vid;
    memset(&begin_vid, 0, sizeof(begin_vid));
    begin_vid.sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR;
    begin_vid.videoSession = s->session;
    begin_vid.videoSessionParameters = s->params;
    begin_vid.referenceSlotCount = slot_count;
    begin_vid.pReferenceSlots = slots;
    c->pfnCmdBeginVideo(s->enc_cmd, &begin_vid);

    if (!s->initialized_coding) {
        VkVideoEncodeAV1RateControlLayerInfoKHR av1_rc_layer;
        VkVideoEncodeAV1RateControlInfoKHR av1_rc_info;
        memset(&av1_rc_layer, 0, sizeof(av1_rc_layer));
        memset(&av1_rc_info, 0, sizeof(av1_rc_info));

        VkVideoEncodeRateControlLayerInfoKHR rc_layer;
        memset(&rc_layer, 0, sizeof(rc_layer));
        rc_layer.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_LAYER_INFO_KHR;
        rc_layer.averageBitrate = s->cfg.target_bitrate_bps;
        rc_layer.maxBitrate = s->cfg.max_bitrate_bps;
        rc_layer.frameRateNumerator = s->cfg.fps_num;
        rc_layer.frameRateDenominator = s->cfg.fps_den;

        VkVideoEncodeRateControlInfoKHR rc_info;
        memset(&rc_info, 0, sizeof(rc_info));
        rc_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR;
        rc_info.rateControlMode =
            (s->active_rc == RN_VENC_RC_CBR) ? VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR :
            (s->active_rc == RN_VENC_RC_VBR) ? VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR :
            (s->active_rc == RN_VENC_RC_DISABLED) ? VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR :
            VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
        rc_info.layerCount = (s->active_rc == RN_VENC_RC_CBR || s->active_rc == RN_VENC_RC_VBR) ? 1u : 0u;
        rc_info.pLayers = rc_info.layerCount ? &rc_layer : NULL;
        rc_info.virtualBufferSizeInMs = 1000u;
        rc_info.initialVirtualBufferSizeInMs = 500u;

        if (s->cfg.codec == RN_VENC_AV1) {
            av1_rc_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_INFO_KHR;
            av1_rc_info.flags = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_REGULAR_GOP_BIT_KHR |
                                VK_VIDEO_ENCODE_AV1_RATE_CONTROL_REFERENCE_PATTERN_FLAT_BIT_KHR;
            av1_rc_info.gopFrameCount = s->cfg.gop_length;
            av1_rc_info.keyFramePeriod = s->cfg.gop_length;
            av1_rc_info.consecutiveBipredictiveFrameCount = 0u;
            av1_rc_info.temporalLayerCount = 1u;
            rc_info.pNext = &av1_rc_info;
            if (rc_info.layerCount) {
                av1_rc_layer.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_LAYER_INFO_KHR;
                rc_layer.pNext = &av1_rc_layer;
            }
        }

        VkVideoCodingControlInfoKHR ctl;
        memset(&ctl, 0, sizeof(ctl));
        ctl.sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR;
        ctl.pNext = &rc_info;
        ctl.flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR;
        c->pfnCmdControlVideo(s->enc_cmd, &ctl);
        s->initialized_coding = true;
    }

    VkVideoEncodeInfoKHR enc_info;
    memset(&enc_info, 0, sizeof(enc_info));
    enc_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR;
    enc_info.dstBuffer = s->bs_buf;
    enc_info.dstBufferOffset = 0u;
    enc_info.dstBufferRange = s->bs_size;
    enc_info.srcPictureResource.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
    enc_info.srcPictureResource.codedExtent = (VkExtent2D){ s->cfg.width, s->cfg.height };
    enc_info.srcPictureResource.imageViewBinding = s->src_view;

    VkVideoReferenceSlotInfoKHR setup_slot_info = slots[0];
    VkVideoReferenceSlotInfoKHR ref_slot_info = slots[1];

    // Codec-specific picture/slice info chained onto enc_info.pNext.
    StdVideoEncodeH264ReferenceInfo h264_setup_ref, h264_ref_ref;
    VkVideoEncodeH264DpbSlotInfoKHR h264_setup_dpb, h264_ref_dpb;
    StdVideoEncodeH264SliceHeader h264_slice;
    VkVideoEncodeH264NaluSliceInfoKHR h264_nalu;
    StdVideoEncodeH264PictureInfo h264_pic;
    VkVideoEncodeH264PictureInfoKHR h264_pic_info;

    StdVideoEncodeH265ReferenceInfo h265_setup_ref, h265_ref_ref;
    VkVideoEncodeH265DpbSlotInfoKHR h265_setup_dpb, h265_ref_dpb;
    StdVideoEncodeH265SliceSegmentHeader h265_slice;
    VkVideoEncodeH265NaluSliceSegmentInfoKHR h265_nalu;
    StdVideoEncodeH265PictureInfo h265_pic;
    VkVideoEncodeH265PictureInfoKHR h265_pic_info;

    StdVideoEncodeAV1ReferenceInfo av1_setup_ref, av1_ref_ref;
    VkVideoEncodeAV1DpbSlotInfoKHR av1_setup_dpb, av1_ref_dpb;
    StdVideoAV1TileInfo av1_tile;
    StdVideoAV1Quantization av1_quant;
    StdVideoAV1LoopFilter av1_lf;
    StdVideoAV1CDEF av1_cdef;
    StdVideoAV1LoopRestoration av1_lr;
    StdVideoAV1GlobalMotion av1_gm;
    StdVideoEncodeAV1PictureInfo av1_pic;
    VkVideoEncodeAV1PictureInfoKHR av1_pic_info;

    if (s->cfg.codec == RN_VENC_H264) {
        memset(&h264_setup_ref, 0, sizeof(h264_setup_ref));
        memset(&h264_ref_ref, 0, sizeof(h264_ref_ref));
        memset(&h264_setup_dpb, 0, sizeof(h264_setup_dpb));
        memset(&h264_ref_dpb, 0, sizeof(h264_ref_dpb));
        memset(&h264_slice, 0, sizeof(h264_slice));
        memset(&h264_nalu, 0, sizeof(h264_nalu));
        memset(&h264_pic, 0, sizeof(h264_pic));
        memset(&h264_pic_info, 0, sizeof(h264_pic_info));

        h264_setup_ref.FrameNum = plan.frame_num;
        h264_setup_ref.PicOrderCnt = plan.poc;
        h264_setup_dpb.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR;
        h264_setup_dpb.pStdReferenceInfo = &h264_setup_ref;
        setup_slot_info.pNext = &h264_setup_dpb;

        if (plan.ref_slot >= 0) {
            h264_ref_ref.FrameNum = plan.ref_frame_num;
            h264_ref_ref.PicOrderCnt = plan.ref_poc;
            h264_ref_dpb.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR;
            h264_ref_dpb.pStdReferenceInfo = &h264_ref_ref;
            ref_slot_info.pNext = &h264_ref_dpb;
        }
        h264_slice.slice_type = plan.is_keyframe ? STD_VIDEO_H264_SLICE_TYPE_I : STD_VIDEO_H264_SLICE_TYPE_P;
        h264_nalu.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR;
        h264_nalu.constantQp = s->cfg.constant_qp;
        h264_nalu.pStdSliceHeader = &h264_slice;

        h264_pic.flags.IdrPicFlag = plan.is_keyframe ? 1u : 0u;
        h264_pic.flags.is_reference = 1u;
        h264_pic.primary_pic_type = plan.is_keyframe ? STD_VIDEO_H264_PICTURE_TYPE_IDR : STD_VIDEO_H264_PICTURE_TYPE_P;
        h264_pic.frame_num = plan.frame_num;
        h264_pic.PicOrderCnt = plan.poc;
        h264_pic.idr_pic_id = (uint16_t)plan.idr_pic_id;
        h264_pic_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR;
        h264_pic_info.naluSliceEntryCount = 1u;
        h264_pic_info.pNaluSliceEntries = &h264_nalu;
        h264_pic_info.pStdPictureInfo = &h264_pic;
        enc_info.pNext = &h264_pic_info;
    } else if (s->cfg.codec == RN_VENC_HEVC) {
        memset(&h265_setup_ref, 0, sizeof(h265_setup_ref));
        memset(&h265_ref_ref, 0, sizeof(h265_ref_ref));
        memset(&h265_setup_dpb, 0, sizeof(h265_setup_dpb));
        memset(&h265_ref_dpb, 0, sizeof(h265_ref_dpb));
        memset(&h265_slice, 0, sizeof(h265_slice));
        memset(&h265_nalu, 0, sizeof(h265_nalu));
        memset(&h265_pic, 0, sizeof(h265_pic));
        memset(&h265_pic_info, 0, sizeof(h265_pic_info));

        h265_setup_ref.PicOrderCntVal = plan.poc;
        h265_setup_dpb.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR;
        h265_setup_dpb.pStdReferenceInfo = &h265_setup_ref;
        setup_slot_info.pNext = &h265_setup_dpb;

        if (plan.ref_slot >= 0) {
            h265_ref_ref.PicOrderCntVal = plan.ref_poc;
            h265_ref_dpb.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR;
            h265_ref_dpb.pStdReferenceInfo = &h265_ref_ref;
            ref_slot_info.pNext = &h265_ref_dpb;
        }
        h265_slice.flags.first_slice_segment_in_pic_flag = 1u;
        h265_slice.slice_type = plan.is_keyframe ? STD_VIDEO_H265_SLICE_TYPE_I : STD_VIDEO_H265_SLICE_TYPE_P;
        h265_nalu.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_NALU_SLICE_SEGMENT_INFO_KHR;
        h265_nalu.constantQp = s->cfg.constant_qp;
        h265_nalu.pStdSliceSegmentHeader = &h265_slice;

        h265_pic.flags.is_reference = 1u;
        h265_pic.flags.IrapPicFlag = plan.is_keyframe ? 1u : 0u;
        h265_pic.pic_type = plan.is_keyframe ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
        h265_pic.PicOrderCntVal = plan.poc;
        h265_pic_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR;
        h265_pic_info.naluSliceSegmentEntryCount = 1u;
        h265_pic_info.pNaluSliceSegmentEntries = &h265_nalu;
        h265_pic_info.pStdPictureInfo = &h265_pic;
        enc_info.pNext = &h265_pic_info;
    } else {
        memset(&av1_setup_ref, 0, sizeof(av1_setup_ref));
        memset(&av1_ref_ref, 0, sizeof(av1_ref_ref));
        memset(&av1_setup_dpb, 0, sizeof(av1_setup_dpb));
        memset(&av1_ref_dpb, 0, sizeof(av1_ref_dpb));
        memset(&av1_tile, 0, sizeof(av1_tile));
        memset(&av1_quant, 0, sizeof(av1_quant));
        memset(&av1_lf, 0, sizeof(av1_lf));
        memset(&av1_cdef, 0, sizeof(av1_cdef));
        memset(&av1_lr, 0, sizeof(av1_lr));
        memset(&av1_gm, 0, sizeof(av1_gm));
        memset(&av1_pic, 0, sizeof(av1_pic));
        memset(&av1_pic_info, 0, sizeof(av1_pic_info));

        const uint8_t cur_oh = (uint8_t)(plan.frame_num & 0x7fu);
        const uint32_t q_idx = rn_vk_venc_qp_to_av1_qindex(s->cfg.constant_qp,
                                                           c->av1_min_q_index, c->av1_max_q_index);
        const StdVideoAV1FrameType ftype = plan.is_keyframe ? STD_VIDEO_AV1_FRAME_TYPE_KEY
                                                            : STD_VIDEO_AV1_FRAME_TYPE_INTER;

        av1_setup_ref.frame_type = ftype;
        av1_setup_ref.OrderHint = cur_oh;
        av1_setup_ref.RefFrameId = plan.frame_num;
        av1_setup_dpb.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR;
        av1_setup_dpb.pStdReferenceInfo = &av1_setup_ref;
        setup_slot_info.pNext = &av1_setup_dpb;

        if (plan.ref_slot >= 0) {
            const uint32_t ridx = (uint32_t)plan.ref_slot & 3u;
            av1_ref_ref.frame_type = (plan.ref_frame_num == 0u) ? STD_VIDEO_AV1_FRAME_TYPE_KEY
                                                                : STD_VIDEO_AV1_FRAME_TYPE_INTER;
            av1_ref_ref.OrderHint = s->av1_slot_order_hint[ridx];
            av1_ref_ref.RefFrameId = s->av1_slot_frame_id[ridx];
            av1_ref_dpb.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR;
            av1_ref_dpb.pStdReferenceInfo = &av1_ref_ref;
            ref_slot_info.pNext = &av1_ref_dpb;
        }

        av1_tile.flags.uniform_tile_spacing_flag = 1u;
        av1_tile.TileCols = 1u;
        av1_tile.TileRows = 1u;
        av1_quant.base_q_idx = (uint8_t)q_idx;
        av1_lf.loop_filter_level[0] = 8u;
        av1_lf.loop_filter_level[1] = 8u;
        av1_cdef.cdef_damping_minus_3 = 2u;

        av1_pic.flags.show_frame = 1u;
        av1_pic.flags.showable_frame = 1u;
        av1_pic.flags.reduced_tx_set = 1u;
        av1_pic.frame_type = ftype;
        av1_pic.current_frame_id = plan.frame_num;
        av1_pic.order_hint = cur_oh;
        av1_pic.primary_ref_frame = plan.is_keyframe ? STD_VIDEO_AV1_PRIMARY_REF_NONE : 0u;
        av1_pic.refresh_frame_flags = plan.is_keyframe ? 0xffu : (uint8_t)(1u << (plan.setup_slot & 7));
        av1_pic.render_width_minus_1 = (uint16_t)(s->cfg.width - 1u);
        av1_pic.render_height_minus_1 = (uint16_t)(s->cfg.height - 1u);
        av1_pic.interpolation_filter = STD_VIDEO_AV1_INTERPOLATION_FILTER_EIGHTTAP;
        av1_pic.TxMode = STD_VIDEO_AV1_TX_MODE_SELECT;
        for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++)
            av1_pic.ref_order_hint[i] = (plan.ref_slot >= 0) ? s->av1_slot_order_hint[plan.ref_slot & 3] : 0u;
        for (uint32_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; i++)
            av1_pic.ref_frame_idx[i] = (plan.ref_slot >= 0) ? (int8_t)plan.ref_slot : 0;
        av1_pic.pTileInfo = &av1_tile;
        av1_pic.pQuantization = &av1_quant;
        av1_pic.pLoopFilter = &av1_lf;
        av1_pic.pCDEF = &av1_cdef;
        av1_pic.pLoopRestoration = &av1_lr;
        av1_pic.pGlobalMotion = &av1_gm;

        av1_pic_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR;
        av1_pic_info.predictionMode = plan.is_keyframe
            ? VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR
            : VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR;
        av1_pic_info.rateControlGroup = plan.is_keyframe
            ? VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_INTRA_KHR
            : VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_PREDICTIVE_KHR;
        av1_pic_info.constantQIndex = q_idx;
        av1_pic_info.pStdPictureInfo = &av1_pic;
        for (uint32_t i = 0; i < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR; i++)
            av1_pic_info.referenceNameSlotIndices[i] = -1;
        if (!plan.is_keyframe && plan.ref_slot >= 0)
            av1_pic_info.referenceNameSlotIndices[0] = plan.ref_slot; // LAST_FRAME
        enc_info.pNext = &av1_pic_info;

        s->av1_slot_order_hint[plan.setup_slot & 3] = cur_oh;
        s->av1_slot_frame_id[plan.setup_slot & 3] = plan.frame_num;
    }

    enc_info.pSetupReferenceSlot = &setup_slot_info;
    if (plan.ref_slot >= 0) {
        enc_info.referenceSlotCount = 1u;
        enc_info.pReferenceSlots = &ref_slot_info;
    }

    c->pfnCmdBeginQuery(s->enc_cmd, s->query_pool, 0u, 0u);
    c->pfnCmdEncodeVideo(s->enc_cmd, &enc_info);
    c->pfnCmdEndQuery(s->enc_cmd, s->query_pool, 0u);

    VkVideoEndCodingInfoKHR end_vid = { VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR, NULL, 0u };
    c->pfnCmdEndVideo(s->enc_cmd, &end_vid);
    if (c->pfnEndCmdBuf(s->enc_cmd) != VK_SUCCESS) return -EIO;

    c->pfnResetFences(c->device, 1u, &s->fence);
    VkSubmitInfo sub;
    memset(&sub, 0, sizeof(sub));
    sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    sub.commandBufferCount = 1u;
    sub.pCommandBuffers = &s->enc_cmd;
    if (c->pfnQueueSubmit(c->encode_queue, 1u, &sub, s->fence) != VK_SUCCESS) return -EIO;
    if (c->pfnWaitForFences(c->device, 1u, &s->fence, VK_TRUE, 5000000000ull) != VK_SUCCESS) return -ETIMEDOUT;

    struct { uint32_t offset; uint32_t bytes; uint32_t status; } qres = {0, 0, 0};
    if (c->pfnGetQueryResults(c->device, s->query_pool, 0u, 1u, sizeof(qres), &qres, sizeof(qres),
                              VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_WITH_STATUS_BIT_KHR) != VK_SUCCESS)
        return -EIO;
    if (qres.status == 0u || qres.bytes == 0u || (size_t)qres.offset + qres.bytes > s->bs_size)
        return -EIO;

    size_t total_out = qres.bytes;
    const bool prepend_hdr = plan.is_keyframe && s->headers_size > 0u;
    if (prepend_hdr) total_out += s->headers_size;
    if (total_out > out_frame->bitstream_cap) return -ENOSPC;

    size_t woff = 0;
    if (prepend_hdr) {
        memcpy(out_frame->bitstream, s->headers, s->headers_size);
        woff += s->headers_size;
    }
    memcpy(out_frame->bitstream + woff, (const uint8_t *)s->bs_ptr + qres.offset, qres.bytes);
    out_frame->bitstream_size = total_out;
    out_frame->is_keyframe = plan.is_keyframe;
    out_frame->pts = in_frame->pts;
    out_frame->dts = in_frame->pts;
    return 0;
}
