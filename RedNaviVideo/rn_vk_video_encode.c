// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// RedNaviVideo: Vulkan Video (RADV, VCN 4.0.0 on the RX 7800 XT) hardware encode backend.
// Implements capability probing, GOP/rate-control/DPB planning, Annex-B <-> AVCC/HVCC
// conversion, and VK_KHR_video_encode_{queue,h264,h265,av1} session & frame execution.

#include "rn_vk_video_encode.h"
#include "rn_venc_csc_spv.h"

#include <dlfcn.h>
#include <errno.h>
#include <unistd.h>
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
    if (out.low_latency) {
        out.allow_frame_reordering = false;
        out.max_b_frames = 0u;
    } else if (out.allow_frame_reordering || out.max_b_frames > 0u) {
        out.allow_frame_reordering = true;
        if (out.max_b_frames == 0u) out.max_b_frames = 2u;
        if (out.max_b_frames > 2u) out.max_b_frames = 2u;
    }
    *normalized_out = out;
    return 0;
}

void rn_vk_venc_gop_init_ex(rn_vk_venc_gop_t *gop, uint32_t gop_length,
                            uint32_t max_dpb_slots, uint32_t max_b_frames) {
    if (!gop) return;
    memset(gop, 0, sizeof(*gop));
    gop->gop_length = gop_length ? gop_length : 60u;
    gop->max_dpb_slots = (max_dpb_slots >= 2u && max_dpb_slots <= 16u) ? max_dpb_slots : 2u;
    gop->max_b_frames = (max_b_frames > 2u) ? 2u : max_b_frames;
    if (gop->max_dpb_slots < 3u) gop->max_b_frames = 0u;
    gop->active_ref_slot = -1;
    gop->prev_anchor_slot = -1;
    gop->golden_slot = -1;
    gop->next_setup_slot = 0;
}

void rn_vk_venc_gop_init(rn_vk_venc_gop_t *gop, uint32_t gop_length, uint32_t max_dpb_slots) {
    rn_vk_venc_gop_init_ex(gop, gop_length, max_dpb_slots, 0u);
}

rn_vk_venc_frame_plan_t rn_vk_venc_gop_next(rn_vk_venc_gop_t *gop, bool force_keyframe) {
    rn_vk_venc_frame_plan_t p;
    memset(&p, 0, sizeof(p));
    p.ref_slot = -1;
    p.ref_l1_slot = -1;
    p.golden_slot = -1;
    if (!gop) return p;

    const bool is_idr = force_keyframe || gop->active_ref_slot < 0 ||
                        (gop->gop_length > 0u && (gop->frame_index % gop->gop_length) == 0ull);
    const int32_t prev_slot = gop->active_ref_slot;
    const int32_t prev_poc = gop->poc;
    const uint32_t prev_fnum = gop->frame_num;

    p.display_order = gop->frame_index;
    p.coding_order = gop->coding_index++;
    p.is_reference = true;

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
        gop->prev_anchor_slot = 0;
        gop->prev_anchor_poc = 0;
        gop->prev_anchor_fnum = 0u;
        gop->golden_slot = 0;
        gop->golden_poc = 0;
        gop->golden_fnum = 0u;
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
        if (gop->max_dpb_slots >= 3u && gop->golden_slot >= 0 &&
            gop->golden_slot != prev_slot && gop->golden_slot != p.setup_slot) {
            p.golden_slot = gop->golden_slot;
        }
        gop->prev_anchor_slot = prev_slot;
        gop->prev_anchor_poc = prev_poc;
        gop->prev_anchor_fnum = prev_fnum;
        gop->active_ref_slot = p.setup_slot;
        if (gop->max_dpb_slots >= 3u && gop->golden_slot == 0) {
            // Ping-pong anchor slots across [1 .. max_dpb_slots-1] while retaining slot 0 as GOLDEN.
            int32_t next = p.setup_slot + 1;
            if (next >= (int32_t)gop->max_dpb_slots) next = 1;
            gop->next_setup_slot = next;
        } else {
            gop->next_setup_slot = (p.setup_slot + 1) % (int32_t)gop->max_dpb_slots;
        }
    }
    gop->frame_index++;
    return p;
}

uint32_t rn_vk_venc_gop_plan_minigop(rn_vk_venc_gop_t *gop, uint32_t b_count, bool force_keyframe,
                                     rn_vk_venc_frame_plan_t *plans_out, uint32_t plans_cap) {
    if (!gop || !plans_out || plans_cap == 0u) return 0u;
    const bool is_idr = force_keyframe || gop->active_ref_slot < 0 ||
                        (gop->gop_length > 0u && (gop->frame_index % gop->gop_length) == 0ull);
    if (is_idr || gop->max_b_frames == 0u || b_count == 0u) {
        plans_out[0] = rn_vk_venc_gop_next(gop, is_idr);
        return 1u;
    }
    if (b_count > gop->max_b_frames) b_count = gop->max_b_frames;
    if (1u + b_count > plans_cap) return 0u;

    const int32_t l0_slot = gop->active_ref_slot;
    const int32_t l0_poc = gop->poc;
    const uint32_t l0_fnum = gop->frame_num;

    // Pick anchor setup slot distinct from l0_slot (and distinct from slot 0 GOLDEN when >= 3 slots).
    int32_t anchor_slot = gop->next_setup_slot;
    if (anchor_slot == l0_slot || (gop->max_dpb_slots >= 3u && gop->golden_slot == anchor_slot)) {
        for (int32_t s = 1; s < (int32_t)gop->max_dpb_slots; s++) {
            if (s != l0_slot && s != gop->golden_slot) { anchor_slot = s; break; }
        }
        if (anchor_slot == l0_slot) anchor_slot = (l0_slot + 1) % (int32_t)gop->max_dpb_slots;
    }

    const uint32_t anchor_fnum = (l0_fnum + 1u) & 0xffffu;
    const int32_t anchor_poc = l0_poc + (int32_t)(b_count + 1u) * 2;
    const uint64_t base_disp = gop->frame_index;

    // 1. Trailing anchor P-frame coded first.
    rn_vk_venc_frame_plan_t *ap = &plans_out[0];
    memset(ap, 0, sizeof(*ap));
    ap->frame_type = RN_VENC_FRAME_P;
    ap->is_keyframe = false;
    ap->is_reference = true;
    ap->idr_pic_id = gop->idr_pic_id;
    ap->frame_num = anchor_fnum;
    ap->poc = anchor_poc;
    ap->setup_slot = anchor_slot;
    ap->ref_slot = l0_slot;
    ap->ref_poc = l0_poc;
    ap->ref_frame_num = l0_fnum;
    ap->ref_l1_slot = -1;
    ap->golden_slot = (gop->golden_slot >= 0 && gop->golden_slot != l0_slot && gop->golden_slot != anchor_slot)
                    ? gop->golden_slot : -1;
    ap->display_order = base_disp + b_count;
    ap->coding_order = gop->coding_index++;

    // 2. Non-reference B-frames coded in display order referencing (L0=l0_slot, L1=anchor_slot).
    for (uint32_t i = 0u; i < b_count; i++) {
        rn_vk_venc_frame_plan_t *bp = &plans_out[1u + i];
        memset(bp, 0, sizeof(*bp));
        bp->frame_type = RN_VENC_FRAME_B;
        bp->is_keyframe = false;
        bp->is_reference = false;
        bp->idr_pic_id = gop->idr_pic_id;
        // H.264 spec 7.4.3: non-reference frames carry (prev_ref_frame_num + 1) without advancing it.
        bp->frame_num = (anchor_fnum + 1u) & 0xffffu;
        bp->poc = l0_poc + (int32_t)(i + 1u) * 2;
        bp->setup_slot = -1;
        bp->ref_slot = l0_slot;
        bp->ref_poc = l0_poc;
        bp->ref_frame_num = l0_fnum;
        bp->ref_l1_slot = anchor_slot;
        bp->ref_l1_poc = anchor_poc;
        bp->ref_l1_frame_num = anchor_fnum;
        bp->golden_slot = -1;
        bp->display_order = base_disp + i;
        bp->coding_order = gop->coding_index++;
    }

    gop->prev_anchor_slot = l0_slot;
    gop->prev_anchor_poc = l0_poc;
    gop->prev_anchor_fnum = l0_fnum;
    gop->active_ref_slot = anchor_slot;
    gop->poc = anchor_poc;
    gop->frame_num = anchor_fnum;
    if (gop->max_dpb_slots >= 3u && gop->golden_slot == 0) {
        int32_t next = anchor_slot + 1;
        if (next >= (int32_t)gop->max_dpb_slots) next = 1;
        gop->next_setup_slot = next;
    } else {
        gop->next_setup_slot = (anchor_slot + 1) % (int32_t)gop->max_dpb_slots;
    }
    gop->frame_index += (1u + b_count);
    return 1u + b_count;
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

static bool nalu_is_param_set(rn_vk_venc_codec_t codec, const uint8_t *nalu, size_t len) {
    if (!nalu || !len) return false;
    if (codec == RN_VENC_H264) {
        const uint8_t nt = (uint8_t)(nalu[0] & 0x1fu);
        return nt == 7u || nt == 8u;
    }
    if (codec == RN_VENC_HEVC) {
        const uint8_t nt = (uint8_t)((nalu[0] >> 1) & 0x3fu);
        return nt == 32u || nt == 33u || nt == 34u;
    }
    return false;
}

static int annexb_to_lp_impl(const uint8_t *src, size_t src_size,
                             rn_vk_venc_codec_t codec, bool strip_param_sets,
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
        if (nalu_len > 0 && !(strip_param_sets && nalu_is_param_set(codec, nalu, nalu_len))) {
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

int rn_vk_venc_annexb_to_length_prefixed(const uint8_t *src, size_t src_size,
                                         uint8_t *dst, size_t dst_cap,
                                         uint32_t *nalu_count_out) {
    return annexb_to_lp_impl(src, src_size, RN_VENC_H264, false, dst, dst_cap, nalu_count_out);
}

int rn_vk_venc_annexb_to_length_prefixed_vcl(const uint8_t *src, size_t src_size,
                                             rn_vk_venc_codec_t codec,
                                             uint8_t *dst, size_t dst_cap,
                                             uint32_t *nalu_count_out) {
    return annexb_to_lp_impl(src, src_size, codec, true, dst, dst_cap, nalu_count_out);
}

int rn_vk_venc_extract_param_sets(rn_vk_venc_codec_t codec,
                                  const uint8_t *annexb, size_t annexb_size,
                                  const uint8_t **ptrs_out, size_t *lens_out,
                                  size_t max_sets) {
    if (!annexb || !annexb_size || !ptrs_out || !lens_out || !max_sets) return -EINVAL;
    const uint8_t *end = annexb + annexb_size;
    size_t sc_len = 0;
    const uint8_t *cur = find_start_code(annexb, end, &sc_len);
    size_t count = 0;
    while (cur && count < max_sets) {
        const uint8_t *nalu = cur + sc_len;
        size_t next_sc = 0;
        const uint8_t *next = find_start_code(nalu, end, &next_sc);
        const uint8_t *nalu_end = next ? next : end;
        while (nalu_end > nalu && nalu_end[-1] == 0x00u && next != NULL) nalu_end--;
        const size_t nlen = (size_t)(nalu_end - nalu);
        if (nlen > 0 && nalu_is_param_set(codec, nalu, nlen)) {
            ptrs_out[count] = nalu;
            lens_out[count] = nlen;
            count++;
        }
        cur = next;
        sc_len = next_sc;
    }
    return count ? (int)count : -ENOENT;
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
        while (nalu_end > nalu && nalu_end[-1] == 0x00u && next != NULL) nalu_end--;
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
        while (nalu_end > nalu && nalu_end[-1] == 0x00u && next != NULL) nalu_end--;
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
    hvcc_out[2] = 0x60u; // general_profile_compatibility_flags (Main + Main10)
    hvcc_out[6] = 0x90u; // progressive_source + non_packed + frame_only
    hvcc_out[12] = 153u; // Level 5.1 (5.1 * 30)
    hvcc_out[13] = 0xf0u; // reserved + min_spatial_segmentation_idc=0
    hvcc_out[15] = 0xfcu; // reserved + parallelismType=0
    hvcc_out[16] = 0xfdu; // reserved + chromaFormat=1 (4:2:0)
    hvcc_out[17] = 0xf8u; // reserved + bitDepthLumaMinus8=0
    hvcc_out[18] = 0xf8u; // reserved + bitDepthChromaMinus8=0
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

int rn_vk_venc_build_av1c(const uint8_t *seq_obu, size_t seq_obu_size,
                          uint32_t bit_depth, uint8_t seq_level_idx,
                          uint8_t *av1c_out, size_t av1c_cap) {
    if (!av1c_out) return -EINVAL;
    if (seq_obu_size > 0u && !seq_obu) return -EINVAL;
    if (4u + seq_obu_size > av1c_cap) return -ENOSPC;
    av1c_out[0] = 0x81u; // marker=1, version=1
    av1c_out[1] = (uint8_t)(seq_level_idx & 0x1fu); // seq_profile=0 (Main), seq_level_idx_0
    av1c_out[2] = (uint8_t)(((bit_depth == 10u) ? 0x40u : 0x00u) | 0x0cu); // 4:2:0 subsampling_x/y=1
    av1c_out[3] = 0x00u;
    if (seq_obu_size > 0u) memcpy(av1c_out + 4u, seq_obu, seq_obu_size);
    return (int)(4u + seq_obu_size);
}

// -----------------------------------------------------------------------------
// Vulkan Video Encode runtime context & session execution
// -----------------------------------------------------------------------------

#define RN_VENC_RING_SLOTS 2u
#define RN_VENC_MAX_REORDER 3u
#define RN_VENC_PENDING_CAP 6u

typedef struct {
    bool            ready;
    bool            in_flight;
    VkCommandBuffer tx_cmd;
    VkFence         tx_fence;
    VkSemaphore     tx_done_sem;
    VkCommandBuffer enc_cmd;
    VkFence         enc_fence;
    VkImage         src_image;
    VkImageView     src_view;
    VkDeviceMemory  src_mem;
    VkBuffer        upload_buf;
    VkDeviceMemory  upload_mem;
    void           *upload_ptr;
    VkBuffer        rgb_stage_buf;
    VkDeviceMemory  rgb_stage_mem;
    void           *rgb_stage_ptr;
    size_t          rgb_stage_size;
    VkBuffer        tmp_import_buf;
    VkDeviceMemory  tmp_import_mem;
    VkBuffer        bs_buf;
    VkDeviceMemory  bs_mem;
    void           *bs_ptr;
    VkDescriptorSet csc_dset;
    rn_vk_venc_frame_plan_t plan;
    int64_t         pts;
    int64_t         dts;
} rn_vk_venc_ring_slot_t;

typedef struct {
    uint8_t *yuv_data; // packed img_w x img_h NV12/P010
    int64_t  pts;
} rn_vk_venc_reorder_item_t;

typedef struct {
    rn_vk_venc_frame_plan_t plan;
    uint8_t *yuv_data; // owned buffer (freed after upload)
    int64_t  pts;
    int64_t  dts;
} rn_vk_venc_pending_enc_t;

struct rn_vk_venc_ctx {
    // Set only by rn_vk_venc_open_standalone(): the context then owns the Vulkan device.
    bool owns_vk;
    void *vk_lib;
    PFN_vkDestroyDevice pfnDestroyDevice;
    PFN_vkDestroyInstance pfnDestroyInstance;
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
    PFN_vkCreateSemaphore pfnCreateSemaphore;
    PFN_vkDestroySemaphore pfnDestroySemaphore;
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
    PFN_vkResetQueryPool pfnResetQueryPool;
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
    // Optional GPU compute CSC & zero-copy host-pointer import procs.
    PFN_vkCreateShaderModule pfnCreateShaderModule;
    PFN_vkDestroyShaderModule pfnDestroyShaderModule;
    PFN_vkCreateDescriptorSetLayout pfnCreateDsl;
    PFN_vkDestroyDescriptorSetLayout pfnDestroyDsl;
    PFN_vkCreatePipelineLayout pfnCreatePipeLayout;
    PFN_vkDestroyPipelineLayout pfnDestroyPipeLayout;
    PFN_vkCreateComputePipelines pfnCreateComputePipes;
    PFN_vkDestroyPipeline pfnDestroyPipeline;
    PFN_vkCreateDescriptorPool pfnCreateDescPool;
    PFN_vkDestroyDescriptorPool pfnDestroyDescPool;
    PFN_vkAllocateDescriptorSets pfnAllocDescSets;
    PFN_vkUpdateDescriptorSets pfnUpdateDescSets;
    PFN_vkCmdBindPipeline pfnCmdBindPipeline;
    PFN_vkCmdBindDescriptorSets pfnCmdBindDescSets;
    PFN_vkCmdPushConstants pfnCmdPushConstants;
    PFN_vkCmdDispatch pfnCmdDispatch;
    PFN_vkGetMemoryHostPointerPropertiesEXT pfnGetMemHostPtrProps;
    VkPhysicalDeviceMemoryProperties mem_props;
    VkQueue encode_queue;
    VkQueue transfer_queue;
    bool tx_queue_has_compute;
    rn_vk_venc_caps_t caps;
    uint32_t align_w[RN_VENC_CODEC_COUNT];
    uint32_t align_h[RN_VENC_CODEC_COUNT];
    StdVideoH264LevelIdc h264_max_level;
    StdVideoH265LevelIdc h265_max_level;
    VkVideoEncodeH265CtbSizeFlagsKHR h265_ctb_sizes;
    VkVideoEncodeH265TransformBlockSizeFlagsKHR h265_tb_sizes;
    StdVideoAV1Level av1_max_level;
    VkVideoEncodeAV1SuperblockSizeFlagsKHR av1_superblock_sizes;
    uint32_t av1_min_q_index;
    uint32_t av1_max_q_index;
    VkVideoEncodeAV1StdFlagsKHR av1_std_syntax_flags;
};

struct rn_vk_venc_session {
    rn_vk_venc_ctx_t *ctx;
    rn_vk_venc_config_t cfg;
    VkFormat pic_fmt;
    uint32_t img_w;
    uint32_t img_h;
    uint8_t av1_level_idx;
    bool separate_tx_queue;
    bool dpb_slot_active[4];
    rn_vk_venc_rc_mode_t active_rc;
    bool rc_dirty;
    rn_vk_venc_gop_t gop;
    uint8_t av1_slot_order_hint[4];
    uint32_t av1_slot_frame_id[4];
    VkVideoSessionKHR session;
    VkVideoSessionParametersKHR params;
    VkDeviceMemory session_mems[8];
    uint32_t session_mem_count;
    VkCommandPool tx_pool;
    VkCommandPool enc_pool;
    VkQueryPool query_pool;
    VkImage dpb_image;
    VkImageView dpb_views[4];
    VkDeviceMemory dpb_mem;
    uint32_t dpb_slots;
    size_t upload_size;
    size_t bs_size;
    // GPU compute CSC pipeline state (optional).
    bool csc_ready;
    VkShaderModule csc_shader;
    VkDescriptorSetLayout csc_dsl;
    VkPipelineLayout csc_pipe_layout;
    VkPipeline csc_pipeline;
    VkDescriptorPool csc_desc_pool;
    // Multi-slot ring for pipelined upload/CSC + VCN4 encode.
    rn_vk_venc_ring_slot_t slots[RN_VENC_RING_SLOTS];
    uint32_t ring_submit_idx;
    uint32_t ring_reap_idx;
    uint32_t ring_in_flight;
    // B-frame display-order reorder buffer + coding-order pending queue.
    rn_vk_venc_reorder_item_t reorder_buf[RN_VENC_MAX_REORDER];
    uint32_t reorder_count;
    rn_vk_venc_pending_enc_t pending_q[RN_VENC_PENDING_CAP];
    uint32_t pending_head;
    uint32_t pending_count;
    int64_t pts_ring[16];
    uint64_t input_frame_count;
    uint64_t dts_emit_count;
    bool initialized_coding;
    bool timed_out;
    uint8_t headers[1024];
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
    uint32_t aw = vcaps.pictureAccessGranularity.width ? vcaps.pictureAccessGranularity.width : 1u;
    uint32_t ah = vcaps.pictureAccessGranularity.height ? vcaps.pictureAccessGranularity.height : 1u;
    if (codec == RN_VENC_H264) {
        c->h264_max_level = h264_caps.maxLevelIdc;
    } else if (codec == RN_VENC_HEVC) {
        c->h265_max_level = h265_caps.maxLevelIdc;
        c->h265_ctb_sizes = h265_caps.ctbSizes;
        c->h265_tb_sizes = h265_caps.transformBlockSizes;
    } else if (codec == RN_VENC_AV1) {
        c->av1_max_level = av1_caps.maxLevel;
        c->av1_superblock_sizes = av1_caps.superblockSizes;
        c->av1_min_q_index = av1_caps.minQIndex;
        c->av1_max_q_index = av1_caps.maxQIndex ? av1_caps.maxQIndex : 255u;
        c->av1_std_syntax_flags = av1_caps.stdSyntaxFlags;
        if (av1_caps.codedPictureAlignment.width > aw) aw = av1_caps.codedPictureAlignment.width;
        if (av1_caps.codedPictureAlignment.height > ah) ah = av1_caps.codedPictureAlignment.height;
    }
    c->align_w[codec] = aw;
    c->align_h[codec] = ah;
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

    // Discover a queue family exposing VK_QUEUE_VIDEO_ENCODE_BIT_KHR and check compute capability on tx queue.
    uint32_t qf_count = 0;
    c->pfnGetQueueProps2(c->phys, &qf_count, NULL);
    int enc_qf = -1;
    uint32_t enc_ops = 0;
    uint32_t tx_qf_flags = 0;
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
            if (enc_qf < 0 && (qprops[i].queueFamilyProperties.queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR)) {
                enc_qf = (int)i;
                enc_ops = vprops[i].videoCodecOperations;
            }
        }
        if (shared->tx_queue_family >= 0 && (uint32_t)shared->tx_queue_family < qf_count) {
            tx_qf_flags = qprops[shared->tx_queue_family].queueFamilyProperties.queueFlags;
        } else if (enc_qf >= 0) {
            tx_qf_flags = qprops[enc_qf].queueFamilyProperties.queueFlags;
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
    LOAD_D(pfnCreateSemaphore, vkCreateSemaphore);
    LOAD_D(pfnDestroySemaphore, vkDestroySemaphore);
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
    LOAD_D(pfnResetQueryPool, vkResetQueryPool);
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
    // Optional GPU compute CSC & zero-copy host import entry points.
    LOAD_D(pfnCreateShaderModule, vkCreateShaderModule);
    LOAD_D(pfnDestroyShaderModule, vkDestroyShaderModule);
    LOAD_D(pfnCreateDsl, vkCreateDescriptorSetLayout);
    LOAD_D(pfnDestroyDsl, vkDestroyDescriptorSetLayout);
    LOAD_D(pfnCreatePipeLayout, vkCreatePipelineLayout);
    LOAD_D(pfnDestroyPipeLayout, vkDestroyPipelineLayout);
    LOAD_D(pfnCreateComputePipes, vkCreateComputePipelines);
    LOAD_D(pfnDestroyPipeline, vkDestroyPipeline);
    LOAD_D(pfnCreateDescPool, vkCreateDescriptorPool);
    LOAD_D(pfnDestroyDescPool, vkDestroyDescriptorPool);
    LOAD_D(pfnAllocDescSets, vkAllocateDescriptorSets);
    LOAD_D(pfnUpdateDescSets, vkUpdateDescriptorSets);
    LOAD_D(pfnCmdBindPipeline, vkCmdBindPipeline);
    LOAD_D(pfnCmdBindDescSets, vkCmdBindDescriptorSets);
    LOAD_D(pfnCmdPushConstants, vkCmdPushConstants);
    LOAD_D(pfnCmdDispatch, vkCmdDispatch);
    if (has_ext(shared, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) {
        LOAD_D(pfnGetMemHostPtrProps, vkGetMemoryHostPointerPropertiesEXT);
    }
#undef LOAD_D

    c->caps.has_encode_queue = true;
    c->caps.encode_queue_family = (uint32_t)enc_qf;
    c->caps.transfer_queue_family = (shared->tx_queue_family >= 0)
                                  ? (uint32_t)shared->tx_queue_family : (uint32_t)enc_qf;
    c->tx_queue_has_compute = (tx_qf_flags & VK_QUEUE_COMPUTE_BIT) != 0u;
    if (c->pfnGetDeviceQueue) {
        c->pfnGetDeviceQueue(c->device, c->caps.encode_queue_family, 0, &c->encode_queue);
        c->pfnGetDeviceQueue(c->device, c->caps.transfer_queue_family, 0, &c->transfer_queue);
    }
    c->caps.gpu_csc_supported =
        c->tx_queue_has_compute && c->transfer_queue != VK_NULL_HANDLE &&
        c->pfnCreateShaderModule && c->pfnDestroyShaderModule &&
        c->pfnCreateDsl && c->pfnDestroyDsl &&
        c->pfnCreatePipeLayout && c->pfnDestroyPipeLayout &&
        c->pfnCreateComputePipes && c->pfnDestroyPipeline &&
        c->pfnCreateDescPool && c->pfnDestroyDescPool &&
        c->pfnAllocDescSets && c->pfnUpdateDescSets &&
        c->pfnCmdBindPipeline && c->pfnCmdBindDescSets &&
        c->pfnCmdPushConstants && c->pfnCmdDispatch;
    c->caps.host_import_supported = (c->pfnGetMemHostPtrProps != NULL);

    if ((enc_ops & VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) &&
        has_ext(shared, VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME))
        probe_codec_profile(c, RN_VENC_H264);
    if ((enc_ops & VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) &&
        has_ext(shared, VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME))
        probe_codec_profile(c, RN_VENC_HEVC);
    if ((enc_ops & VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) &&
        has_ext(shared, VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME))
        probe_codec_profile(c, RN_VENC_AV1);

    for (uint32_t i = 0; i < RN_VENC_CODEC_COUNT; i++) {
        if ((c->caps.codecs_mask & (1u << i)) && c->caps.max_dpb_slots[i] >= 3u) {
            c->caps.bframes_supported = true;
            break;
        }
    }

    snprintf(c->caps.status_reason, sizeof(c->caps.status_reason),
             c->caps.codecs_mask ? "VCN 4.0 hardware video encode ready" : "encode queue has no enabled codec extensions");
    if (caps_out) *caps_out = c->caps;
    return c;
}

void rn_vk_venc_close(rn_vk_venc_ctx_t *ctx) {
    if (!ctx) return;
    if (ctx->owns_vk) {
        if (ctx->device && ctx->pfnDestroyDevice) ctx->pfnDestroyDevice(ctx->device, NULL);
        if (ctx->instance && ctx->pfnDestroyInstance) ctx->pfnDestroyInstance(ctx->instance, NULL);
        // The ICD stays loaded on purpose: unloading RADV's dylib is not safe once it has run.
    }
    free(ctx);
}

// Directory next to the loaded image that holds libvulkan_radeon.dylib (same rule as the decode opener).
static void venc_self_vk_dir(char *out, size_t out_cap) {
    out[0] = '\0';
    Dl_info info;
    if (!dladdr((const void *)venc_self_vk_dir, &info) || !info.dli_fname) return;
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", info.dli_fname);
    char *macos = strstr(buf, "/Contents/MacOS/");
    if (macos) {
        *macos = '\0';
        snprintf(out, out_cap, "%s/Contents/Resources/vk", buf);
        return;
    }
    char *slash = strrchr(buf, '/');
    if (slash) {
        *slash = '\0';
        snprintf(out, out_cap, "%s", buf);
    }
}

static bool venc_dev_has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++)
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    return false;
}

// Own instance and device with a VCN encode queue, for processes that have no shared device
// (the shared device of the Metal plug-in does not enable the encode extensions).
rn_vk_venc_ctx_t *rn_vk_venc_open_standalone(const char *vk_dir_override, rn_vk_venc_caps_t *caps_out) {
    if (caps_out) memset(caps_out, 0, sizeof(*caps_out));
    const char *dir = vk_dir_override;
    if (!dir || !dir[0]) dir = getenv("RN_VK_DIR");
    char bundle_vk[1024];
    venc_self_vk_dir(bundle_vk, sizeof(bundle_vk));
    const char *dirs[4];
    int nd = 0;
    if (dir && dir[0]) dirs[nd++] = dir;
    if (bundle_vk[0]) dirs[nd++] = bundle_vk;
    dirs[nd++] = "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk";
    dirs[nd++] = "/Library/Application Support/RedNavi/vk";

    void *lib = NULL;
    for (int i = 0; i < nd && !lib; i++) {
        char path[1100];
        snprintf(path, sizeof(path), "%s/libvulkan_radeon.dylib", dirs[i]);
        if (access(path, R_OK) == 0) lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    }
    if (!lib) {
        if (caps_out) snprintf(caps_out->status_reason, sizeof(caps_out->status_reason),
                               "libvulkan_radeon.dylib not found");
        return NULL;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    typedef VkResult (*neg_fn_t)(uint32_t *);
    neg_fn_t neg = (neg_fn_t)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    uint32_t icd_ver = 5;
    if (neg) neg(&icd_ver);
    PFN_vkCreateInstance create_inst = gipa ? (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance") : NULL;
    if (!create_inst) {
        if (caps_out) snprintf(caps_out->status_reason, sizeof(caps_out->status_reason),
                               "ICD entry points missing");
        return NULL;
    }
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "RedNaviVideoEncode",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    if (create_inst(&ici, NULL, &inst) != VK_SUCCESS) {
        if (caps_out) snprintf(caps_out->status_reason, sizeof(caps_out->status_reason),
                               "vkCreateInstance failed");
        return NULL;
    }
#define LI(var, name) PFN_##name var = (PFN_##name)gipa(inst, #name)
    LI(destroy_inst, vkDestroyInstance);
    LI(enum_pds, vkEnumeratePhysicalDevices);
    LI(get_qf2, vkGetPhysicalDeviceQueueFamilyProperties2);
    LI(get_feat2, vkGetPhysicalDeviceFeatures2);
    LI(enum_dev_ext, vkEnumerateDeviceExtensionProperties);
    LI(create_dev, vkCreateDevice);
    LI(get_dpa, vkGetDeviceProcAddr);
#undef LI
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    uint32_t npd = 1;
    const char *fail = NULL;
    VkDevice dev = VK_NULL_HANDLE;
    static const char *const kWanted[] = {
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME,
        VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
    };
    const char *enabled[sizeof(kWanted) / sizeof(kWanted[0])];
    uint32_t n_enabled = 0;
    int enc_qf = -1, tx_qf = -1;

    if (!destroy_inst || !enum_pds || !get_qf2 || !get_feat2 || !enum_dev_ext || !create_dev || !get_dpa ||
        (enum_pds(inst, &npd, &pd) != VK_SUCCESS && npd == 0) || npd == 0) {
        fail = "no Vulkan physical device";
        goto out_fail;
    }

    uint32_t nq = 0;
    get_qf2(pd, &nq, NULL);
    if (nq > 16u) nq = 16u;
    VkQueueFamilyProperties2 qf2[16];
    VkQueueFamilyVideoPropertiesKHR qfv[16];
    memset(qf2, 0, sizeof(qf2));
    memset(qfv, 0, sizeof(qfv));
    for (uint32_t i = 0; i < nq; i++) {
        qfv[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
        qf2[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
        qf2[i].pNext = &qfv[i];
    }
    get_qf2(pd, &nq, qf2);
    for (uint32_t i = 0; i < nq; i++) {
        VkQueueFlags fl = qf2[i].queueFamilyProperties.queueFlags;
        if (enc_qf < 0 && (fl & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) && qfv[i].videoCodecOperations)
            enc_qf = (int)i;
        if ((fl & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) == (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) {
            if (tx_qf < 0 || !(fl & VK_QUEUE_GRAPHICS_BIT)) tx_qf = (int)i;
        }
    }
    if (enc_qf < 0) {
        fail = "no VK_QUEUE_VIDEO_ENCODE_BIT_KHR queue family in RADV";
        goto out_fail;
    }
    if (tx_qf < 0) tx_qf = enc_qf;

    uint32_t n_ext = 0;
    enum_dev_ext(pd, NULL, &n_ext, NULL);
    VkExtensionProperties *exts = n_ext ? (VkExtensionProperties *)calloc(n_ext, sizeof(*exts)) : NULL;
    if (!exts) { fail = "device extension query failed"; goto out_fail; }
    enum_dev_ext(pd, NULL, &n_ext, exts);
    for (size_t i = 0; i < sizeof(kWanted) / sizeof(kWanted[0]); i++)
        if (venc_dev_has_ext(exts, n_ext, kWanted[i])) enabled[n_enabled++] = kWanted[i];
    const bool has_vm1 = venc_dev_has_ext(exts, n_ext, VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME);
    const bool has_av1 = venc_dev_has_ext(exts, n_ext, VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME);
    free(exts);

    // Enable only the optional features the encode code uses, and only if the driver has them.
    VkPhysicalDeviceVideoMaintenance1FeaturesKHR vm1 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR };
    VkPhysicalDeviceVideoEncodeAV1FeaturesKHR av1f = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_AV1_FEATURES_KHR };
    VkPhysicalDeviceFeatures2 feat = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    void *chain = NULL;
    if (has_vm1) { vm1.pNext = chain; chain = &vm1; }
    if (has_av1) { av1f.pNext = chain; chain = &av1f; }
    feat.pNext = chain;
    get_feat2(pd, &feat);
    // Keep the queried bits for the extension structs; core features stay off.
    memset(&feat.features, 0, sizeof(feat.features));

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qcis[2];
    uint32_t nqc = 0;
    qcis[nqc++] = (VkDeviceQueueCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = (uint32_t)tx_qf, .queueCount = 1, .pQueuePriorities = &prio };
    if (enc_qf != tx_qf)
        qcis[nqc++] = (VkDeviceQueueCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = (uint32_t)enc_qf, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &feat,
        .queueCreateInfoCount = nqc,
        .pQueueCreateInfos = qcis,
        .enabledExtensionCount = n_enabled,
        .ppEnabledExtensionNames = enabled,
    };
    if (create_dev(pd, &dci, NULL, &dev) != VK_SUCCESS) {
        fail = "vkCreateDevice for VCN encode failed";
        goto out_fail;
    }

    rn_vk_video_shared_device_t sh;
    memset(&sh, 0, sizeof(sh));
    sh.instance = inst;
    sh.physical_device = pd;
    sh.device = dev;
    sh.gipa = (void *)gipa;
    sh.tx_queue_family = tx_qf;
    sh.decode_queue_family = -1;
    sh.enabled_dev_extensions = enabled;
    sh.enabled_dev_extension_count = n_enabled;
    rn_vk_venc_ctx_t *c = rn_vk_venc_open_shared(&sh, caps_out);
    if (!c) {
        PFN_vkDestroyDevice dd = (PFN_vkDestroyDevice)get_dpa(dev, "vkDestroyDevice");
        if (dd) dd(dev, NULL);
        destroy_inst(inst, NULL);
        return NULL;
    }
    c->owns_vk = true;
    c->vk_lib = lib;
    c->pfnDestroyDevice = (PFN_vkDestroyDevice)get_dpa(dev, "vkDestroyDevice");
    c->pfnDestroyInstance = destroy_inst;
    return c;

out_fail:
    if (caps_out) snprintf(caps_out->status_reason, sizeof(caps_out->status_reason), "%s", fail);
    if (inst && destroy_inst) destroy_inst(inst, NULL);
    return NULL;
}

const rn_vk_venc_caps_t *rn_vk_venc_caps(const rn_vk_venc_ctx_t *ctx) {
    return ctx ? &ctx->caps : NULL;
}

static int alloc_zeroed_video_mem(rn_vk_venc_ctx_t *c, const VkMemoryRequirements *req,
                                  VkDeviceMemory *mem_out) {
    // Prefer host-visible VRAM (or coherent GTT) so we can zero-initialize VCN session/DPB
    // state on platforms whose VRAM allocator does not zero-fill new allocations.
    int mt = find_mem_type(&c->mem_props, req->memoryTypeBits,
                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) {
        mt = find_mem_type(&c->mem_props, req->memoryTypeBits,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (mt < 0)
        mt = find_mem_type(&c->mem_props, req->memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0)
        mt = find_mem_type(&c->mem_props, req->memoryTypeBits, 0);
    if (mt < 0) return -ENOMEM;

    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof(mai));
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req->size;
    mai.memoryTypeIndex = (uint32_t)mt;
    if (c->pfnAllocMem(c->device, &mai, NULL, mem_out) != VK_SUCCESS) {
        // If visible VRAM is full, fall back to coherent host memory (GTT).
        int gtt_mt = find_mem_type(&c->mem_props, req->memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (gtt_mt < 0 || gtt_mt == mt) return -ENOMEM;
        mt = gtt_mt;
        mai.memoryTypeIndex = (uint32_t)mt;
        if (c->pfnAllocMem(c->device, &mai, NULL, mem_out) != VK_SUCCESS) return -ENOMEM;
    }

    if ((c->mem_props.memoryTypes[mt].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
        c->pfnMapMem && c->pfnUnmapMem) {
        void *p = NULL;
        if (c->pfnMapMem(c->device, *mem_out, 0, req->size, 0, &p) == VK_SUCCESS && p) {
            memset(p, 0, (size_t)req->size);
            c->pfnUnmapMem(c->device, *mem_out);
        }
    }
    return 0;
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

static void fill_video_profile(const rn_vk_venc_session_t *s,
                               VkVideoProfileInfoKHR *prof,
                               VkVideoEncodeH264ProfileInfoKHR *h264_prof,
                               VkVideoEncodeH265ProfileInfoKHR *h265_prof,
                               VkVideoEncodeAV1ProfileInfoKHR *av1_prof) {
    memset(prof, 0, sizeof(*prof));
    memset(h264_prof, 0, sizeof(*h264_prof));
    memset(h265_prof, 0, sizeof(*h265_prof));
    memset(av1_prof, 0, sizeof(*av1_prof));
    prof->sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
    prof->chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    prof->lumaBitDepth = (s->cfg.bit_depth == 10u) ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR
                                                   : VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    prof->chromaBitDepth = prof->lumaBitDepth;
    if (s->cfg.codec == RN_VENC_H264) {
        prof->videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
        h264_prof->sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR;
        h264_prof->stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_MAIN;
        prof->pNext = h264_prof;
    } else if (s->cfg.codec == RN_VENC_HEVC) {
        prof->videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        h265_prof->sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR;
        h265_prof->stdProfileIdc = (s->cfg.bit_depth == 10u) ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10
                                                             : STD_VIDEO_H265_PROFILE_IDC_MAIN;
        prof->pNext = h265_prof;
    } else {
        prof->videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
        av1_prof->sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR;
        av1_prof->stdProfile = STD_VIDEO_AV1_PROFILE_MAIN;
        prof->pNext = av1_prof;
    }
}

static void clear_slot_tmp_import(rn_vk_venc_ctx_t *c, rn_vk_venc_ring_slot_t *slot) {
    if (!c || !c->device || !slot) return;
    if (slot->tmp_import_buf && c->pfnDestroyBuffer) {
        c->pfnDestroyBuffer(c->device, slot->tmp_import_buf, NULL);
        slot->tmp_import_buf = VK_NULL_HANDLE;
    }
    if (slot->tmp_import_mem && c->pfnFreeMem) {
        c->pfnFreeMem(c->device, slot->tmp_import_mem, NULL);
        slot->tmp_import_mem = VK_NULL_HANDLE;
    }
}

static void destroy_ring_slot(rn_vk_venc_ctx_t *c, rn_vk_venc_ring_slot_t *slot) {
    if (!c || !c->device || !slot) return;
    clear_slot_tmp_import(c, slot);
    if (slot->src_view && c->pfnDestroyImageView) c->pfnDestroyImageView(c->device, slot->src_view, NULL);
    if (slot->src_image && c->pfnDestroyImage) c->pfnDestroyImage(c->device, slot->src_image, NULL);
    if (slot->src_mem && c->pfnFreeMem) c->pfnFreeMem(c->device, slot->src_mem, NULL);
    if (slot->bs_ptr && c->pfnUnmapMem) c->pfnUnmapMem(c->device, slot->bs_mem);
    if (slot->bs_buf && c->pfnDestroyBuffer) c->pfnDestroyBuffer(c->device, slot->bs_buf, NULL);
    if (slot->bs_mem && c->pfnFreeMem) c->pfnFreeMem(c->device, slot->bs_mem, NULL);
    if (slot->upload_ptr && c->pfnUnmapMem) c->pfnUnmapMem(c->device, slot->upload_mem);
    if (slot->upload_buf && c->pfnDestroyBuffer) c->pfnDestroyBuffer(c->device, slot->upload_buf, NULL);
    if (slot->upload_mem && c->pfnFreeMem) c->pfnFreeMem(c->device, slot->upload_mem, NULL);
    if (slot->rgb_stage_ptr && c->pfnUnmapMem) c->pfnUnmapMem(c->device, slot->rgb_stage_mem);
    if (slot->rgb_stage_buf && c->pfnDestroyBuffer) c->pfnDestroyBuffer(c->device, slot->rgb_stage_buf, NULL);
    if (slot->rgb_stage_mem && c->pfnFreeMem) c->pfnFreeMem(c->device, slot->rgb_stage_mem, NULL);
    if (slot->tx_done_sem && c->pfnDestroySemaphore) c->pfnDestroySemaphore(c->device, slot->tx_done_sem, NULL);
    if (slot->tx_fence && c->pfnDestroyFence) c->pfnDestroyFence(c->device, slot->tx_fence, NULL);
    if (slot->enc_fence && c->pfnDestroyFence) c->pfnDestroyFence(c->device, slot->enc_fence, NULL);
    memset(slot, 0, sizeof(*slot));
}

static void init_csc_pipeline(rn_vk_venc_session_t *s) {
    rn_vk_venc_ctx_t *c = s->ctx;
    if (!c->caps.gpu_csc_supported || (s->img_w & 3u) != 0u || (s->img_h & 1u) != 0u) return;

    VkShaderModuleCreateInfo smci;
    memset(&smci, 0, sizeof(smci));
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = sizeof(rn_venc_rgb_to_yuv_spv);
    smci.pCode = rn_venc_rgb_to_yuv_spv;
    if (c->pfnCreateShaderModule(c->device, &smci, NULL, &s->csc_shader) != VK_SUCCESS) return;

    VkDescriptorSetLayoutBinding bindings[2];
    memset(bindings, 0, sizeof(bindings));
    bindings[0].binding = 0u;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[0].descriptorCount = 1u;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1u;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[1].descriptorCount = 1u;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dslci;
    memset(&dslci, 0, sizeof(dslci));
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = 2u;
    dslci.pBindings = bindings;
    if (c->pfnCreateDsl(c->device, &dslci, NULL, &s->csc_dsl) != VK_SUCCESS) goto fail;

    VkPushConstantRange pcr;
    memset(&pcr, 0, sizeof(pcr));
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0u;
    pcr.size = 24u;
    VkPipelineLayoutCreateInfo plci;
    memset(&plci, 0, sizeof(plci));
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1u;
    plci.pSetLayouts = &s->csc_dsl;
    plci.pushConstantRangeCount = 1u;
    plci.pPushConstantRanges = &pcr;
    if (c->pfnCreatePipeLayout(c->device, &plci, NULL, &s->csc_pipe_layout) != VK_SUCCESS) goto fail;

    VkComputePipelineCreateInfo cpci;
    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = s->csc_shader;
    cpci.stage.pName = "main";
    cpci.layout = s->csc_pipe_layout;
    if (c->pfnCreateComputePipes(c->device, VK_NULL_HANDLE, 1u, &cpci, NULL, &s->csc_pipeline) != VK_SUCCESS) goto fail;

    VkDescriptorPoolSize pool_sz = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, RN_VENC_RING_SLOTS * 2u };
    VkDescriptorPoolCreateInfo dpci;
    memset(&dpci, 0, sizeof(dpci));
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = RN_VENC_RING_SLOTS;
    dpci.poolSizeCount = 1u;
    dpci.pPoolSizes = &pool_sz;
    if (c->pfnCreateDescPool(c->device, &dpci, NULL, &s->csc_desc_pool) != VK_SUCCESS) goto fail;

    s->csc_ready = true;
    return;

fail:
    if (s->csc_desc_pool) { c->pfnDestroyDescPool(c->device, s->csc_desc_pool, NULL); s->csc_desc_pool = VK_NULL_HANDLE; }
    if (s->csc_pipeline) { c->pfnDestroyPipeline(c->device, s->csc_pipeline, NULL); s->csc_pipeline = VK_NULL_HANDLE; }
    if (s->csc_pipe_layout) { c->pfnDestroyPipeLayout(c->device, s->csc_pipe_layout, NULL); s->csc_pipe_layout = VK_NULL_HANDLE; }
    if (s->csc_dsl) { c->pfnDestroyDsl(c->device, s->csc_dsl, NULL); s->csc_dsl = VK_NULL_HANDLE; }
    if (s->csc_shader) { c->pfnDestroyShaderModule(c->device, s->csc_shader, NULL); s->csc_shader = VK_NULL_HANDLE; }
}

static int ensure_ring_slot(rn_vk_venc_session_t *s, uint32_t idx) {
    if (idx >= RN_VENC_RING_SLOTS) return -EINVAL;
    rn_vk_venc_ring_slot_t *slot = &s->slots[idx];
    if (slot->ready) return 0;

    rn_vk_venc_ctx_t *ctx = s->ctx;
    VkVideoProfileInfoKHR prof;
    VkVideoEncodeH264ProfileInfoKHR h264_prof;
    VkVideoEncodeH265ProfileInfoKHR h265_prof;
    VkVideoEncodeAV1ProfileInfoKHR av1_prof;
    fill_video_profile(s, &prof, &h264_prof, &h265_prof, &av1_prof);
    VkVideoProfileListInfoKHR prof_list = { VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, NULL, 1u, &prof };

    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = s->enc_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1u;
    if (ctx->pfnAllocCmdBufs(ctx->device, &cbai, &slot->enc_cmd) != VK_SUCCESS) goto fail;

    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof(fci));
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (ctx->pfnCreateFence(ctx->device, &fci, NULL, &slot->enc_fence) != VK_SUCCESS) goto fail;

    if (s->separate_tx_queue) {
        cbai.commandPool = s->tx_pool;
        if (ctx->pfnAllocCmdBufs(ctx->device, &cbai, &slot->tx_cmd) != VK_SUCCESS ||
            ctx->pfnCreateFence(ctx->device, &fci, NULL, &slot->tx_fence) != VK_SUCCESS)
            goto fail;
        if (ctx->pfnCreateSemaphore) {
            VkSemaphoreCreateInfo smci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, NULL, 0u };
            (void)ctx->pfnCreateSemaphore(ctx->device, &smci, NULL, &slot->tx_done_sem);
        }
    }

    const VkBufferUsageFlags upload_usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                            (s->csc_ready ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0u);
    if (alloc_host_buffer(ctx, s->upload_size, upload_usage, NULL,
                          &slot->upload_buf, &slot->upload_mem, &slot->upload_ptr) != 0 ||
        alloc_host_buffer(ctx, s->bs_size, VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR, &prof_list,
                          &slot->bs_buf, &slot->bs_mem, &slot->bs_ptr) != 0)
        goto fail;

    if (s->csc_ready) {
        VkDescriptorSetAllocateInfo dsai;
        memset(&dsai, 0, sizeof(dsai));
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = s->csc_desc_pool;
        dsai.descriptorSetCount = 1u;
        dsai.pSetLayouts = &s->csc_dsl;
        if (ctx->pfnAllocDescSets(ctx->device, &dsai, &slot->csc_dset) != VK_SUCCESS)
            slot->csc_dset = VK_NULL_HANDLE;
    }

    uint32_t src_qfs[2] = { ctx->caps.transfer_queue_family, ctx->caps.encode_queue_family };
    VkImageCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.pNext = &prof_list;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = s->pic_fmt;
    ici.extent.width = s->img_w;
    ici.extent.height = s->img_h;
    ici.extent.depth = 1u;
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
    if (s->separate_tx_queue) {
        ici.sharingMode = VK_SHARING_MODE_CONCURRENT;
        ici.queueFamilyIndexCount = 2u;
        ici.pQueueFamilyIndices = src_qfs;
    } else {
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (ctx->pfnCreateImage(ctx->device, &ici, NULL, &slot->src_image) != VK_SUCCESS) goto fail;

    VkMemoryRequirements ireq;
    ctx->pfnGetImgMemReqs(ctx->device, slot->src_image, &ireq);
    int imt = find_mem_type(&ctx->mem_props, ireq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (imt < 0) imt = find_mem_type(&ctx->mem_props, ireq.memoryTypeBits, 0);
    VkMemoryAllocateInfo imai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, ireq.size, (uint32_t)imt };
    if (imt < 0 || ctx->pfnAllocMem(ctx->device, &imai, NULL, &slot->src_mem) != VK_SUCCESS ||
        ctx->pfnBindImgMem(ctx->device, slot->src_image, slot->src_mem, 0) != VK_SUCCESS)
        goto fail;

    VkImageViewCreateInfo ivci;
    memset(&ivci, 0, sizeof(ivci));
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = slot->src_image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = s->pic_fmt;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = 1u;
    ivci.subresourceRange.layerCount = 1u;
    if (ctx->pfnCreateImageView(ctx->device, &ivci, NULL, &slot->src_view) != VK_SUCCESS) goto fail;

    slot->ready = true;
    return 0;

fail:
    destroy_ring_slot(ctx, slot);
    return -ENOMEM;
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
    const bool want_bframes = (cfg.max_b_frames > 0u && ctx->caps.max_dpb_slots[cfg.codec] >= 3u);
    if (!want_bframes) {
        s->cfg.max_b_frames = 0u;
        s->cfg.allow_frame_reordering = false;
        s->dpb_slots = (ctx->caps.max_dpb_slots[cfg.codec] >= 2u) ? 2u : 1u;
    } else {
        s->dpb_slots = (ctx->caps.max_dpb_slots[cfg.codec] >= 4u) ? 4u : 3u;
    }
    rn_vk_venc_gop_init_ex(&s->gop, cfg.gop_length, s->dpb_slots, s->cfg.max_b_frames);

    const VkFormat fmt = (cfg.bit_depth == 10u)
                       ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
                       : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    s->pic_fmt = fmt;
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
        const StdVideoAV1Level want_level = (cfg.width > 4096u || cfg.height > 2160u)
                                          ? STD_VIDEO_AV1_LEVEL_6_1 : STD_VIDEO_AV1_LEVEL_5_1;
        av1_sci.maxLevel = (ctx->av1_max_level != 0 && ctx->av1_max_level < want_level)
                         ? ctx->av1_max_level : want_level;
        s->av1_level_idx = (uint8_t)av1_sci.maxLevel;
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
    sci.maxActiveReferencePictures = want_bframes ? 2u : 1u;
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
            if (alloc_zeroed_video_mem(ctx, &reqs[i].memoryRequirements, &s->session_mems[i]) != 0) {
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
        StdVideoH264SequenceParameterSetVui vui;
        StdVideoH264SequenceParameterSet sps;
        StdVideoH264PictureParameterSet pps;
        memset(&vui, 0, sizeof(vui));
        memset(&sps, 0, sizeof(sps));
        memset(&pps, 0, sizeof(pps));
        vui.flags.video_signal_type_present_flag = 1u;
        vui.flags.color_description_present_flag = 1u;
        vui.flags.bitstream_restriction_flag = 1u;
        vui.video_format = 5u; // Unspecified
        vui.colour_primaries = 1u; // BT.709
        vui.transfer_characteristics = 1u; // BT.709
        vui.matrix_coefficients = 1u; // BT.709
        vui.max_num_reorder_frames = s->cfg.max_b_frames;
        vui.max_dec_frame_buffering = s->cfg.max_b_frames ? (s->cfg.max_b_frames + 2u) : 1u;
        sps.profile_idc = STD_VIDEO_H264_PROFILE_IDC_MAIN;
        sps.level_idc = (ctx->h264_max_level != 0 && ctx->h264_max_level < STD_VIDEO_H264_LEVEL_IDC_5_1)
                      ? ctx->h264_max_level : STD_VIDEO_H264_LEVEL_IDC_5_1;
        sps.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
        sps.log2_max_frame_num_minus4 = 4u;        // MaxFrameNum = 256
        sps.pic_order_cnt_type = STD_VIDEO_H264_POC_TYPE_0;
        sps.log2_max_pic_order_cnt_lsb_minus4 = 4u; // MaxPicOrderCntLsb = 256
        sps.max_num_ref_frames = s->cfg.max_b_frames ? 2u : 1u;
        sps.pic_width_in_mbs_minus1 = mb_w - 1u;
        sps.pic_height_in_map_units_minus1 = mb_h - 1u;
        sps.flags.frame_mbs_only_flag = 1u;
        sps.flags.direct_8x8_inference_flag = 1u;
        sps.flags.vui_parameters_present_flag = 1u;
        sps.pSequenceParameterSetVui = &vui;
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
        ptl.flags.general_progressive_source_flag = 1u;
        ptl.flags.general_frame_only_constraint_flag = 1u;
        ptl.general_profile_idc = (cfg.bit_depth == 10u) ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10
                                                         : STD_VIDEO_H265_PROFILE_IDC_MAIN;
        const StdVideoH265LevelIdc want_h265_lvl = (cfg.width > 4096u || cfg.height > 2160u)
                                                 ? STD_VIDEO_H265_LEVEL_IDC_6_1 : STD_VIDEO_H265_LEVEL_IDC_5_1;
        ptl.general_level_idc = (ctx->h265_max_level != 0 && ctx->h265_max_level < want_h265_lvl)
                              ? ctx->h265_max_level : want_h265_lvl;
        dpb_mgr.max_dec_pic_buffering_minus1[0] = (uint8_t)(s->cfg.max_b_frames ? (s->cfg.max_b_frames + 1u) : 1u);
        dpb_mgr.max_num_reorder_pics[0] = (uint8_t)s->cfg.max_b_frames;
        dpb_mgr.max_latency_increase_plus1[0] = 0u;
        vps.flags.vps_temporal_id_nesting_flag = 1u;
        vps.flags.vps_sub_layer_ordering_info_present_flag = 1u;
        vps.pProfileTierLevel = &ptl;
        vps.pDecPicBufMgr = &dpb_mgr;

        // VCN 4.0 HEVC requires CTB size matching hardware ctbSizes (64x64 -> diff=3)
        // and transform block sizes matching hardware transformBlockSizes (4..32 -> diff=3).
        uint8_t ctb_diff = 3u;
        if (ctx->h265_ctb_sizes) {
            if (ctx->h265_ctb_sizes & VK_VIDEO_ENCODE_H265_CTB_SIZE_64_BIT_KHR) ctb_diff = 3u;
            else if (ctx->h265_ctb_sizes & VK_VIDEO_ENCODE_H265_CTB_SIZE_32_BIT_KHR) ctb_diff = 2u;
            else ctb_diff = 1u;
        }
        uint8_t tb_diff = 3u;
        if (ctx->h265_tb_sizes) {
            if (ctx->h265_tb_sizes & VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_32_BIT_KHR) tb_diff = 3u;
            else if (ctx->h265_tb_sizes & VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_16_BIT_KHR) tb_diff = 2u;
            else if (ctx->h265_tb_sizes & VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_8_BIT_KHR) tb_diff = 1u;
            else tb_diff = 0u;
        }
        sps.flags.sps_temporal_id_nesting_flag = 1u;
        sps.flags.sps_sub_layer_ordering_info_present_flag = 1u;
        sps.chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420;
        sps.pic_width_in_luma_samples = (cfg.width + 15u) & ~15u;
        sps.pic_height_in_luma_samples = (cfg.height + 15u) & ~15u;
        sps.bit_depth_luma_minus8 = (cfg.bit_depth == 10u) ? 2u : 0u;
        sps.bit_depth_chroma_minus8 = sps.bit_depth_luma_minus8;
        sps.log2_max_pic_order_cnt_lsb_minus4 = 4u; // MaxPicOrderCntLsb = 256
        sps.log2_min_luma_coding_block_size_minus3 = 0u; // MinCb = 8
        sps.log2_diff_max_min_luma_coding_block_size = ctb_diff;
        sps.log2_min_luma_transform_block_size_minus2 = 0u; // MinTB = 4
        sps.log2_diff_max_min_luma_transform_block_size = tb_diff;
        // VCN 4.0 hardware encodes transform trees up to depth (ctb_diff + 1) (= 4 for 64x64 CTB, 4x4 MinTB).
        sps.max_transform_hierarchy_depth_inter = (uint8_t)(ctb_diff + 1u);
        sps.max_transform_hierarchy_depth_intra = (uint8_t)(ctb_diff + 1u);
        sps.pProfileTierLevel = &ptl;
        sps.pDecPicBufMgr = &dpb_mgr;
        if (sps.pic_width_in_luma_samples != cfg.width || sps.pic_height_in_luma_samples != cfg.height) {
            sps.flags.conformance_window_flag = 1u;
            sps.conf_win_right_offset = (sps.pic_width_in_luma_samples - cfg.width) / 2u;
            sps.conf_win_bottom_offset = (sps.pic_height_in_luma_samples - cfg.height) / 2u;
        }
        pps.flags.cu_qp_delta_enabled_flag = 1u;
        pps.flags.deblocking_filter_control_present_flag = 1u;
        pps.flags.pps_loop_filter_across_slices_enabled_flag = 1u;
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

    // Command pools, query pool, CSC pipeline, ring slot 0, and DPB image array.
    s->separate_tx_queue = (ctx->caps.transfer_queue_family != ctx->caps.encode_queue_family &&
                            ctx->transfer_queue != VK_NULL_HANDLE);
    VkCommandPoolCreateInfo cpci;
    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = ctx->caps.encode_queue_family;
    if (ctx->pfnCreateCmdPool(ctx->device, &cpci, NULL, &s->enc_pool) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -EIO;
    }
    if (s->separate_tx_queue) {
        cpci.queueFamilyIndex = ctx->caps.transfer_queue_family;
        if (ctx->pfnCreateCmdPool(ctx->device, &cpci, NULL, &s->tx_pool) != VK_SUCCESS) {
            rn_vk_venc_session_destroy(s);
            return -EIO;
        }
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
    qpci.queryCount = RN_VENC_RING_SLOTS;
    if (ctx->pfnCreateQueryPool(ctx->device, &qpci, NULL, &s->query_pool) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -EIO;
    }

    VkVideoProfileListInfoKHR prof_list;
    memset(&prof_list, 0, sizeof(prof_list));
    prof_list.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR;
    prof_list.profileCount = 1u;
    prof_list.pProfiles = &prof;

    const uint32_t aw = ctx->align_w[cfg.codec] ? ctx->align_w[cfg.codec] : 1u;
    const uint32_t ah = ctx->align_h[cfg.codec] ? ctx->align_h[cfg.codec] : 1u;
    s->img_w = ((cfg.width + aw - 1u) / aw) * aw;
    s->img_h = ((cfg.height + ah - 1u) / ah) * ah;
    if (s->img_w & 1u) s->img_w++;
    if (s->img_h & 1u) s->img_h++;
    if (ctx->caps.gpu_csc_supported && (s->img_w & 3u) != 0u)
        s->img_w = (s->img_w + 3u) & ~3u;

    const size_t bpp = (cfg.bit_depth == 10u) ? 2u : 1u;
    s->upload_size = ((size_t)s->img_w * s->img_h * 3u / 2u) * bpp;
    s->bs_size = ((uint64_t)cfg.width * (uint64_t)cfg.height > 2560ull * 1440ull)
               ? (8u * 1024u * 1024u) : (4u * 1024u * 1024u);

    init_csc_pipeline(s);
    if (ensure_ring_slot(s, 0u) != 0) {
        rn_vk_venc_session_destroy(s);
        return -ENOMEM;
    }

    // DPB image array.
    VkImageCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.pNext = &prof_list;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent.width = s->img_w;
    ici.extent.height = s->img_h;
    ici.extent.depth = 1u;
    ici.mipLevels = 1u;
    ici.arrayLayers = s->dpb_slots;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (ctx->pfnCreateImage(ctx->device, &ici, NULL, &s->dpb_image) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -ENOMEM;
    }
    VkMemoryRequirements ireq;
    ctx->pfnGetImgMemReqs(ctx->device, s->dpb_image, &ireq);
    if (alloc_zeroed_video_mem(ctx, &ireq, &s->dpb_mem) != 0 ||
        ctx->pfnBindImgMem(ctx->device, s->dpb_image, s->dpb_mem, 0) != VK_SUCCESS) {
        rn_vk_venc_session_destroy(s);
        return -ENOMEM;
    }
    VkImageViewCreateInfo ivci;
    memset(&ivci, 0, sizeof(ivci));
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = s->dpb_image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = fmt;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = 1u;
    ivci.subresourceRange.layerCount = 1u;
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
    for (uint32_t i = 0; i < RN_VENC_MAX_REORDER; i++) {
        free(s->reorder_buf[i].yuv_data);
        s->reorder_buf[i].yuv_data = NULL;
    }
    for (uint32_t i = 0; i < RN_VENC_PENDING_CAP; i++) {
        free(s->pending_q[i].yuv_data);
        s->pending_q[i].yuv_data = NULL;
    }
    if (c && c->device) {
        if (!s->timed_out) {
            if (s->separate_tx_queue && c->transfer_queue && c->pfnQueueWaitIdle)
                c->pfnQueueWaitIdle(c->transfer_queue);
            if (c->encode_queue && c->pfnQueueWaitIdle)
                c->pfnQueueWaitIdle(c->encode_queue);
        }
        for (uint32_t i = 0; i < RN_VENC_RING_SLOTS; i++)
            destroy_ring_slot(c, &s->slots[i]);
        if (s->csc_desc_pool && c->pfnDestroyDescPool) c->pfnDestroyDescPool(c->device, s->csc_desc_pool, NULL);
        if (s->csc_pipeline && c->pfnDestroyPipeline) c->pfnDestroyPipeline(c->device, s->csc_pipeline, NULL);
        if (s->csc_pipe_layout && c->pfnDestroyPipeLayout) c->pfnDestroyPipeLayout(c->device, s->csc_pipe_layout, NULL);
        if (s->csc_dsl && c->pfnDestroyDsl) c->pfnDestroyDsl(c->device, s->csc_dsl, NULL);
        if (s->csc_shader && c->pfnDestroyShaderModule) c->pfnDestroyShaderModule(c->device, s->csc_shader, NULL);
        for (uint32_t i = 0; i < 4u; i++) {
            if (s->dpb_views[i] && c->pfnDestroyImageView) c->pfnDestroyImageView(c->device, s->dpb_views[i], NULL);
        }
        if (s->dpb_image && c->pfnDestroyImage) c->pfnDestroyImage(c->device, s->dpb_image, NULL);
        if (s->dpb_mem && c->pfnFreeMem) c->pfnFreeMem(c->device, s->dpb_mem, NULL);
        if (s->query_pool && c->pfnDestroyQueryPool) c->pfnDestroyQueryPool(c->device, s->query_pool, NULL);
        if (s->tx_pool && c->pfnDestroyCmdPool) c->pfnDestroyCmdPool(c->device, s->tx_pool, NULL);
        if (s->enc_pool && c->pfnDestroyCmdPool) c->pfnDestroyCmdPool(c->device, s->enc_pool, NULL);
        if (s->params && c->pfnDestroyParams) c->pfnDestroyParams(c->device, s->params, NULL);
        if (s->session && c->pfnDestroySession) c->pfnDestroySession(c->device, s->session, NULL);
        for (uint32_t i = 0; i < s->session_mem_count; i++) {
            if (s->session_mems[i] && c->pfnFreeMem) c->pfnFreeMem(c->device, s->session_mems[i], NULL);
        }
    }
    free(s);
}

bool rn_vk_venc_session_uses_gpu_csc(const rn_vk_venc_session_t *s) {
    return s && s->csc_ready;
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

uint8_t rn_vk_venc_session_av1_level(const rn_vk_venc_session_t *s) {
    return (s && s->av1_level_idx) ? s->av1_level_idx : (uint8_t)STD_VIDEO_AV1_LEVEL_5_1;
}

int rn_vk_venc_update_rate_control(rn_vk_venc_session_t *s,
                                   uint64_t target_bitrate_bps,
                                   uint64_t max_bitrate_bps,
                                   uint32_t fps_num,
                                   uint32_t fps_den,
                                   uint32_t gop_length) {
    if (!s) return -EINVAL;
    bool changed = false;
    if (target_bitrate_bps > 0ull && target_bitrate_bps != s->cfg.target_bitrate_bps) {
        s->cfg.target_bitrate_bps = target_bitrate_bps;
        if (s->cfg.max_bitrate_bps < target_bitrate_bps)
            s->cfg.max_bitrate_bps = (target_bitrate_bps * 3ull) / 2ull;
        changed = true;
    }
    if (max_bitrate_bps > 0ull) {
        if (max_bitrate_bps < s->cfg.target_bitrate_bps)
            max_bitrate_bps = s->cfg.target_bitrate_bps;
        if (max_bitrate_bps != s->cfg.max_bitrate_bps) {
            s->cfg.max_bitrate_bps = max_bitrate_bps;
            changed = true;
        }
    }
    if (fps_num > 0u) {
        const uint32_t den = fps_den ? fps_den : 1u;
        if (fps_num != s->cfg.fps_num || den != s->cfg.fps_den) {
            s->cfg.fps_num = fps_num;
            s->cfg.fps_den = den;
            changed = true;
        }
    }
    if (gop_length > 0u && gop_length != s->cfg.gop_length) {
        s->cfg.gop_length = gop_length;
        s->gop.gop_length = gop_length;
        changed = true;
    }
    if (changed) s->rc_dirty = true;
    return 0;
}

static bool nv12_input_strides_ok(const rn_vk_venc_session_t *s, const rn_vk_venc_frame_in_t *f) {
    // Each row copy reads width * bytes-per-sample bytes; a shorter stride would read past the row.
    const size_t row_bytes = (size_t)s->cfg.width * ((s->cfg.bit_depth == 10u) ? 2u : 1u);
    return f->y_stride >= row_bytes && f->uv_stride >= row_bytes;
}

static void pack_nv12_to_buf(const rn_vk_venc_session_t *s, const rn_vk_venc_frame_in_t *in_frame, uint8_t *dst) {
    const size_t bpp = (s->cfg.bit_depth == 10u) ? 2u : 1u;
    const size_t src_y_bytes = (size_t)s->cfg.width * bpp;
    const size_t dst_y_bytes = (size_t)s->img_w * bpp;
    const size_t src_uv_h = s->cfg.height / 2u;
    const size_t dst_uv_h = s->img_h / 2u;
    uint8_t *dst_y = dst;
    uint8_t *dst_uv = dst_y + dst_y_bytes * s->img_h;
    for (uint32_t y = 0; y < s->cfg.height; y++) {
        uint8_t *row = dst_y + (size_t)y * dst_y_bytes;
        memcpy(row, in_frame->y_plane + (size_t)y * in_frame->y_stride, src_y_bytes);
        for (uint32_t x = s->cfg.width; x < s->img_w; x++)
            memcpy(row + (size_t)x * bpp, row + (size_t)(s->cfg.width - 1u) * bpp, bpp);
    }
    for (uint32_t y = s->cfg.height; y < s->img_h; y++)
        memcpy(dst_y + (size_t)y * dst_y_bytes, dst_y + (size_t)(s->cfg.height - 1u) * dst_y_bytes, dst_y_bytes);
    const size_t uv_pair_bytes = 2u * bpp;
    for (size_t y = 0; y < src_uv_h; y++) {
        uint8_t *row = dst_uv + y * dst_y_bytes;
        memcpy(row, in_frame->uv_plane + y * in_frame->uv_stride, src_y_bytes);
        for (size_t x = s->cfg.width / 2u; x < s->img_w / 2u; x++)
            memcpy(row + x * uv_pair_bytes, row + (s->cfg.width / 2u - 1u) * uv_pair_bytes, uv_pair_bytes);
    }
    for (size_t y = src_uv_h; y < dst_uv_h; y++)
        memcpy(dst_uv + y * dst_y_bytes, dst_uv + (src_uv_h - 1u) * dst_y_bytes, dst_y_bytes);
}

static void cpu_rgb_to_yuv_into_buf(const rn_vk_venc_session_t *s,
                                    const rn_vk_venc_rgb_frame_in_t *in_frame,
                                    uint8_t *dst) {
    const bool is_argb = (in_frame->format == RN_VENC_RGB_ARGB8);
    const bool is_p010 = (s->cfg.bit_depth == 10u);
    const bool is_bt601 = in_frame->bt601;
    const size_t r_off = is_argb ? 1u : 2u;
    const size_t g_off = is_argb ? 2u : 1u;
    const size_t b_off = is_argb ? 3u : 0u;
    const int cYR = is_bt601 ? 66 : 47, cYG = is_bt601 ? 129 : 157, cYB = is_bt601 ? 25 : 16;
    const int cUR = is_bt601 ? -38 : -26, cUG = is_bt601 ? -74 : -87, cUB = 112;
    const int cVR = 112, cVG = is_bt601 ? -94 : -102, cVB = is_bt601 ? -18 : -10;
    const uint32_t w = s->cfg.width, h = s->cfg.height;
    const uint32_t iw = s->img_w, ih = s->img_h;

    for (uint32_t y = 0; y < ih; y++) {
        const uint32_t cy = (y < h) ? y : (h - 1u);
        const uint8_t *srow = in_frame->rgb_plane + (size_t)cy * in_frame->rgb_stride;
        for (uint32_t x = 0; x < iw; x++) {
            const uint32_t cx = (x < w) ? x : (w - 1u);
            const int r = srow[(size_t)cx * 4u + r_off];
            const int g = srow[(size_t)cx * 4u + g_off];
            const int b = srow[(size_t)cx * 4u + b_off];
            if (!is_p010) {
                int yv = ((cYR * r + cYG * g + cYB * b + 128) >> 8) + 16;
                if (yv < 16) yv = 16; else if (yv > 235) yv = 235;
                dst[(size_t)y * iw + x] = (uint8_t)yv;
            } else {
                int yv = ((cYR * r + cYG * g + cYB * b + 32) >> 6) + 64;
                if (yv < 64) yv = 64; else if (yv > 940) yv = 940;
                ((uint16_t *)dst)[(size_t)y * iw + x] = (uint16_t)(yv << 6);
            }
        }
    }
    uint8_t *uv8 = dst + (size_t)iw * ih;
    uint16_t *uv16 = ((uint16_t *)dst) + (size_t)iw * ih;
    for (uint32_t y = 0; y < ih / 2u; y++) {
        const uint32_t cy0 = (y * 2u < h) ? (y * 2u) : (h - 1u);
        const uint32_t cy1 = (y * 2u + 1u < h) ? (y * 2u + 1u) : (h - 1u);
        const uint8_t *r0 = in_frame->rgb_plane + (size_t)cy0 * in_frame->rgb_stride;
        const uint8_t *r1 = in_frame->rgb_plane + (size_t)cy1 * in_frame->rgb_stride;
        for (uint32_t x = 0; x < iw / 2u; x++) {
            const uint32_t cx0 = (x * 2u < w) ? (x * 2u) : (w - 1u);
            const uint32_t cx1 = (x * 2u + 1u < w) ? (x * 2u + 1u) : (w - 1u);
            const size_t o0 = (size_t)cx0 * 4u, o1 = (size_t)cx1 * 4u;
            const int r = (r0[o0 + r_off] + r0[o1 + r_off] + r1[o0 + r_off] + r1[o1 + r_off] + 2) >> 2;
            const int g = (r0[o0 + g_off] + r0[o1 + g_off] + r1[o0 + g_off] + r1[o1 + g_off] + 2) >> 2;
            const int b = (r0[o0 + b_off] + r0[o1 + b_off] + r1[o0 + b_off] + r1[o1 + b_off] + 2) >> 2;
            if (!is_p010) {
                int u = ((cUR * r + cUG * g + cUB * b + 128) >> 8) + 128;
                int v = ((cVR * r + cVG * g + cVB * b + 128) >> 8) + 128;
                if (u < 16) u = 16; else if (u > 240) u = 240;
                if (v < 16) v = 16; else if (v > 240) v = 240;
                uv8[(size_t)y * iw + (size_t)x * 2u + 0u] = (uint8_t)u;
                uv8[(size_t)y * iw + (size_t)x * 2u + 1u] = (uint8_t)v;
            } else {
                int u = ((cUR * r + cUG * g + cUB * b + 32) >> 6) + 512;
                int v = ((cVR * r + cVG * g + cVB * b + 32) >> 6) + 512;
                if (u < 64) u = 64; else if (u > 960) u = 960;
                if (v < 64) v = 64; else if (v > 960) v = 960;
                uv16[(size_t)y * iw + (size_t)x * 2u + 0u] = (uint16_t)(u << 6);
                uv16[(size_t)y * iw + (size_t)x * 2u + 1u] = (uint16_t)(v << 6);
            }
        }
    }
}

typedef struct {
    bool     enabled;
    VkBuffer src_buf;
    size_t   src_size;
    uint32_t src_stride_px;
    uint32_t flags;
} rn_venc_csc_dispatch_t;

static int prepare_rgb_csc_input(rn_vk_venc_session_t *s,
                                 rn_vk_venc_ring_slot_t *slot,
                                 const rn_vk_venc_rgb_frame_in_t *in_frame,
                                 rn_venc_csc_dispatch_t *out_disp) {
    memset(out_disp, 0, sizeof(*out_disp));
    rn_vk_venc_ctx_t *c = s->ctx;
    if (!s->csc_ready || !slot->csc_dset || (in_frame->rgb_stride & 3u) != 0u)
        return -ENOTSUP;

    const size_t min_bytes = (size_t)in_frame->height * in_frame->rgb_stride;
    uint32_t flags = 0u;
    if (in_frame->format == RN_VENC_RGB_ARGB8) flags |= 1u;
    if (s->cfg.bit_depth == 10u) flags |= 2u;
    if (in_frame->bt601) flags |= 4u;

    clear_slot_tmp_import(c, slot);

    // 1. Try zero-copy VK_EXT_external_memory_host import when pointer & backing size are page-aligned.
    const size_t aligned_bytes = (min_bytes + 4095u) & ~((size_t)4095u);
    const bool size_safe = (in_frame->rgb_alloc_size >= aligned_bytes) ||
                           (in_frame->rgb_alloc_size == 0u && (min_bytes & 4095u) == 0u);
    if (c->caps.host_import_supported && c->pfnGetMemHostPtrProps &&
        (((uintptr_t)in_frame->rgb_plane) & 4095u) == 0u && size_safe) {
        VkMemoryHostPointerPropertiesEXT hp;
        memset(&hp, 0, sizeof(hp));
        hp.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
        if (c->pfnGetMemHostPtrProps(c->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                     (void *)in_frame->rgb_plane, &hp) == VK_SUCCESS && hp.memoryTypeBits) {
            VkExternalMemoryBufferCreateInfo embci;
            memset(&embci, 0, sizeof(embci));
            embci.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
            embci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
            VkBufferCreateInfo bci;
            memset(&bci, 0, sizeof(bci));
            bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            bci.pNext = &embci;
            bci.size = aligned_bytes;
            bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            VkBuffer ibuf = VK_NULL_HANDLE;
            if (c->pfnCreateBuffer(c->device, &bci, NULL, &ibuf) == VK_SUCCESS) {
                VkMemoryRequirements req;
                c->pfnGetBufMemReqs(c->device, ibuf, &req);
                const uint32_t comb_bits = req.memoryTypeBits & hp.memoryTypeBits;
                int mt = find_mem_type(&c->mem_props, comb_bits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                if (mt < 0) mt = find_mem_type(&c->mem_props, comb_bits, 0);
                if (mt >= 0 && req.size <= aligned_bytes) {
                    VkImportMemoryHostPointerInfoEXT imp;
                    memset(&imp, 0, sizeof(imp));
                    imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
                    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
                    imp.pHostPointer = (void *)in_frame->rgb_plane;
                    VkMemoryAllocateInfo mai;
                    memset(&mai, 0, sizeof(mai));
                    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                    mai.pNext = &imp;
                    mai.allocationSize = aligned_bytes;
                    mai.memoryTypeIndex = (uint32_t)mt;
                    VkDeviceMemory imem = VK_NULL_HANDLE;
                    if (c->pfnAllocMem(c->device, &mai, NULL, &imem) == VK_SUCCESS) {
                        if (c->pfnBindBufMem(c->device, ibuf, imem, 0) == VK_SUCCESS) {
                            slot->tmp_import_buf = ibuf;
                            slot->tmp_import_mem = imem;
                            out_disp->enabled = true;
                            out_disp->src_buf = ibuf;
                            out_disp->src_size = aligned_bytes;
                            out_disp->src_stride_px = (uint32_t)(in_frame->rgb_stride / 4u);
                            out_disp->flags = flags;
                            return 0;
                        }
                        c->pfnFreeMem(c->device, imem, NULL);
                    }
                }
                c->pfnDestroyBuffer(c->device, ibuf, NULL);
            }
        }
    }

    // 2. Staging fallback: copy tight RGB rows into slot->rgb_stage_buf and still execute GPU CSC.
    const size_t tight_stride = (size_t)s->cfg.width * 4u;
    const size_t need_stage = tight_stride * (size_t)s->cfg.height;
    if (!slot->rgb_stage_buf || slot->rgb_stage_size < need_stage) {
        if (slot->rgb_stage_ptr && c->pfnUnmapMem) c->pfnUnmapMem(c->device, slot->rgb_stage_mem);
        if (slot->rgb_stage_buf && c->pfnDestroyBuffer) c->pfnDestroyBuffer(c->device, slot->rgb_stage_buf, NULL);
        if (slot->rgb_stage_mem && c->pfnFreeMem) c->pfnFreeMem(c->device, slot->rgb_stage_mem, NULL);
        slot->rgb_stage_buf = VK_NULL_HANDLE;
        slot->rgb_stage_mem = VK_NULL_HANDLE;
        slot->rgb_stage_ptr = NULL;
        slot->rgb_stage_size = 0;
        if (alloc_host_buffer(c, need_stage, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, NULL,
                              &slot->rgb_stage_buf, &slot->rgb_stage_mem, &slot->rgb_stage_ptr) != 0)
            return -ENOMEM;
        slot->rgb_stage_size = need_stage;
    }
    if (in_frame->rgb_stride == tight_stride) {
        memcpy(slot->rgb_stage_ptr, in_frame->rgb_plane, need_stage);
    } else {
        uint8_t *d = (uint8_t *)slot->rgb_stage_ptr;
        for (uint32_t y = 0; y < s->cfg.height; y++)
            memcpy(d + (size_t)y * tight_stride, in_frame->rgb_plane + (size_t)y * in_frame->rgb_stride, tight_stride);
    }
    out_disp->enabled = true;
    out_disp->src_buf = slot->rgb_stage_buf;
    out_disp->src_size = need_stage;
    out_disp->src_stride_px = s->cfg.width;
    out_disp->flags = flags;
    return 0;
}

static void record_gpu_csc_dispatch(rn_vk_venc_session_t *s,
                                    rn_vk_venc_ring_slot_t *slot,
                                    VkCommandBuffer cmd,
                                    const rn_venc_csc_dispatch_t *disp) {
    rn_vk_venc_ctx_t *c = s->ctx;
    VkDescriptorBufferInfo dbis[2] = {
        { disp->src_buf, 0u, disp->src_size },
        { slot->upload_buf, 0u, s->upload_size },
    };
    VkWriteDescriptorSet writes[2];
    memset(writes, 0, sizeof(writes));
    for (uint32_t i = 0; i < 2u; i++) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = slot->csc_dset;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1u;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &dbis[i];
    }
    c->pfnUpdateDescSets(c->device, 2u, writes, 0u, NULL);

    const uint32_t pc[6] = { s->cfg.width, s->cfg.height, s->img_w, s->img_h, disp->src_stride_px, disp->flags };
    c->pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->csc_pipeline);
    c->pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->csc_pipe_layout, 0u, 1u, &slot->csc_dset, 0u, NULL);
    c->pfnCmdPushConstants(cmd, s->csc_pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), pc);
    c->pfnCmdDispatch(cmd, ((s->img_w / 4u) + 15u) / 16u, ((s->img_h / 2u) + 7u) / 8u, 1u);

    VkBufferMemoryBarrier bbar;
    memset(&bbar, 0, sizeof(bbar));
    bbar.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bbar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bbar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_HOST_READ_BIT;
    bbar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbar.buffer = slot->upload_buf;
    bbar.offset = 0u;
    bbar.size = s->upload_size;
    c->pfnCmdBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                     0u, 0u, NULL, 1u, &bbar, 0u, NULL);
}

static int run_gpu_csc_only(rn_vk_venc_session_t *s, const rn_vk_venc_rgb_frame_in_t *in_frame, uint8_t *dst_yuv) {
    rn_vk_venc_ctx_t *c = s->ctx;
    rn_vk_venc_ring_slot_t *slot = &s->slots[0];
    if (!slot->ready) return -EINVAL;
    rn_venc_csc_dispatch_t disp;
    if (prepare_rgb_csc_input(s, slot, in_frame, &disp) != 0) {
        cpu_rgb_to_yuv_into_buf(s, in_frame, dst_yuv);
        return 0;
    }
    VkCommandBuffer cmd = s->separate_tx_queue ? slot->tx_cmd : slot->enc_cmd;
    VkQueue q = s->separate_tx_queue ? c->transfer_queue : c->encode_queue;
    VkFence f = s->separate_tx_queue ? slot->tx_fence : slot->enc_fence;
    VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                     VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    c->pfnResetCmdBuf(cmd, 0);
    if (c->pfnBeginCmdBuf(cmd, &cbi) != VK_SUCCESS) { clear_slot_tmp_import(c, slot); return -EIO; }
    record_gpu_csc_dispatch(s, slot, cmd, &disp);
    if (c->pfnEndCmdBuf(cmd) != VK_SUCCESS) { clear_slot_tmp_import(c, slot); return -EIO; }

    c->pfnResetFences(c->device, 1u, &f);
    VkSubmitInfo sub;
    memset(&sub, 0, sizeof(sub));
    sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    sub.commandBufferCount = 1u;
    sub.pCommandBuffers = &cmd;
    if (c->pfnQueueSubmit(q, 1u, &sub, f) != VK_SUCCESS) { clear_slot_tmp_import(c, slot); return -EIO; }
    if (c->pfnWaitForFences(c->device, 1u, &f, VK_TRUE, 5000000000ull) != VK_SUCCESS) {
        clear_slot_tmp_import(c, slot);
        s->timed_out = true;
        return -ETIMEDOUT;
    }
    memcpy(dst_yuv, slot->upload_ptr, s->upload_size);
    clear_slot_tmp_import(c, slot);
    return 0;
}

static int submit_slot_work(rn_vk_venc_session_t *s,
                            uint32_t slot_idx,
                            const rn_vk_venc_frame_plan_t *plan_in,
                            const rn_venc_csc_dispatch_t *csc_disp,
                            int64_t pts,
                            int64_t dts) {
    rn_vk_venc_ctx_t *c = s->ctx;
    rn_vk_venc_ring_slot_t *slot = &s->slots[slot_idx];
    const rn_vk_venc_frame_plan_t plan = *plan_in;
    const size_t bpp = (s->cfg.bit_depth == 10u) ? 2u : 1u;
    const size_t dst_y_bytes = (size_t)s->img_w * bpp;

    VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                     VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    VkCommandBuffer upload_cmd = s->separate_tx_queue ? slot->tx_cmd : slot->enc_cmd;
    c->pfnResetCmdBuf(upload_cmd, 0);
    if (c->pfnBeginCmdBuf(upload_cmd, &cbi) != VK_SUCCESS) return -EIO;

    if (csc_disp && csc_disp->enabled) {
        record_gpu_csc_dispatch(s, slot, upload_cmd, csc_disp);
    }

    // Transition src_image UNDEFINED -> TRANSFER_DST, copy Y + UV planes, transition -> VIDEO_ENCODE_SRC.
    VkImageMemoryBarrier bar;
    memset(&bar, 0, sizeof(bar));
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = slot->src_image;
    bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bar.subresourceRange.levelCount = 1u;
    bar.subresourceRange.layerCount = 1u;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    c->pfnCmdBarrier(upload_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     0, 0, NULL, 0, NULL, 1, &bar);

    VkBufferImageCopy copies[2];
    memset(copies, 0, sizeof(copies));
    copies[0].bufferOffset = 0;
    copies[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    copies[0].imageSubresource.layerCount = 1u;
    copies[0].imageExtent = (VkExtent3D){ s->img_w, s->img_h, 1u };
    copies[1].bufferOffset = dst_y_bytes * s->img_h;
    copies[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    copies[1].imageSubresource.layerCount = 1u;
    copies[1].imageExtent = (VkExtent3D){ s->img_w / 2u, s->img_h / 2u, 1u };
    c->pfnCmdCopyBufToImg(upload_cmd, slot->upload_buf, slot->src_image,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2u, copies);

    bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR;
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_NONE;
    c->pfnCmdBarrier(upload_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                     0, 0, NULL, 0, NULL, 1, &bar);

    bool wait_tx_sem = false;
    if (s->separate_tx_queue) {
        if (c->pfnEndCmdBuf(upload_cmd) != VK_SUCCESS) return -EIO;
        VkSubmitInfo tx_sub;
        memset(&tx_sub, 0, sizeof(tx_sub));
        tx_sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        tx_sub.commandBufferCount = 1u;
        tx_sub.pCommandBuffers = &upload_cmd;
        if (slot->tx_done_sem && s->initialized_coding) {
            tx_sub.signalSemaphoreCount = 1u;
            tx_sub.pSignalSemaphores = &slot->tx_done_sem;
            if (c->pfnQueueSubmit(c->transfer_queue, 1u, &tx_sub, VK_NULL_HANDLE) != VK_SUCCESS) return -EIO;
            wait_tx_sem = true;
        } else {
            c->pfnResetFences(c->device, 1u, &slot->tx_fence);
            if (c->pfnQueueSubmit(c->transfer_queue, 1u, &tx_sub, slot->tx_fence) != VK_SUCCESS) return -EIO;
            if (c->pfnWaitForFences(c->device, 1u, &slot->tx_fence, VK_TRUE, 5000000000ull) != VK_SUCCESS)
                return -ETIMEDOUT;
        }

        c->pfnResetCmdBuf(slot->enc_cmd, 0);
        if (c->pfnBeginCmdBuf(slot->enc_cmd, &cbi) != VK_SUCCESS) return -EIO;
    }

    if (!s->initialized_coding) {
        VkImageMemoryBarrier dpb_bar = bar;
        dpb_bar.image = s->dpb_image;
        dpb_bar.subresourceRange.layerCount = s->dpb_slots;
        dpb_bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        dpb_bar.newLayout = VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR;
        dpb_bar.srcAccessMask = 0;
        dpb_bar.dstAccessMask = 0;
        c->pfnCmdBarrier(slot->enc_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &dpb_bar);
    }

    if (c->pfnResetQueryPool) c->pfnResetQueryPool(c->device, s->query_pool, slot_idx, 1u);
    else c->pfnCmdResetQueryPool(slot->enc_cmd, s->query_pool, slot_idx, 1u);

    // Build DPB picture resources: optional setup slot + up to 2 reference slots (L0 + L1/GOLDEN).
    VkVideoPictureResourceInfoKHR setup_pic, ref_pics[2];
    memset(&setup_pic, 0, sizeof(setup_pic));
    memset(ref_pics, 0, sizeof(ref_pics));

    VkVideoReferenceSlotInfoKHR setup_slot_info, ref_slot_infos[2], begin_slots[3];
    memset(&setup_slot_info, 0, sizeof(setup_slot_info));
    memset(ref_slot_infos, 0, sizeof(ref_slot_infos));
    memset(begin_slots, 0, sizeof(begin_slots));

    uint32_t begin_count = 0u;
    uint32_t ref_count = 0u;

    if (plan.setup_slot >= 0 && (uint32_t)plan.setup_slot < s->dpb_slots) {
        setup_pic.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
        setup_pic.codedExtent = (VkExtent2D){ s->cfg.width, s->cfg.height };
        setup_pic.baseArrayLayer = (uint32_t)plan.setup_slot;
        setup_pic.imageViewBinding = s->dpb_views[plan.setup_slot];
        setup_slot_info.sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
        setup_slot_info.slotIndex = plan.setup_slot;
        setup_slot_info.pPictureResource = &setup_pic;

        begin_slots[begin_count] = setup_slot_info;
        if (!s->dpb_slot_active[plan.setup_slot]) begin_slots[begin_count].slotIndex = -1;
        begin_count++;
    }

    if (plan.ref_slot >= 0 && (uint32_t)plan.ref_slot < s->dpb_slots) {
        ref_pics[ref_count].sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
        ref_pics[ref_count].codedExtent = (VkExtent2D){ s->cfg.width, s->cfg.height };
        ref_pics[ref_count].baseArrayLayer = (uint32_t)plan.ref_slot;
        ref_pics[ref_count].imageViewBinding = s->dpb_views[plan.ref_slot];
        ref_slot_infos[ref_count].sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
        ref_slot_infos[ref_count].slotIndex = plan.ref_slot;
        ref_slot_infos[ref_count].pPictureResource = &ref_pics[ref_count];
        begin_slots[begin_count++] = ref_slot_infos[ref_count];
        ref_count++;
    }

    int32_t ref2_slot = -1;
    bool ref2_is_l1 = false;
    if (plan.ref_l1_slot >= 0 && plan.ref_l1_slot != plan.ref_slot && (uint32_t)plan.ref_l1_slot < s->dpb_slots) {
        ref2_slot = plan.ref_l1_slot;
        ref2_is_l1 = true;
    } else if (s->cfg.codec == RN_VENC_AV1 && plan.golden_slot >= 0 &&
               plan.golden_slot != plan.ref_slot && plan.golden_slot != plan.setup_slot &&
               (uint32_t)plan.golden_slot < s->dpb_slots) {
        ref2_slot = plan.golden_slot;
    }
    if (ref2_slot >= 0) {
        ref_pics[ref_count].sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
        ref_pics[ref_count].codedExtent = (VkExtent2D){ s->cfg.width, s->cfg.height };
        ref_pics[ref_count].baseArrayLayer = (uint32_t)ref2_slot;
        ref_pics[ref_count].imageViewBinding = s->dpb_views[ref2_slot];
        ref_slot_infos[ref_count].sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
        ref_slot_infos[ref_count].slotIndex = ref2_slot;
        ref_slot_infos[ref_count].pPictureResource = &ref_pics[ref_count];
        begin_slots[begin_count++] = ref_slot_infos[ref_count];
        ref_count++;
    }

    VkVideoEncodeH264RateControlLayerInfoKHR h264_rc_layer;
    VkVideoEncodeH264RateControlInfoKHR h264_rc_info;
    VkVideoEncodeH265RateControlLayerInfoKHR h265_rc_layer;
    VkVideoEncodeH265RateControlInfoKHR h265_rc_info;
    VkVideoEncodeAV1RateControlLayerInfoKHR av1_rc_layer;
    VkVideoEncodeAV1RateControlInfoKHR av1_rc_info;
    memset(&h264_rc_layer, 0, sizeof(h264_rc_layer));
    memset(&h264_rc_info, 0, sizeof(h264_rc_info));
    memset(&h265_rc_layer, 0, sizeof(h265_rc_layer));
    memset(&h265_rc_info, 0, sizeof(h265_rc_info));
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
    rc_info.virtualBufferSizeInMs = s->cfg.low_latency ? 200u : 1000u;
    rc_info.initialVirtualBufferSizeInMs = s->cfg.low_latency ? 100u : 500u;

    if (s->cfg.codec == RN_VENC_H264) {
        h264_rc_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_INFO_KHR;
        h264_rc_info.flags = VK_VIDEO_ENCODE_H264_RATE_CONTROL_REGULAR_GOP_BIT_KHR |
                             VK_VIDEO_ENCODE_H264_RATE_CONTROL_REFERENCE_PATTERN_FLAT_BIT_KHR;
        h264_rc_info.gopFrameCount = s->cfg.gop_length;
        h264_rc_info.idrPeriod = s->cfg.gop_length;
        h264_rc_info.consecutiveBFrameCount = s->cfg.max_b_frames;
        h264_rc_info.temporalLayerCount = 1u;
        rc_info.pNext = &h264_rc_info;
        if (rc_info.layerCount) {
            h264_rc_layer.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_LAYER_INFO_KHR;
            rc_layer.pNext = &h264_rc_layer;
        }
    } else if (s->cfg.codec == RN_VENC_HEVC) {
        h265_rc_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_INFO_KHR;
        h265_rc_info.flags = VK_VIDEO_ENCODE_H265_RATE_CONTROL_REGULAR_GOP_BIT_KHR |
                             VK_VIDEO_ENCODE_H265_RATE_CONTROL_REFERENCE_PATTERN_FLAT_BIT_KHR;
        h265_rc_info.gopFrameCount = s->cfg.gop_length;
        h265_rc_info.idrPeriod = s->cfg.gop_length;
        h265_rc_info.consecutiveBFrameCount = s->cfg.max_b_frames;
        h265_rc_info.subLayerCount = 1u;
        rc_info.pNext = &h265_rc_info;
        if (rc_info.layerCount) {
            h265_rc_layer.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_LAYER_INFO_KHR;
            rc_layer.pNext = &h265_rc_layer;
        }
    } else if (s->cfg.codec == RN_VENC_AV1) {
        av1_rc_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_INFO_KHR;
        av1_rc_info.flags = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_REGULAR_GOP_BIT_KHR |
                            VK_VIDEO_ENCODE_AV1_RATE_CONTROL_REFERENCE_PATTERN_FLAT_BIT_KHR;
        av1_rc_info.gopFrameCount = s->cfg.gop_length;
        av1_rc_info.keyFramePeriod = s->cfg.gop_length;
        av1_rc_info.consecutiveBipredictiveFrameCount = s->cfg.max_b_frames;
        av1_rc_info.temporalLayerCount = 1u;
        rc_info.pNext = &av1_rc_info;
        if (rc_info.layerCount) {
            av1_rc_layer.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_LAYER_INFO_KHR;
            rc_layer.pNext = &av1_rc_layer;
        }
    }

    if (!s->initialized_coding) {
        VkVideoBeginCodingInfoKHR init_vid;
        memset(&init_vid, 0, sizeof(init_vid));
        init_vid.sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR;
        init_vid.videoSession = s->session;
        init_vid.videoSessionParameters = s->params;
        c->pfnCmdBeginVideo(slot->enc_cmd, &init_vid);

        VkVideoCodingControlInfoKHR ctl;
        memset(&ctl, 0, sizeof(ctl));
        ctl.sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR;
        ctl.pNext = &rc_info;
        ctl.flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR;
        c->pfnCmdControlVideo(slot->enc_cmd, &ctl);

        VkVideoEndCodingInfoKHR init_end = { VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR, NULL, 0u };
        c->pfnCmdEndVideo(slot->enc_cmd, &init_end);
        if (c->pfnEndCmdBuf(slot->enc_cmd) != VK_SUCCESS) return -EIO;

        c->pfnResetFences(c->device, 1u, &slot->enc_fence);
        VkSubmitInfo init_sub;
        memset(&init_sub, 0, sizeof(init_sub));
        init_sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        init_sub.commandBufferCount = 1u;
        init_sub.pCommandBuffers = &slot->enc_cmd;
        if (c->pfnQueueSubmit(c->encode_queue, 1u, &init_sub, slot->enc_fence) != VK_SUCCESS) return -EIO;
        if (c->pfnWaitForFences(c->device, 1u, &slot->enc_fence, VK_TRUE, 5000000000ull) != VK_SUCCESS) {
            s->timed_out = true;
            return -ETIMEDOUT;
        }
        s->initialized_coding = true;
        s->rc_dirty = false;

        c->pfnResetCmdBuf(slot->enc_cmd, 0);
        if (c->pfnBeginCmdBuf(slot->enc_cmd, &cbi) != VK_SUCCESS) return -EIO;
    }

    VkVideoBeginCodingInfoKHR begin_vid;
    memset(&begin_vid, 0, sizeof(begin_vid));
    begin_vid.sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR;
    begin_vid.pNext = (const void *)&rc_info;
    begin_vid.videoSession = s->session;
    begin_vid.videoSessionParameters = s->params;
    begin_vid.referenceSlotCount = begin_count;
    begin_vid.pReferenceSlots = begin_count ? begin_slots : NULL;
    c->pfnCmdBeginVideo(slot->enc_cmd, &begin_vid);

    if (s->rc_dirty && c->pfnCmdControlVideo) {
        VkVideoCodingControlInfoKHR rc_ctl;
        memset(&rc_ctl, 0, sizeof(rc_ctl));
        rc_ctl.sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR;
        rc_ctl.pNext = &rc_info;
        rc_ctl.flags = VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR;
        c->pfnCmdControlVideo(slot->enc_cmd, &rc_ctl);
        s->rc_dirty = false;
    }

    VkVideoEncodeInfoKHR enc_info;
    memset(&enc_info, 0, sizeof(enc_info));
    enc_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR;
    enc_info.dstBuffer = slot->bs_buf;
    enc_info.dstBufferOffset = 0u;
    enc_info.dstBufferRange = s->bs_size;
    enc_info.srcPictureResource.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
    enc_info.srcPictureResource.codedExtent = (VkExtent2D){ s->cfg.width, s->cfg.height };
    enc_info.srcPictureResource.imageViewBinding = slot->src_view;

    // Codec-specific picture/slice info chained onto enc_info.pNext.
    StdVideoEncodeH264ReferenceInfo h264_setup_ref, h264_ref_refs[2];
    StdVideoEncodeH264ReferenceListsInfo h264_ref_lists;
    VkVideoEncodeH264DpbSlotInfoKHR h264_setup_dpb, h264_ref_dpbs[2];
    StdVideoEncodeH264SliceHeader h264_slice;
    VkVideoEncodeH264NaluSliceInfoKHR h264_nalu;
    StdVideoEncodeH264PictureInfo h264_pic;
    VkVideoEncodeH264PictureInfoKHR h264_pic_info;

    StdVideoEncodeH265ReferenceInfo h265_setup_ref, h265_ref_refs[2];
    StdVideoEncodeH265ReferenceListsInfo h265_ref_lists;
    StdVideoH265ShortTermRefPicSet h265_pic_rps;
    VkVideoEncodeH265DpbSlotInfoKHR h265_setup_dpb, h265_ref_dpbs[2];
    StdVideoEncodeH265SliceSegmentHeader h265_slice;
    VkVideoEncodeH265NaluSliceSegmentInfoKHR h265_nalu;
    StdVideoEncodeH265PictureInfo h265_pic;
    VkVideoEncodeH265PictureInfoKHR h265_pic_info;

    StdVideoEncodeAV1ReferenceInfo av1_setup_ref, av1_ref_refs[2];
    VkVideoEncodeAV1DpbSlotInfoKHR av1_setup_dpb, av1_ref_dpbs[2];
    StdVideoAV1TileInfo av1_tile;
    StdVideoAV1Quantization av1_quant;
    StdVideoAV1LoopFilter av1_lf;
    StdVideoAV1CDEF av1_cdef;
    StdVideoAV1LoopRestoration av1_lr;
    StdVideoAV1GlobalMotion av1_gm;
    StdVideoEncodeAV1PictureInfo av1_pic;
    VkVideoEncodeAV1PictureInfoKHR av1_pic_info;

    const bool is_b = (plan.frame_type == RN_VENC_FRAME_B);

    if (s->cfg.codec == RN_VENC_H264) {
        memset(&h264_setup_ref, 0, sizeof(h264_setup_ref));
        memset(h264_ref_refs, 0, sizeof(h264_ref_refs));
        memset(&h264_ref_lists, 0, sizeof(h264_ref_lists));
        memset(h264_ref_lists.RefPicList0, 0xFF, sizeof(h264_ref_lists.RefPicList0));
        memset(h264_ref_lists.RefPicList1, 0xFF, sizeof(h264_ref_lists.RefPicList1));
        memset(&h264_setup_dpb, 0, sizeof(h264_setup_dpb));
        memset(h264_ref_dpbs, 0, sizeof(h264_ref_dpbs));
        memset(&h264_slice, 0, sizeof(h264_slice));
        memset(&h264_nalu, 0, sizeof(h264_nalu));
        memset(&h264_pic, 0, sizeof(h264_pic));
        memset(&h264_pic_info, 0, sizeof(h264_pic_info));

        const uint32_t h264_fnum = plan.frame_num & 0xffu;
        if (plan.setup_slot >= 0) {
            h264_setup_ref.FrameNum = h264_fnum;
            h264_setup_ref.PicOrderCnt = plan.poc;
            h264_setup_dpb.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR;
            h264_setup_dpb.pStdReferenceInfo = &h264_setup_ref;
            setup_slot_info.pNext = &h264_setup_dpb;
        }
        if (plan.ref_slot >= 0) {
            h264_ref_refs[0].FrameNum = plan.ref_frame_num & 0xffu;
            h264_ref_refs[0].PicOrderCnt = plan.ref_poc;
            h264_ref_dpbs[0].sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR;
            h264_ref_dpbs[0].pStdReferenceInfo = &h264_ref_refs[0];
            ref_slot_infos[0].pNext = &h264_ref_dpbs[0];
            h264_ref_lists.num_ref_idx_l0_active_minus1 = 0u;
            h264_ref_lists.RefPicList0[0] = (uint8_t)plan.ref_slot;
            if (ref2_is_l1 && ref_count >= 2u) {
                h264_ref_refs[1].FrameNum = plan.ref_l1_frame_num & 0xffu;
                h264_ref_refs[1].PicOrderCnt = plan.ref_l1_poc;
                h264_ref_dpbs[1].sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR;
                h264_ref_dpbs[1].pStdReferenceInfo = &h264_ref_refs[1];
                ref_slot_infos[1].pNext = &h264_ref_dpbs[1];
                h264_ref_lists.num_ref_idx_l1_active_minus1 = 0u;
                h264_ref_lists.RefPicList1[0] = (uint8_t)plan.ref_l1_slot;
            }
            h264_pic.pRefLists = &h264_ref_lists;
        }
        h264_slice.slice_type = plan.is_keyframe ? STD_VIDEO_H264_SLICE_TYPE_I :
                                is_b ? STD_VIDEO_H264_SLICE_TYPE_B : STD_VIDEO_H264_SLICE_TYPE_P;
        h264_nalu.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR;
        h264_nalu.constantQp = s->cfg.constant_qp;
        h264_nalu.pStdSliceHeader = &h264_slice;

        h264_pic.flags.IdrPicFlag = plan.is_keyframe ? 1u : 0u;
        h264_pic.flags.is_reference = plan.is_reference ? 1u : 0u;
        h264_pic.primary_pic_type = plan.is_keyframe ? STD_VIDEO_H264_PICTURE_TYPE_IDR :
                                    is_b ? STD_VIDEO_H264_PICTURE_TYPE_B : STD_VIDEO_H264_PICTURE_TYPE_P;
        h264_pic.frame_num = h264_fnum;
        h264_pic.PicOrderCnt = plan.poc;
        h264_pic.idr_pic_id = (uint16_t)plan.idr_pic_id;
        h264_pic_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR;
        h264_pic_info.naluSliceEntryCount = 1u;
        h264_pic_info.pNaluSliceEntries = &h264_nalu;
        h264_pic_info.pStdPictureInfo = &h264_pic;
        enc_info.pNext = &h264_pic_info;
    } else if (s->cfg.codec == RN_VENC_HEVC) {
        memset(&h265_setup_ref, 0, sizeof(h265_setup_ref));
        memset(h265_ref_refs, 0, sizeof(h265_ref_refs));
        memset(&h265_ref_lists, 0, sizeof(h265_ref_lists));
        memset(&h265_pic_rps, 0, sizeof(h265_pic_rps));
        memset(h265_ref_lists.RefPicList0, 0xFF, sizeof(h265_ref_lists.RefPicList0));
        memset(h265_ref_lists.RefPicList1, 0xFF, sizeof(h265_ref_lists.RefPicList1));
        memset(&h265_setup_dpb, 0, sizeof(h265_setup_dpb));
        memset(h265_ref_dpbs, 0, sizeof(h265_ref_dpbs));
        memset(&h265_slice, 0, sizeof(h265_slice));
        memset(&h265_nalu, 0, sizeof(h265_nalu));
        memset(&h265_pic, 0, sizeof(h265_pic));
        memset(&h265_pic_info, 0, sizeof(h265_pic_info));

        if (plan.setup_slot >= 0) {
            h265_setup_ref.pic_type = plan.is_keyframe ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
            h265_setup_ref.PicOrderCntVal = plan.poc;
            h265_setup_dpb.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR;
            h265_setup_dpb.pStdReferenceInfo = &h265_setup_ref;
            setup_slot_info.pNext = &h265_setup_dpb;
        }

        if (plan.ref_slot >= 0) {
            const int32_t delta_neg = (plan.poc > plan.ref_poc) ? (plan.poc - plan.ref_poc) : 1;
            h265_ref_refs[0].pic_type = (plan.ref_frame_num == 0u) ? STD_VIDEO_H265_PICTURE_TYPE_IDR
                                                                   : STD_VIDEO_H265_PICTURE_TYPE_P;
            h265_ref_refs[0].PicOrderCntVal = plan.ref_poc;
            h265_ref_dpbs[0].sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR;
            h265_ref_dpbs[0].pStdReferenceInfo = &h265_ref_refs[0];
            ref_slot_infos[0].pNext = &h265_ref_dpbs[0];
            h265_ref_lists.num_ref_idx_l0_active_minus1 = 0u;
            h265_ref_lists.RefPicList0[0] = (uint8_t)plan.ref_slot;

            h265_pic_rps.num_negative_pics = 1u;
            h265_pic_rps.delta_poc_s0_minus1[0] = (uint16_t)(delta_neg - 1);
            h265_pic_rps.used_by_curr_pic_s0_flag = 1u;

            if (ref2_is_l1 && ref_count >= 2u) {
                const int32_t delta_pos = (plan.ref_l1_poc > plan.poc) ? (plan.ref_l1_poc - plan.poc) : 1;
                h265_ref_refs[1].pic_type = STD_VIDEO_H265_PICTURE_TYPE_P;
                h265_ref_refs[1].PicOrderCntVal = plan.ref_l1_poc;
                h265_ref_dpbs[1].sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR;
                h265_ref_dpbs[1].pStdReferenceInfo = &h265_ref_refs[1];
                ref_slot_infos[1].pNext = &h265_ref_dpbs[1];
                h265_ref_lists.num_ref_idx_l1_active_minus1 = 0u;
                h265_ref_lists.RefPicList1[0] = (uint8_t)plan.ref_l1_slot;

                h265_pic_rps.num_positive_pics = 1u;
                h265_pic_rps.delta_poc_s1_minus1[0] = (uint16_t)(delta_pos - 1);
                h265_pic_rps.used_by_curr_pic_s1_flag = 1u;
            }
            h265_pic.pRefLists = &h265_ref_lists;
            h265_pic.pShortTermRefPicSet = &h265_pic_rps;
        }
        h265_slice.flags.first_slice_segment_in_pic_flag = 1u;
        h265_slice.flags.slice_loop_filter_across_slices_enabled_flag = 1u;
        h265_slice.slice_type = plan.is_keyframe ? STD_VIDEO_H265_SLICE_TYPE_I :
                                is_b ? STD_VIDEO_H265_SLICE_TYPE_B : STD_VIDEO_H265_SLICE_TYPE_P;
        h265_slice.MaxNumMergeCand = 5u;
        h265_nalu.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_NALU_SLICE_SEGMENT_INFO_KHR;
        h265_nalu.constantQp = s->cfg.constant_qp;
        h265_nalu.pStdSliceSegmentHeader = &h265_slice;

        h265_pic.flags.is_reference = plan.is_reference ? 1u : 0u;
        h265_pic.flags.pic_output_flag = 1u;
        h265_pic.flags.IrapPicFlag = plan.is_keyframe ? 1u : 0u;
        h265_pic.pic_type = plan.is_keyframe ? STD_VIDEO_H265_PICTURE_TYPE_IDR :
                            is_b ? STD_VIDEO_H265_PICTURE_TYPE_B : STD_VIDEO_H265_PICTURE_TYPE_P;
        h265_pic.PicOrderCntVal = plan.poc;
        h265_pic_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR;
        h265_pic_info.naluSliceSegmentEntryCount = 1u;
        h265_pic_info.pNaluSliceSegmentEntries = &h265_nalu;
        h265_pic_info.pStdPictureInfo = &h265_pic;
        enc_info.pNext = &h265_pic_info;
    } else {
        memset(&av1_setup_ref, 0, sizeof(av1_setup_ref));
        memset(av1_ref_refs, 0, sizeof(av1_ref_refs));
        memset(&av1_setup_dpb, 0, sizeof(av1_setup_dpb));
        memset(av1_ref_dpbs, 0, sizeof(av1_ref_dpbs));
        memset(&av1_tile, 0, sizeof(av1_tile));
        memset(&av1_quant, 0, sizeof(av1_quant));
        memset(&av1_lf, 0, sizeof(av1_lf));
        memset(&av1_cdef, 0, sizeof(av1_cdef));
        memset(&av1_lr, 0, sizeof(av1_lr));
        memset(&av1_gm, 0, sizeof(av1_gm));
        memset(&av1_pic, 0, sizeof(av1_pic));
        memset(&av1_pic_info, 0, sizeof(av1_pic_info));

        const uint8_t cur_oh = (uint8_t)((plan.poc / 2) & 0x7fu);
        const uint32_t q_idx = rn_vk_venc_qp_to_av1_qindex(s->cfg.constant_qp,
                                                           c->av1_min_q_index, c->av1_max_q_index);
        const StdVideoAV1FrameType ftype = plan.is_keyframe ? STD_VIDEO_AV1_FRAME_TYPE_KEY
                                                            : STD_VIDEO_AV1_FRAME_TYPE_INTER;

        if (plan.setup_slot >= 0) {
            av1_setup_ref.frame_type = ftype;
            av1_setup_ref.OrderHint = cur_oh;
            av1_setup_ref.RefFrameId = plan.frame_num;
            av1_setup_dpb.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR;
            av1_setup_dpb.pStdReferenceInfo = &av1_setup_ref;
            setup_slot_info.pNext = &av1_setup_dpb;
        }

        if (plan.ref_slot >= 0) {
            const uint32_t ridx = (uint32_t)plan.ref_slot & 3u;
            av1_ref_refs[0].frame_type = (plan.ref_frame_num == 0u) ? STD_VIDEO_AV1_FRAME_TYPE_KEY
                                                                    : STD_VIDEO_AV1_FRAME_TYPE_INTER;
            av1_ref_refs[0].OrderHint = s->av1_slot_order_hint[ridx];
            av1_ref_refs[0].RefFrameId = s->av1_slot_frame_id[ridx];
            av1_ref_dpbs[0].sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR;
            av1_ref_dpbs[0].pStdReferenceInfo = &av1_ref_refs[0];
            ref_slot_infos[0].pNext = &av1_ref_dpbs[0];
        }
        if (ref2_slot >= 0 && ref_count >= 2u) {
            const uint32_t ridx2 = (uint32_t)ref2_slot & 3u;
            av1_ref_refs[1].frame_type = (!ref2_is_l1) ? STD_VIDEO_AV1_FRAME_TYPE_KEY
                                                       : STD_VIDEO_AV1_FRAME_TYPE_INTER;
            av1_ref_refs[1].OrderHint = s->av1_slot_order_hint[ridx2];
            av1_ref_refs[1].RefFrameId = s->av1_slot_frame_id[ridx2];
            av1_ref_dpbs[1].sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR;
            av1_ref_dpbs[1].pStdReferenceInfo = &av1_ref_refs[1];
            ref_slot_infos[1].pNext = &av1_ref_dpbs[1];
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
        av1_pic.flags.render_and_frame_size_different =
            (s->img_w != s->cfg.width || s->img_h != s->cfg.height) ? 1u : 0u;
        av1_pic.frame_type = ftype;
        av1_pic.current_frame_id = plan.frame_num;
        av1_pic.order_hint = cur_oh;
        av1_pic.primary_ref_frame = plan.is_keyframe ? STD_VIDEO_AV1_PRIMARY_REF_NONE : 0u;
        av1_pic.refresh_frame_flags = plan.is_keyframe ? 0xffu :
                                      (plan.setup_slot >= 0 ? (uint8_t)(1u << (plan.setup_slot & 7)) : 0u);
        av1_pic.render_width_minus_1 = (uint16_t)(s->cfg.width - 1u);
        av1_pic.render_height_minus_1 = (uint16_t)(s->cfg.height - 1u);
        av1_pic.interpolation_filter = STD_VIDEO_AV1_INTERPOLATION_FILTER_EIGHTTAP;
        av1_pic.TxMode = STD_VIDEO_AV1_TX_MODE_SELECT;
        for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++)
            av1_pic.ref_order_hint[i] = (plan.ref_slot >= 0) ? s->av1_slot_order_hint[plan.ref_slot & 3] : 0u;
        if (ref2_slot >= 0) {
            const uint32_t ref_idx = ref2_is_l1 ? 4u : 3u; // BWDREF or GOLDEN
            av1_pic.ref_order_hint[ref_idx] = s->av1_slot_order_hint[ref2_slot & 3];
        }
        for (uint32_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; i++)
            av1_pic.ref_frame_idx[i] = (plan.ref_slot >= 0) ? (int8_t)plan.ref_slot : 0;
        if (ref2_slot >= 0) {
            const uint32_t ref_idx = ref2_is_l1 ? 4u : 3u;
            av1_pic.ref_frame_idx[ref_idx] = (int8_t)ref2_slot;
        }
        av1_pic.pTileInfo = &av1_tile;
        av1_pic.pQuantization = &av1_quant;
        av1_pic.pLoopFilter = &av1_lf;
        av1_pic.pCDEF = &av1_cdef;
        av1_pic.pLoopRestoration = &av1_lr;
        av1_pic.pGlobalMotion = &av1_gm;

        av1_pic_info.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR;
        if (plan.is_keyframe) {
            av1_pic_info.predictionMode = VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR;
            av1_pic_info.rateControlGroup = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_INTRA_KHR;
        } else if (is_b && ref2_is_l1) {
            av1_pic_info.predictionMode = VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_BIDIRECTIONAL_COMPOUND_KHR;
            av1_pic_info.rateControlGroup = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_BIPREDICTIVE_KHR;
        } else if (ref2_slot >= 0) {
            av1_pic_info.predictionMode = VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_UNIDIRECTIONAL_COMPOUND_KHR;
            av1_pic_info.rateControlGroup = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_PREDICTIVE_KHR;
        } else {
            av1_pic_info.predictionMode = VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR;
            av1_pic_info.rateControlGroup = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_PREDICTIVE_KHR;
        }
        av1_pic_info.constantQIndex = q_idx;
        av1_pic_info.pStdPictureInfo = &av1_pic;
        for (uint32_t i = 0; i < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR; i++)
            av1_pic_info.referenceNameSlotIndices[i] = -1;
        if (!plan.is_keyframe && plan.ref_slot >= 0) {
            av1_pic_info.referenceNameSlotIndices[0] = plan.ref_slot; // LAST_FRAME
            if (ref2_slot >= 0) {
                av1_pic_info.referenceNameSlotIndices[ref2_is_l1 ? 4u : 3u] = ref2_slot;
            }
        }
        enc_info.pNext = &av1_pic_info;

        if (plan.setup_slot >= 0) {
            s->av1_slot_order_hint[plan.setup_slot & 3] = cur_oh;
            s->av1_slot_frame_id[plan.setup_slot & 3] = plan.frame_num;
        }
    }

    enc_info.pSetupReferenceSlot = (plan.setup_slot >= 0) ? &setup_slot_info : NULL;
    enc_info.referenceSlotCount = ref_count;
    enc_info.pReferenceSlots = ref_count ? ref_slot_infos : NULL;

    c->pfnCmdBeginQuery(slot->enc_cmd, s->query_pool, slot_idx, 0u);
    c->pfnCmdEncodeVideo(slot->enc_cmd, &enc_info);
    c->pfnCmdEndQuery(slot->enc_cmd, s->query_pool, slot_idx);

    VkVideoEndCodingInfoKHR end_vid = { VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR, NULL, 0u };
    c->pfnCmdEndVideo(slot->enc_cmd, &end_vid);
    if (c->pfnEndCmdBuf(slot->enc_cmd) != VK_SUCCESS) return -EIO;

    c->pfnResetFences(c->device, 1u, &slot->enc_fence);
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkSubmitInfo sub;
    memset(&sub, 0, sizeof(sub));
    sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    if (wait_tx_sem) {
        sub.waitSemaphoreCount = 1u;
        sub.pWaitSemaphores = &slot->tx_done_sem;
        sub.pWaitDstStageMask = &wait_stage;
    }
    sub.commandBufferCount = 1u;
    sub.pCommandBuffers = &slot->enc_cmd;
    if (c->pfnQueueSubmit(c->encode_queue, 1u, &sub, slot->enc_fence) != VK_SUCCESS) return -EIO;

    slot->in_flight = true;
    slot->plan = plan;
    slot->pts = pts;
    slot->dts = dts;
    return 0;
}

static int reap_slot(rn_vk_venc_session_t *s, uint32_t slot_idx, rn_vk_venc_frame_out_t *out_frame) {
    rn_vk_venc_ctx_t *c = s->ctx;
    rn_vk_venc_ring_slot_t *slot = &s->slots[slot_idx];
    if (!slot->in_flight) return 0;

    if (c->pfnWaitForFences(c->device, 1u, &slot->enc_fence, VK_TRUE, 5000000000ull) != VK_SUCCESS) {
        clear_slot_tmp_import(c, slot);
        slot->in_flight = false;
        s->timed_out = true;
        return -ETIMEDOUT;
    }
    clear_slot_tmp_import(c, slot);
    slot->in_flight = false;

    if (slot->plan.setup_slot >= 0 && slot->plan.setup_slot < 4)
        s->dpb_slot_active[slot->plan.setup_slot] = true;

    struct { uint32_t offset; uint32_t bytes; uint32_t status; } qres = {0, 0, 0};
    if (c->pfnGetQueryResults(c->device, s->query_pool, slot_idx, 1u, sizeof(qres), &qres, sizeof(qres),
                              VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_WITH_STATUS_BIT_KHR) != VK_SUCCESS)
        return -EIO;
    if (qres.status == 0u || qres.bytes == 0u || (size_t)qres.offset + qres.bytes > s->bs_size)
        return -EIO;

    size_t total_out = qres.bytes;
    const bool prepend_hdr = slot->plan.is_keyframe && s->headers_size > 0u;
    if (prepend_hdr) total_out += s->headers_size;
    if (total_out > out_frame->bitstream_cap) return -ENOSPC;

    size_t woff = 0;
    if (prepend_hdr) {
        memcpy(out_frame->bitstream, s->headers, s->headers_size);
        woff += s->headers_size;
    }
    memcpy(out_frame->bitstream + woff, (const uint8_t *)slot->bs_ptr + qres.offset, qres.bytes);
    out_frame->bitstream_size = total_out;
    out_frame->is_keyframe = slot->plan.is_keyframe;
    out_frame->frame_type = slot->plan.frame_type;
    out_frame->pts = slot->pts;
    out_frame->dts = slot->dts;
    return 1;
}

static int64_t next_reordered_dts(rn_vk_venc_session_t *s, int64_t frame_pts) {
    const uint64_t idx = s->dts_emit_count++;
    if (idx == 0ull) return frame_pts - 1;
    return s->pts_ring[(idx - 1ull) & 15u];
}

static int enqueue_pending_frame(rn_vk_venc_session_t *s, const rn_vk_venc_frame_plan_t *plan,
                                 uint8_t *owned_yuv, int64_t pts, int64_t dts) {
    if (s->pending_count >= RN_VENC_PENDING_CAP) {
        free(owned_yuv);
        return -ENOSPC;
    }
    const uint32_t tail = (s->pending_head + s->pending_count) % RN_VENC_PENDING_CAP;
    s->pending_q[tail].plan = *plan;
    s->pending_q[tail].yuv_data = owned_yuv;
    s->pending_q[tail].pts = pts;
    s->pending_q[tail].dts = dts;
    s->pending_count++;
    return 0;
}

static int flush_reorder_group(rn_vk_venc_session_t *s, uint8_t *anchor_yuv, int64_t anchor_pts,
                               bool anchor_is_idr) {
    if (anchor_is_idr) {
        // First promote any previously buffered B-frames into a mini-GOP before the IDR.
        if (s->reorder_count > 0u) {
            const uint32_t b_cnt = s->reorder_count - 1u;
            rn_vk_venc_frame_plan_t plans[4];
            const uint32_t n = rn_vk_venc_gop_plan_minigop(&s->gop, b_cnt, false, plans, 4u);
            if (n != 1u + b_cnt) { free(anchor_yuv); return -EIO; }
            rn_vk_venc_reorder_item_t last = s->reorder_buf[b_cnt];
            s->reorder_buf[b_cnt].yuv_data = NULL;
            if (enqueue_pending_frame(s, &plans[0], last.yuv_data, last.pts,
                                      next_reordered_dts(s, last.pts)) != 0) {
                free(anchor_yuv);
                return -ENOSPC;
            }
            for (uint32_t i = 0; i < b_cnt; i++) {
                uint8_t *byuv = s->reorder_buf[i].yuv_data;
                const int64_t bpts = s->reorder_buf[i].pts;
                s->reorder_buf[i].yuv_data = NULL;
                if (enqueue_pending_frame(s, &plans[1u + i], byuv, bpts,
                                          next_reordered_dts(s, bpts)) != 0) {
                    free(anchor_yuv);
                    return -ENOSPC;
                }
            }
            s->reorder_count = 0u;
        }
        rn_vk_venc_frame_plan_t idr_plan;
        if (rn_vk_venc_gop_plan_minigop(&s->gop, 0u, true, &idr_plan, 1u) != 1u) {
            free(anchor_yuv);
            return -EIO;
        }
        return enqueue_pending_frame(s, &idr_plan, anchor_yuv, anchor_pts,
                                     next_reordered_dts(s, anchor_pts));
    }

    // Normal P-anchor closing s->reorder_count buffered B-frames.
    const uint32_t b_cnt = s->reorder_count;
    rn_vk_venc_frame_plan_t plans[4];
    const uint32_t n = rn_vk_venc_gop_plan_minigop(&s->gop, b_cnt, false, plans, 4u);
    if (n != 1u + b_cnt) { free(anchor_yuv); return -EIO; }
    if (enqueue_pending_frame(s, &plans[0], anchor_yuv, anchor_pts,
                              next_reordered_dts(s, anchor_pts)) != 0)
        return -ENOSPC;
    for (uint32_t i = 0; i < b_cnt; i++) {
        uint8_t *byuv = s->reorder_buf[i].yuv_data;
        const int64_t bpts = s->reorder_buf[i].pts;
        s->reorder_buf[i].yuv_data = NULL;
        if (enqueue_pending_frame(s, &plans[1u + i], byuv, bpts,
                                  next_reordered_dts(s, bpts)) != 0)
            return -ENOSPC;
    }
    s->reorder_count = 0u;
    return 0;
}

static int encode_next_pending(rn_vk_venc_session_t *s, rn_vk_venc_frame_out_t *out_frame) {
    if (s->pending_count == 0u) return 0;
    rn_vk_venc_pending_enc_t item = s->pending_q[s->pending_head];
    s->pending_q[s->pending_head].yuv_data = NULL;
    s->pending_head = (s->pending_head + 1u) % RN_VENC_PENDING_CAP;
    s->pending_count--;

    rn_vk_venc_ring_slot_t *slot = &s->slots[0];
    memcpy(slot->upload_ptr, item.yuv_data, s->upload_size);
    free(item.yuv_data);

    int rc = submit_slot_work(s, 0u, &item.plan, NULL, item.pts, item.dts);
    if (rc != 0) return rc;
    return reap_slot(s, 0u, out_frame);
}

static int encode_reordered_yuv(rn_vk_venc_session_t *s, uint8_t *owned_yuv,
                                int64_t pts, bool force_keyframe,
                                rn_vk_venc_frame_out_t *out_frame) {
    out_frame->bitstream_size = 0u;
    const uint64_t disp_idx = s->input_frame_count++;
    s->pts_ring[disp_idx & 15u] = pts;

    const bool periodic_idr = (s->gop.gop_length > 0u && (disp_idx % s->gop.gop_length) == 0ull);
    const bool is_idr = force_keyframe || s->gop.active_ref_slot < 0 || periodic_idr;

    if (is_idr) {
        int rc = flush_reorder_group(s, owned_yuv, pts, true);
        if (rc != 0) return rc;
        int got = encode_next_pending(s, out_frame);
        return (got < 0) ? got : 0;
    }

    if (s->reorder_count < s->cfg.max_b_frames) {
        s->reorder_buf[s->reorder_count].yuv_data = owned_yuv;
        s->reorder_buf[s->reorder_count].pts = pts;
        s->reorder_count++;
        if (s->pending_count > 0u) {
            int got = encode_next_pending(s, out_frame);
            return (got < 0) ? got : 0;
        }
        return 0;
    }

    int rc = flush_reorder_group(s, owned_yuv, pts, false);
    if (rc != 0) return rc;
    int got = encode_next_pending(s, out_frame);
    return (got < 0) ? got : 0;
}

int rn_vk_venc_encode_frame(rn_vk_venc_session_t *s,
                            const rn_vk_venc_frame_in_t *in_frame,
                            rn_vk_venc_frame_out_t *out_frame) {
    if (!s || !in_frame || !out_frame || !in_frame->y_plane || !in_frame->uv_plane || !out_frame->bitstream)
        return -EINVAL;
    if (in_frame->width != s->cfg.width || in_frame->height != s->cfg.height ||
        in_frame->bit_depth != s->cfg.bit_depth ||
        !nv12_input_strides_ok(s, in_frame))
        return -EINVAL;

    // The synchronous path uses ring slot 0; do not mix it with queued async work.
    if (s->ring_in_flight > 0u) return -EBUSY;

    if (s->cfg.max_b_frames > 0u) {
        uint8_t *yuv = (uint8_t *)malloc(s->upload_size);
        if (!yuv) return -ENOMEM;
        pack_nv12_to_buf(s, in_frame, yuv);
        return encode_reordered_yuv(s, yuv, in_frame->pts, in_frame->force_keyframe, out_frame);
    }

    rn_vk_venc_ring_slot_t *slot = &s->slots[0];
    pack_nv12_to_buf(s, in_frame, (uint8_t *)slot->upload_ptr);
    const rn_vk_venc_frame_plan_t plan = rn_vk_venc_gop_next(&s->gop, in_frame->force_keyframe);

    int rc = submit_slot_work(s, 0u, &plan, NULL, in_frame->pts, in_frame->pts);
    if (rc != 0) return rc;
    int got = reap_slot(s, 0u, out_frame);
    return (got < 0) ? got : 0;
}

int rn_vk_venc_encode_frame_rgb(rn_vk_venc_session_t *s,
                                const rn_vk_venc_rgb_frame_in_t *in_frame,
                                rn_vk_venc_frame_out_t *out_frame) {
    if (!s || !in_frame || !out_frame || !in_frame->rgb_plane || !out_frame->bitstream)
        return -EINVAL;
    if (in_frame->width != s->cfg.width || in_frame->height != s->cfg.height ||
        in_frame->rgb_stride < (size_t)s->cfg.width * 4u)
        return -EINVAL;

    if (s->ring_in_flight > 0u) return -EBUSY;

    if (s->cfg.max_b_frames > 0u) {
        uint8_t *yuv = (uint8_t *)malloc(s->upload_size);
        if (!yuv) return -ENOMEM;
        int rc = run_gpu_csc_only(s, in_frame, yuv);
        if (rc != 0) { free(yuv); return rc; }
        return encode_reordered_yuv(s, yuv, in_frame->pts, in_frame->force_keyframe, out_frame);
    }

    rn_vk_venc_ring_slot_t *slot = &s->slots[0];
    rn_venc_csc_dispatch_t disp;
    memset(&disp, 0, sizeof(disp));
    if (prepare_rgb_csc_input(s, slot, in_frame, &disp) != 0) {
        cpu_rgb_to_yuv_into_buf(s, in_frame, (uint8_t *)slot->upload_ptr);
    }

    const rn_vk_venc_frame_plan_t plan = rn_vk_venc_gop_next(&s->gop, in_frame->force_keyframe);
    int rc = submit_slot_work(s, 0u, &plan, disp.enabled ? &disp : NULL, in_frame->pts, in_frame->pts);
    if (rc != 0) {
        clear_slot_tmp_import(s->ctx, slot);
        return rc;
    }
    int got = reap_slot(s, 0u, out_frame);
    return (got < 0) ? got : 0;
}

int rn_vk_venc_submit_frame_async(rn_vk_venc_session_t *s,
                                  const rn_vk_venc_frame_in_t *in_frame,
                                  rn_vk_venc_frame_out_t *out_ready_frame) {
    if (!s || !in_frame || !in_frame->y_plane || !in_frame->uv_plane)
        return -EINVAL;
    if (in_frame->width != s->cfg.width || in_frame->height != s->cfg.height ||
        in_frame->bit_depth != s->cfg.bit_depth ||
        !nv12_input_strides_ok(s, in_frame))
        return -EINVAL;
    if (s->cfg.max_b_frames > 0u)
        return -ENOTSUP;

    int reaped = 0;
    if (s->ring_in_flight >= RN_VENC_RING_SLOTS) {
        if (!out_ready_frame || !out_ready_frame->bitstream) return -EINVAL;
        reaped = reap_slot(s, s->ring_reap_idx, out_ready_frame);
        if (reaped < 0) return reaped;
        s->ring_reap_idx = (s->ring_reap_idx + 1u) % RN_VENC_RING_SLOTS;
        s->ring_in_flight--;
    }

    const uint32_t slot_idx = s->ring_submit_idx;
    int rc = ensure_ring_slot(s, slot_idx);
    if (rc != 0) return rc;

    rn_vk_venc_ring_slot_t *slot = &s->slots[slot_idx];
    pack_nv12_to_buf(s, in_frame, (uint8_t *)slot->upload_ptr);
    const rn_vk_venc_frame_plan_t plan = rn_vk_venc_gop_next(&s->gop, in_frame->force_keyframe);
    rc = submit_slot_work(s, slot_idx, &plan, NULL, in_frame->pts, in_frame->pts);
    if (rc != 0) return rc;

    s->ring_submit_idx = (s->ring_submit_idx + 1u) % RN_VENC_RING_SLOTS;
    s->ring_in_flight++;
    return reaped;
}

int rn_vk_venc_flush_next(rn_vk_venc_session_t *s,
                          bool flush_reorder,
                          rn_vk_venc_frame_out_t *out_frame) {
    if (!s || !out_frame || !out_frame->bitstream) return -EINVAL;
    out_frame->bitstream_size = 0u;

    // 1. Drain any in-flight async ring slots first.
    if (s->ring_in_flight > 0u) {
        int got = reap_slot(s, s->ring_reap_idx, out_frame);
        if (got < 0) return got;
        s->ring_reap_idx = (s->ring_reap_idx + 1u) % RN_VENC_RING_SLOTS;
        s->ring_in_flight--;
        return got;
    }

    // 2. Drain any ready coding-order B/P frames from pending_q.
    if (s->pending_count > 0u) {
        return encode_next_pending(s, out_frame);
    }

    // 3. On EOS flush, promote buffered B-frames into a final mini-GOP (last becomes P anchor).
    if (flush_reorder && s->reorder_count > 0u) {
        const uint32_t b_cnt = s->reorder_count - 1u;
        rn_vk_venc_frame_plan_t plans[4];
        const uint32_t n = rn_vk_venc_gop_plan_minigop(&s->gop, b_cnt, false, plans, 4u);
        if (n != 1u + b_cnt) return -EIO;
        rn_vk_venc_reorder_item_t last = s->reorder_buf[b_cnt];
        s->reorder_buf[b_cnt].yuv_data = NULL;
        int rc = enqueue_pending_frame(s, &plans[0], last.yuv_data, last.pts,
                                       next_reordered_dts(s, last.pts));
        if (rc != 0) return rc;
        for (uint32_t i = 0; i < b_cnt; i++) {
            uint8_t *byuv = s->reorder_buf[i].yuv_data;
            const int64_t bpts = s->reorder_buf[i].pts;
            s->reorder_buf[i].yuv_data = NULL;
            rc = enqueue_pending_frame(s, &plans[1u + i], byuv, bpts,
                                       next_reordered_dts(s, bpts));
            if (rc != 0) return rc;
        }
        s->reorder_count = 0u;
        return encode_next_pending(s, out_frame);
    }

    return 0;
}
