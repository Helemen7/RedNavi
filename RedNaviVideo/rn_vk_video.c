// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Written by darrenintr for RedNavi_navi33; ported to the RX 7800 XT tree on 2026-12-07.
//
// RedNaviVideo: Vulkan Video (RADV VCN 4.0) hardware decode backend.
// - Pure BSD-3 bitstream helpers (avcC / hvcC / av1C / vpcC & AVCC/HVCC -> Annex-B).
// - Dynamically loads LGPL FFmpeg libraries matching the build headers at runtime
//   (no link-time FFmpeg dependency; user-replaceable shared libraries).
// - Supports borrowing RedNaviMTL's open RADV VkDevice (zero extra hardware VMIDs)
//   as well as opening a standalone RADV decode probe device.

#include "rn_vk_video.h"
#include "rn_video_layout.h"
#include "../RedNavi/rn_uapi.h"
#include <CoreFoundation/CoreFoundation.h>

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(RN_HAVE_FFMPEG_HEADERS) && RN_HAVE_FFMPEG_HEADERS
#include <vulkan/vulkan.h>
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#endif

// -----------------------------------------------------------------------------
// Pure host-testable bitstream helpers (BSD-3-Clause)
// -----------------------------------------------------------------------------

static uint16_t rn_read_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rn_read_ben(const uint8_t *p, uint8_t n) {
    uint32_t v = 0;
    for (uint8_t i = 0; i < n; i++) {
        v = (v << 8) | (uint32_t)p[i];
    }
    return v;
}

static int rn_append_annexb_nalu(const uint8_t *nalu, size_t nalu_len,
                                 uint8_t *out, size_t cap, size_t *pos_io) {
    static const uint8_t startcode[4] = {0x00, 0x00, 0x00, 0x01};
    if (nalu_len > SIZE_MAX - 4 || *pos_io > SIZE_MAX - (4 + nalu_len)) {
        return -EINVAL;
    }
    size_t needed = *pos_io + 4 + nalu_len;
    if (out != NULL) {
        if (needed > cap) return -ENOSPC;
        memcpy(out + *pos_io, startcode, 4);
        if (nalu_len > 0) memcpy(out + *pos_io + 4, nalu, nalu_len);
    }
    *pos_io = needed;
    return 0;
}

int rn_vk_video_parse_extradata(rn_vk_video_codec_t codec,
                                const uint8_t *extradata, size_t extradata_size,
                                uint8_t *annexb_out, size_t annexb_cap,
                                rn_vk_video_extradata_info_t *info_out) {
    if (!extradata || extradata_size == 0) return -EINVAL;

    rn_vk_video_extradata_info_t info;
    memset(&info, 0, sizeof(info));

    if (codec == RN_VDEC_H264) {
        if (extradata_size < 7 || extradata[0] != 1) return -EINVAL;
        info.profile_idc = extradata[1];
        info.level_idc = extradata[3];
        info.nal_length_size = (uint8_t)((extradata[4] & 0x03u) + 1u);
        uint32_t sps_count = (uint32_t)(extradata[5] & 0x1fu);
        info.sps_count = sps_count;

        size_t pos = 6;
        size_t out_pos = 0;
        for (uint32_t i = 0; i < sps_count; i++) {
            if (pos + 2 > extradata_size) return -EINVAL;
            uint16_t len = rn_read_be16(extradata + pos);
            pos += 2;
            if (len == 0 || pos + len > extradata_size) return -EINVAL;
            int rc = rn_append_annexb_nalu(extradata + pos, len, annexb_out, annexb_cap, &out_pos);
            if (rc < 0) return rc;
            pos += len;
        }
        if (pos >= extradata_size) return -EINVAL;
        uint32_t pps_count = (uint32_t)extradata[pos++];
        info.pps_count = pps_count;
        for (uint32_t i = 0; i < pps_count; i++) {
            if (pos + 2 > extradata_size) return -EINVAL;
            uint16_t len = rn_read_be16(extradata + pos);
            pos += 2;
            if (len == 0 || pos + len > extradata_size) return -EINVAL;
            int rc = rn_append_annexb_nalu(extradata + pos, len, annexb_out, annexb_cap, &out_pos);
            if (rc < 0) return rc;
            pos += len;
        }
        info.annexb_header_bytes = out_pos;
        if (info_out) *info_out = info;
        return 0;
    }

    if (codec == RN_VDEC_HEVC) {
        if (extradata_size < 23) return -EINVAL;
        info.profile_idc = (uint8_t)(extradata[1] & 0x1fu);
        info.level_idc = extradata[12];
        info.nal_length_size = (uint8_t)((extradata[21] & 0x03u) + 1u);
        uint8_t num_arrays = extradata[22];

        size_t pos = 23;
        size_t out_pos = 0;
        for (uint8_t a = 0; a < num_arrays; a++) {
            if (pos + 3 > extradata_size) return -EINVAL;
            uint8_t nalu_type = (uint8_t)(extradata[pos] & 0x3fu);
            uint16_t num_nalus = rn_read_be16(extradata + pos + 1);
            pos += 3;
            for (uint16_t i = 0; i < num_nalus; i++) {
                if (pos + 2 > extradata_size) return -EINVAL;
                uint16_t len = rn_read_be16(extradata + pos);
                pos += 2;
                if (len == 0 || pos + len > extradata_size) return -EINVAL;
                if (nalu_type == 32) info.vps_count++;
                else if (nalu_type == 33) info.sps_count++;
                else if (nalu_type == 34) info.pps_count++;
                int rc = rn_append_annexb_nalu(extradata + pos, len, annexb_out, annexb_cap, &out_pos);
                if (rc < 0) return rc;
                pos += len;
            }
        }
        info.annexb_header_bytes = out_pos;
        if (info_out) *info_out = info;
        return 0;
    }

    if (codec == RN_VDEC_AV1) {
        // AV1CodecConfigurationRecord: marker bit (0x80) in byte 0, seq_profile & seq_level_idx_0 in byte 1.
        if (extradata_size < 4 || (extradata[0] & 0x80u) == 0) return -EINVAL;
        info.nal_length_size = 0;
        info.profile_idc = (uint8_t)((extradata[1] >> 5) & 0x07u);
        info.level_idc = (uint8_t)(extradata[1] & 0x1fu);
        info.annexb_header_bytes = 0;
        if (info_out) *info_out = info;
        return 0;
    }

    if (codec == RN_VDEC_VP9) {
        if (extradata_size < 4) return -EINVAL;
        info.nal_length_size = 0;
        info.profile_idc = extradata[0];
        info.level_idc = extradata[1];
        info.annexb_header_bytes = 0;
        if (info_out) *info_out = info;
        return 0;
    }

    return -EINVAL;
}

int rn_vk_video_length_prefixed_to_annexb(const uint8_t *src, size_t src_size,
                                          uint8_t nal_length_size,
                                          uint8_t *dst, size_t dst_cap,
                                          uint32_t *slice_offsets_out, uint32_t max_slices,
                                          uint32_t *slice_count_out) {
    if (slice_count_out) *slice_count_out = 0;
    if (!src && src_size > 0) return -EINVAL;
    if (src_size == 0) return 0;

    if (nal_length_size == 0) {
        if (src_size > (size_t)INT_MAX) return -EINVAL;
        if (dst) {
            if (dst_cap < src_size) return -ENOSPC;
            memcpy(dst, src, src_size);
        }
        if (slice_offsets_out && max_slices > 0) slice_offsets_out[0] = 0;
        if (slice_count_out) *slice_count_out = 1;
        return (int)src_size;
    }

    if (nal_length_size < 1 || nal_length_size > 4) return -EINVAL;

    size_t pos = 0;
    size_t out_pos = 0;
    uint32_t slices = 0;

    while (pos < src_size) {
        if (src_size - pos < nal_length_size) return -EINVAL;
        uint32_t nalu_len = rn_read_ben(src + pos, nal_length_size);
        pos += nal_length_size;
        if (nalu_len == 0 || (size_t)nalu_len > src_size - pos) return -EINVAL;
        if (out_pos > (size_t)INT_MAX) return -EINVAL;

        if (slice_offsets_out && slices < max_slices) {
            slice_offsets_out[slices] = (uint32_t)out_pos;
        }
        slices++;

        int rc = rn_append_annexb_nalu(src + pos, (size_t)nalu_len, dst, dst_cap, &out_pos);
        if (rc < 0) return rc;
        pos += nalu_len;
    }

    if (out_pos > (size_t)INT_MAX) return -EINVAL;
    if (slice_count_out) *slice_count_out = slices;
    return (int)out_pos;
}

// -----------------------------------------------------------------------------
// Runtime Vulkan Video + dynamic LGPL FFmpeg backend
// -----------------------------------------------------------------------------

#if defined(RN_HAVE_FFMPEG_HEADERS) && RN_HAVE_FFMPEG_HEADERS

typedef struct {
    void *lavu;
    void *lavc;
    int   loaded;
    char  load_err[192];

    AVBufferRef *(*av_hwdevice_ctx_alloc)(enum AVHWDeviceType type);
    int (*av_hwdevice_ctx_init)(AVBufferRef *ref);
    int (*av_hwframe_transfer_data)(AVFrame *dst, const AVFrame *src, int flags);
    AVFrame *(*av_frame_alloc)(void);
    void (*av_frame_free)(AVFrame **frame);
    void (*av_frame_unref)(AVFrame *frame);
    void (*av_frame_move_ref)(AVFrame *dst, AVFrame *src);
    int (*av_frame_ref)(AVFrame *dst, const AVFrame *src);
    AVBufferRef *(*av_buffer_create)(uint8_t *data, size_t size,
                                     void (*free)(void *opaque, uint8_t *data),
                                     void *opaque, int flags);
    AVBufferRef *(*av_buffer_ref)(const AVBufferRef *buf);
    void (*av_buffer_unref)(AVBufferRef **buf);
    void *(*av_mallocz)(size_t size);
    void (*av_freep)(void *ptr);
    void (*av_log_set_level)(int level);

    const AVCodecHWConfig *(*avcodec_get_hw_config)(const AVCodec *, int);
    const AVCodec *(*avcodec_find_decoder)(enum AVCodecID id);
    AVCodecContext *(*avcodec_alloc_context3)(const AVCodec *codec);
    int (*avcodec_open2)(AVCodecContext *avctx, const AVCodec *codec, AVDictionary **options);
    void (*avcodec_free_context)(AVCodecContext **avctx);
    int (*avcodec_send_packet)(AVCodecContext *avctx, const AVPacket *avpkt);
    int (*avcodec_receive_frame)(AVCodecContext *avctx, AVFrame *frame);
    int (*avcodec_default_get_buffer2)(AVCodecContext *avctx, AVFrame *frame, int flags);
    void (*avcodec_flush_buffers)(AVCodecContext *avctx);
    AVPacket *(*av_packet_alloc)(void);
    void (*av_packet_free)(AVPacket **pkt);
    void (*av_packet_unref)(AVPacket *pkt);
} rn_ff_api_t;

#define RN_VIDEO_HOST_CACHE_MAX    24u
#define RN_VIDEO_HOST_CACHE_BUDGET (512u * 1024u * 1024u)

typedef struct {
    uintptr_t       start;
    size_t          span;
    void           *owner;
    void          (*release)(void *);
    VkBuffer        buf;
    VkDeviceMemory  mem;
    uint64_t        last_used;
    bool            in_use;
} rn_video_host_entry_t;

#define RN_VIDEO_TWIN_CACHE_MAX    32u
#define RN_VIDEO_TWIN_CACHE_BUDGET (896ull * 1024ull * 1024ull)

typedef int (*pfn_rn_bridge_bo_token_from_fd_t)(int fd, uint64_t *hi, uint64_t *lo, uint64_t *size);
typedef int (*pfn_rn_bridge_share_publish_t)(const struct rn_uc_share_publish *in,
                                             struct rn_uc_share_publish_result *out);

typedef struct {
    uint32_t                  surface_id;
    uint32_t                  fourcc;
    uint32_t                  width;
    uint32_t                  height;
    void                     *owner;
    void                    (*release)(void *);
    VkBuffer                  buf;
    VkDeviceMemory            mem;
    size_t                    alloc_bytes;
    uint64_t                  token_hi;
    uint64_t                  token_lo;
    struct rn_uc_share_layout layout;
    uint64_t                  last_used;
    uint32_t                  consumer_ok;
    uint32_t                  last_lookups;
    uint32_t                  stale_without_lookup;
    bool                      published;
    bool                      host_stale;
} rn_video_twin_entry_t;

struct rn_vk_video_ctx {
    rn_vk_video_caps_t caps;
    rn_ff_api_t        ff;
    AVBufferRef       *hw_dev_ref;
    bool               owns_vk;

    // Vulkan handles (owned when opened via rn_vk_video_open(), borrowed via open_shared())
    void *vk_lib;
    PFN_vkGetInstanceProcAddr gipa;
    VkInstance        vk_inst;
    VkPhysicalDevice  vk_pd;
    VkDevice          vk_dev;
    PFN_vkDestroyDevice   vkDestroyDevice;
    PFN_vkDestroyInstance vkDestroyInstance;
    const char       *owned_dev_exts[16];
    uint32_t          owned_dev_ext_count;
    VkPhysicalDeviceFeatures2                    owned_feat2;
    VkPhysicalDeviceVulkan11Features             owned_f11;
    VkPhysicalDeviceVulkan12Features             owned_f12;
    VkPhysicalDeviceVulkan13Features             owned_f13;
    VkPhysicalDeviceVideoMaintenance1FeaturesKHR owned_vm1;
    VkPhysicalDeviceVideoDecodeVP9FeaturesKHR owned_vp9;
    size_t            host_addr_align, host_size_align;

    // Direct persistent-host-import Vulkan transfer dispatch
    bool              direct_xfer_ready;
    VkPhysicalDeviceMemoryProperties mem_props;
    VkQueue           tx_queue;
    PFN_vkGetDeviceQueue                     vkGetDeviceQueue;
    PFN_vkCreateCommandPool                  vkCreateCommandPool;
    PFN_vkDestroyCommandPool                 vkDestroyCommandPool;
    PFN_vkResetCommandPool                   vkResetCommandPool;
    PFN_vkAllocateCommandBuffers             vkAllocateCommandBuffers;
    PFN_vkBeginCommandBuffer                 vkBeginCommandBuffer;
    PFN_vkEndCommandBuffer                   vkEndCommandBuffer;
    PFN_vkCmdPipelineBarrier2                vkCmdPipelineBarrier2;
    PFN_vkCmdCopyImageToBuffer               vkCmdCopyImageToBuffer;
    PFN_vkCmdCopyBuffer                      vkCmdCopyBuffer;
    PFN_vkQueueSubmit2                       vkQueueSubmit2;
    PFN_vkCreateFence                        vkCreateFence;
    PFN_vkDestroyFence                       vkDestroyFence;
    PFN_vkWaitForFences                      vkWaitForFences;
    PFN_vkResetFences                        vkResetFences;
    PFN_vkWaitSemaphores                     vkWaitSemaphores;
    PFN_vkCreateBuffer                       vkCreateBuffer;
    PFN_vkDestroyBuffer                      vkDestroyBuffer;
    PFN_vkGetBufferMemoryRequirements        vkGetBufferMemoryRequirements;
    PFN_vkAllocateMemory                     vkAllocateMemory;
    PFN_vkFreeMemory                         vkFreeMemory;
    PFN_vkBindBufferMemory                   vkBindBufferMemory;
    PFN_vkMapMemory                          vkMapMemory;
    PFN_vkUnmapMemory                        vkUnmapMemory;
    PFN_vkInvalidateMappedMemoryRanges       vkInvalidateMappedMemoryRanges;
    PFN_vkGetMemoryHostPointerPropertiesEXT  vkGetMemoryHostPointerPropertiesEXT;
    bool                                     vram_share_ready;
    PFN_vkGetMemoryFdKHR                     vkGetMemoryFdKHR;
    pfn_rn_bridge_bo_token_from_fd_t         bridge_token_from_fd;
    pfn_rn_bridge_share_publish_t            bridge_share_publish;
};

struct rn_vk_video_session {
    rn_vk_video_ctx_t   *ctx;
    rn_vk_video_config_t cfg;
    pthread_mutex_t      lock;
    AVCodecContext      *avctx;
    AVPacket            *pkt;
    AVFrame             *hw_frame;
    AVFrame             *sw_frame;
    AVFrame             *early_frame;       // the picture FFmpeg allocated for the packet being decoded, output at once (see rn_vk_get_buffer2)
    rn_vk_video_picture_fn picture_output;
    void                *picture_ctx;
    uint8_t             *pkt_buf;
    size_t               pkt_cap;

    // Dedicated transfer state (independent of decode lock for decode/download overlap)
    pthread_mutex_t       xfer_lock;
    AVFrame              *xfer_sw_frame;
    VkCommandPool         xfer_pool;
    VkCommandBuffer       xfer_cmd;
    VkFence               xfer_fence;
    VkBuffer              xfer_bounce_buf;
    VkDeviceMemory        xfer_bounce_mem;
    uint8_t              *xfer_bounce_map;
    size_t                xfer_bounce_size;
    bool                  xfer_bounce_coherent;
    bool                  xfer_bounce_failed;
    VkBuffer              xfer_vram_buf;
    VkDeviceMemory        xfer_vram_mem;
    size_t                xfer_vram_size;
    bool                  xfer_vram_failed;
    bool                  xfer_vk_init;
    bool                  xfer_vk_failed;
    rn_video_host_entry_t host_cache[RN_VIDEO_HOST_CACHE_MAX];
    size_t                host_cache_bytes;
    uint64_t              host_cache_tick;
    uint64_t              host_cache_hits;
    uint64_t              host_cache_misses;
    rn_video_twin_entry_t twin_cache[RN_VIDEO_TWIN_CACHE_MAX];
    size_t                twin_cache_bytes;
    uint64_t              twin_cache_tick;
    VkBufferCopy         *row_copy_scratch;
    size_t                row_copy_cap;
};

typedef struct {
    void                         *frame_opaque;
    rn_vk_video_opaque_release_fn release_fn;
} rn_opaque_box_t;

static void rn_opaque_box_free(void *unused, uint8_t *data) {
    (void)unused;
    rn_opaque_box_t *box = (rn_opaque_box_t *)data;
    if (box) {
        if (box->release_fn) box->release_fn(box->frame_opaque);
        free(box);
    }
}

static bool rn_try_open_ff_pair(rn_ff_api_t *ff, const char *dir) {
    if (!dir || !dir[0]) return false;
    char avu_path[1024];
    char avc_path[1024];
    snprintf(avu_path, sizeof(avu_path), "%s/libavutil.%d.dylib", dir, LIBAVUTIL_VERSION_MAJOR);
    snprintf(avc_path, sizeof(avc_path), "%s/libavcodec.%d.dylib", dir, LIBAVCODEC_VERSION_MAJOR);
    if (access(avu_path, R_OK) != 0 || access(avc_path, R_OK) != 0) return false;

    void *lavu = dlopen(avu_path, RTLD_NOW | RTLD_LOCAL);
    if (!lavu) {
        snprintf(ff->load_err, sizeof(ff->load_err), "dlopen libavutil failed: %s", dlerror());
        return false;
    }
    void *lavc = dlopen(avc_path, RTLD_NOW | RTLD_LOCAL);
    if (!lavc) {
        snprintf(ff->load_err, sizeof(ff->load_err), "dlopen libavcodec failed: %s", dlerror());
        dlclose(lavu);
        return false;
    }
    ff->lavu = lavu;
    ff->lavc = lavc;
    return true;
}

static void rn_self_vk_dir(char *out, size_t out_cap) {
    out[0] = '\0';
    Dl_info info;
    if (!dladdr((const void *)rn_self_vk_dir, &info) || !info.dli_fname) return;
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

static bool rn_load_ffmpeg(rn_ff_api_t *ff, const char *av_dir_override) {
    memset(ff, 0, sizeof(*ff));
    char bundle_vk[1024];
    rn_self_vk_dir(bundle_vk, sizeof(bundle_vk));

    const char *candidates[6];
    int n = 0;
    if (av_dir_override && av_dir_override[0]) candidates[n++] = av_dir_override;
    const char *env_vk = getenv("RN_VK_DIR");
    if (env_vk && env_vk[0]) candidates[n++] = env_vk;
    if (bundle_vk[0]) candidates[n++] = bundle_vk;
    candidates[n++] = "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk";
    candidates[n++] = "/Users/Shared/rednavi-video/lgpl-shared/lib";

    bool opened = false;
    for (int i = 0; i < n; i++) {
        if (rn_try_open_ff_pair(ff, candidates[i])) {
            opened = true;
            break;
        }
    }
    if (!opened) {
        if (!ff->load_err[0]) {
            snprintf(ff->load_err, sizeof(ff->load_err),
                     "libavcodec.%d / libavutil.%d not found", LIBAVCODEC_VERSION_MAJOR, LIBAVUTIL_VERSION_MAJOR);
        }
        return false;
    }

#define RN_RESOLVE_AV(lib, sym)                                                    \
    do {                                                                           \
        *(void **)(&ff->sym) = dlsym(lib, #sym);                                   \
        if (!ff->sym) {                                                            \
            snprintf(ff->load_err, sizeof(ff->load_err), "missing symbol %s", #sym); \
            dlclose(ff->lavc);                                                     \
            dlclose(ff->lavu);                                                     \
            ff->lavc = NULL;                                                       \
            ff->lavu = NULL;                                                       \
            return false;                                                          \
        }                                                                          \
    } while (0)

    RN_RESOLVE_AV(ff->lavu, av_hwdevice_ctx_alloc);
    RN_RESOLVE_AV(ff->lavu, av_hwdevice_ctx_init);
    RN_RESOLVE_AV(ff->lavu, av_hwframe_transfer_data);
    RN_RESOLVE_AV(ff->lavu, av_frame_alloc);
    RN_RESOLVE_AV(ff->lavu, av_frame_free);
    RN_RESOLVE_AV(ff->lavu, av_frame_unref);
    RN_RESOLVE_AV(ff->lavu, av_frame_move_ref);
    RN_RESOLVE_AV(ff->lavu, av_frame_ref);
    RN_RESOLVE_AV(ff->lavu, av_buffer_create);
    RN_RESOLVE_AV(ff->lavu, av_buffer_ref);
    RN_RESOLVE_AV(ff->lavu, av_buffer_unref);
    RN_RESOLVE_AV(ff->lavu, av_mallocz);
    RN_RESOLVE_AV(ff->lavu, av_freep);
    RN_RESOLVE_AV(ff->lavu, av_log_set_level);

    RN_RESOLVE_AV(ff->lavc, avcodec_get_hw_config);
    RN_RESOLVE_AV(ff->lavc, avcodec_find_decoder);
    RN_RESOLVE_AV(ff->lavc, avcodec_alloc_context3);
    RN_RESOLVE_AV(ff->lavc, avcodec_open2);
    RN_RESOLVE_AV(ff->lavc, avcodec_free_context);
    RN_RESOLVE_AV(ff->lavc, avcodec_send_packet);
    RN_RESOLVE_AV(ff->lavc, avcodec_receive_frame);
    RN_RESOLVE_AV(ff->lavc, avcodec_default_get_buffer2);
    RN_RESOLVE_AV(ff->lavc, avcodec_flush_buffers);
    RN_RESOLVE_AV(ff->lavc, av_packet_alloc);
    RN_RESOLVE_AV(ff->lavc, av_packet_free);
    RN_RESOLVE_AV(ff->lavc, av_packet_unref);
#undef RN_RESOLVE_AV

    if (!getenv("RN_VIDEO_DEBUG")) {
        ff->av_log_set_level(AV_LOG_ERROR);
    }
    ff->loaded = 1;
    return true;
}

static const enum AVCodecID rn_codec_ids[] = {
    [RN_VDEC_H264] = AV_CODEC_ID_H264, [RN_VDEC_HEVC] = AV_CODEC_ID_HEVC,
    [RN_VDEC_VP9] = AV_CODEC_ID_VP9, [RN_VDEC_AV1] = AV_CODEC_ID_AV1,
};

static void rn_probe_video_caps(rn_vk_video_ctx_t *ctx, VkInstance inst, VkPhysicalDevice pd,
                                PFN_vkGetInstanceProcAddr gipa, uint32_t ops,
                                const char *const *exts, uint32_t ext_count) {
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query =
        (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)gipa(inst, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    if (!query) return;
    const struct {
        VkVideoCodecOperationFlagBitsKHR op;
        const char *extension;
    } codecs[] = {
        [RN_VDEC_H264] = {VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME},
        [RN_VDEC_HEVC] = {VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME},
        [RN_VDEC_VP9] = {VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME},
        [RN_VDEC_AV1] = {VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME},
    };
    rn_vk_video_caps_t *caps = &ctx->caps;
    for (int c = 0; c < RN_VDEC_CODEC_COUNT; c++) {
        if (!(ops & codecs[c].op)) continue;
        uint32_t e = 0;
        while (e < ext_count && strcmp(exts[e], codecs[c].extension)) e++;
        if (e == ext_count) continue;
        const AVCodec *codec = ctx->ff.avcodec_find_decoder(rn_codec_ids[c]);
        if (!codec) continue;
        const AVCodecHWConfig *hw;
        int i = 0;
        while ((hw = ctx->ff.avcodec_get_hw_config(codec, i++)) &&
               hw->pix_fmt != AV_PIX_FMT_VULKAN) {}
        if (!hw) continue;

        for (unsigned depth = 8; depth <= 10; depth += 2) {
            if (c == RN_VDEC_H264 && depth != 8) continue;
            VkVideoDecodeH264ProfileInfoKHR h264 = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR,
                .stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH,
                .pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR};
            VkVideoDecodeH265ProfileInfoKHR hevc = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR,
                .stdProfileIdc = depth == 8 ? STD_VIDEO_H265_PROFILE_IDC_MAIN : STD_VIDEO_H265_PROFILE_IDC_MAIN_10};
            VkVideoDecodeVP9ProfileInfoKHR vp9 = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR,
                .stdProfile = depth == 8 ? STD_VIDEO_VP9_PROFILE_0 : STD_VIDEO_VP9_PROFILE_2};
            VkVideoDecodeAV1ProfileInfoKHR av1 = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR,
                .stdProfile = STD_VIDEO_AV1_PROFILE_MAIN};
            const void *profiles[] = {&h264, &hevc, &vp9, &av1};
            VkVideoComponentBitDepthFlagsKHR bits = depth == 8 ? VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR :
                                                                 VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
            VkVideoProfileInfoKHR profile = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, .pNext = profiles[c],
                .videoCodecOperation = codecs[c].op, .chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
                .lumaBitDepth = bits, .chromaBitDepth = bits};
            VkVideoDecodeH264CapabilitiesKHR ch = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR};
            VkVideoDecodeH265CapabilitiesKHR ce = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR};
            VkVideoDecodeVP9CapabilitiesKHR cv = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR};
            VkVideoDecodeAV1CapabilitiesKHR ca = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR};
            void *details[] = {&ch, &ce, &cv, &ca};
            VkVideoDecodeCapabilitiesKHR dec = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR, .pNext = details[c]};
            VkVideoCapabilitiesKHR cap = {.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, .pNext = &dec};
            if (query(pd, &profile, &cap) != VK_SUCCESS) continue;
            // Expose bounds common to all supported bit depths.
            if (!caps->max_width[c] || cap.maxCodedExtent.width < caps->max_width[c])
                caps->max_width[c] = cap.maxCodedExtent.width;
            if (!caps->max_height[c] || cap.maxCodedExtent.height < caps->max_height[c])
                caps->max_height[c] = cap.maxCodedExtent.height;
            if (!caps->max_dpb_slots[c] || cap.maxDpbSlots < caps->max_dpb_slots[c])
                caps->max_dpb_slots[c] = cap.maxDpbSlots;
            caps->codecs_mask |= 1u << c;
            if (depth == 8) caps->nv12_supported[c] = true;
            else caps->p010_supported[c] = true;
            caps->coincide_dpb[c] = !!(dec.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR);
            caps->distinct_dpb[c] = !!(dec.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR);
        }
    }
}

static int rn_init_ff_hwdevice(rn_vk_video_ctx_t *ctx,
                               void *instance,
                               void *physical_device,
                               void *device,
                               void *gipa,
                               int tx_qf,
                               int dec_qf,
                               uint32_t video_ops,
                               const char *const *enabled_exts,
                               uint32_t enabled_ext_count,
                               const VkPhysicalDeviceFeatures2 *features2) {
    AVBufferRef *hw_ref = ctx->ff.av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
    if (!hw_ref) return -ENOMEM;

    AVHWDeviceContext *dev_ctx = (AVHWDeviceContext *)hw_ref->data;
    AVVulkanDeviceContext *vk_hw = (AVVulkanDeviceContext *)dev_ctx->hwctx;

    vk_hw->get_proc_addr = (PFN_vkGetInstanceProcAddr)gipa;
    vk_hw->inst = (VkInstance)instance;
    vk_hw->phys_dev = (VkPhysicalDevice)physical_device;
    vk_hw->act_dev = (VkDevice)device;

    if (features2) {
        vk_hw->device_features = *features2;
    } else {
        vk_hw->device_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    }

    vk_hw->enabled_inst_extensions = NULL;
    vk_hw->nb_enabled_inst_extensions = 0;
    vk_hw->enabled_dev_extensions = enabled_exts;
    vk_hw->nb_enabled_dev_extensions = (int)enabled_ext_count;

    // Populate both deprecated fixed fields and qf[] so FFmpeg 7.1.1 checks pass cleanly.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    vk_hw->queue_family_index = -1;
    vk_hw->nb_graphics_queues = 0;
    vk_hw->queue_family_comp_index = tx_qf;
    vk_hw->nb_comp_queues = 1;
    vk_hw->queue_family_tx_index = tx_qf;
    vk_hw->nb_tx_queues = 1;
    vk_hw->queue_family_decode_index = dec_qf;
    vk_hw->nb_decode_queues = 1;
    vk_hw->queue_family_encode_index = -1;
    vk_hw->nb_encode_queues = 0;
#pragma clang diagnostic pop

    vk_hw->nb_qf = 0;
    vk_hw->qf[vk_hw->nb_qf++] = (AVVulkanDeviceQueueFamily){
        .idx = tx_qf,
        .num = 1,
        .flags = (VkQueueFlagBits)(VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT),
    };
    vk_hw->qf[vk_hw->nb_qf++] = (AVVulkanDeviceQueueFamily){
        .idx = dec_qf,
        .num = 1,
        .flags = VK_QUEUE_VIDEO_DECODE_BIT_KHR,
        .video_caps = (VkVideoCodecOperationFlagBitsKHR)video_ops,
    };


    int err = ctx->ff.av_hwdevice_ctx_init(hw_ref);
    if (err < 0) {
        ctx->ff.av_buffer_unref(&hw_ref);
        return err;
    }
    ctx->hw_dev_ref = hw_ref;
    ctx->gipa = (PFN_vkGetInstanceProcAddr)gipa;
    ctx->vk_inst = (VkInstance)instance;
    ctx->vk_pd = (VkPhysicalDevice)physical_device;
    ctx->vk_dev = (VkDevice)device;

    bool has_ext_host = false;
    for (uint32_t i = 0; i < enabled_ext_count; i++) {
        if (strcmp(enabled_exts[i], VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) continue;
        has_ext_host = true;
        PFN_vkGetPhysicalDeviceProperties2 get = (PFN_vkGetPhysicalDeviceProperties2)
            ctx->gipa(ctx->vk_inst, "vkGetPhysicalDeviceProperties2");
        if (!get) break;
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
        };
        VkPhysicalDeviceProperties2 props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &host,
        };
        get(ctx->vk_pd, &props);
        if (host.minImportedHostPointerAlignment <= SIZE_MAX &&
            props.properties.limits.minMemoryMapAlignment <= SIZE_MAX) {
            ctx->host_addr_align = (size_t)host.minImportedHostPointerAlignment;
            ctx->host_size_align = (size_t)props.properties.limits.minMemoryMapAlignment;
        }
        break;
    }

    const char *direct_env = getenv("RN_VIDEO_DIRECT_DOWNLOAD");
    const bool want_direct = !(direct_env && direct_env[0] == '0' && direct_env[1] == '\0');
    if (want_direct && has_ext_host && ctx->host_addr_align > 0 && ctx->host_size_align > 0) {
        PFN_vkGetDeviceProcAddr gdpa =
            (PFN_vkGetDeviceProcAddr)ctx->gipa(ctx->vk_inst, "vkGetDeviceProcAddr");
        PFN_vkGetPhysicalDeviceMemoryProperties getMemProps =
            (PFN_vkGetPhysicalDeviceMemoryProperties)ctx->gipa(ctx->vk_inst, "vkGetPhysicalDeviceMemoryProperties");
#define RN_RESOLVE_VK(fn)                                                                      \
        do {                                                                                   \
            ctx->fn = (PFN_##fn)(gdpa ? gdpa(ctx->vk_dev, #fn) : NULL);                        \
            if (!ctx->fn) ctx->fn = (PFN_##fn)ctx->gipa(ctx->vk_inst, #fn);                    \
        } while (0)
        RN_RESOLVE_VK(vkGetDeviceQueue);
        RN_RESOLVE_VK(vkCreateCommandPool);
        RN_RESOLVE_VK(vkDestroyCommandPool);
        RN_RESOLVE_VK(vkResetCommandPool);
        RN_RESOLVE_VK(vkAllocateCommandBuffers);
        RN_RESOLVE_VK(vkBeginCommandBuffer);
        RN_RESOLVE_VK(vkEndCommandBuffer);
        RN_RESOLVE_VK(vkCmdPipelineBarrier2);
        RN_RESOLVE_VK(vkCmdCopyImageToBuffer);
        RN_RESOLVE_VK(vkCmdCopyBuffer);
        RN_RESOLVE_VK(vkQueueSubmit2);
        RN_RESOLVE_VK(vkCreateFence);
        RN_RESOLVE_VK(vkDestroyFence);
        RN_RESOLVE_VK(vkWaitForFences);
        RN_RESOLVE_VK(vkResetFences);
        RN_RESOLVE_VK(vkWaitSemaphores);
        RN_RESOLVE_VK(vkCreateBuffer);
        RN_RESOLVE_VK(vkDestroyBuffer);
        RN_RESOLVE_VK(vkGetBufferMemoryRequirements);
        RN_RESOLVE_VK(vkAllocateMemory);
        RN_RESOLVE_VK(vkFreeMemory);
        RN_RESOLVE_VK(vkBindBufferMemory);
        RN_RESOLVE_VK(vkMapMemory);
        RN_RESOLVE_VK(vkUnmapMemory);
        RN_RESOLVE_VK(vkInvalidateMappedMemoryRanges);
        RN_RESOLVE_VK(vkGetMemoryHostPointerPropertiesEXT);
#undef RN_RESOLVE_VK
        if (getMemProps && ctx->vkGetDeviceQueue && ctx->vkCreateCommandPool &&
            ctx->vkDestroyCommandPool && ctx->vkResetCommandPool && ctx->vkAllocateCommandBuffers &&
            ctx->vkBeginCommandBuffer && ctx->vkEndCommandBuffer && ctx->vkCmdPipelineBarrier2 &&
            ctx->vkCmdCopyImageToBuffer && ctx->vkQueueSubmit2 && ctx->vkCreateFence &&
            ctx->vkDestroyFence && ctx->vkWaitForFences && ctx->vkResetFences &&
            ctx->vkWaitSemaphores && ctx->vkCreateBuffer && ctx->vkDestroyBuffer &&
            ctx->vkGetBufferMemoryRequirements && ctx->vkAllocateMemory && ctx->vkFreeMemory &&
            ctx->vkBindBufferMemory && ctx->vkGetMemoryHostPointerPropertiesEXT) {
            getMemProps(ctx->vk_pd, &ctx->mem_props);
            ctx->vkGetDeviceQueue(ctx->vk_dev, (uint32_t)tx_qf, 0, &ctx->tx_queue);
            if (ctx->tx_queue != VK_NULL_HANDLE) {
                ctx->direct_xfer_ready = true;
            }
        }
    }
    bool has_ext_fd = false, has_ext_dmabuf = false;
    for (uint32_t i = 0; i < enabled_ext_count; i++) {
        if (strcmp(enabled_exts[i], VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) == 0) has_ext_fd = true;
        else if (strcmp(enabled_exts[i], VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) == 0) has_ext_dmabuf = true;
    }
    if (ctx->direct_xfer_ready && has_ext_fd && has_ext_dmabuf) {
        PFN_vkGetDeviceProcAddr gdpa =
            (PFN_vkGetDeviceProcAddr)ctx->gipa(ctx->vk_inst, "vkGetDeviceProcAddr");
        ctx->vkGetMemoryFdKHR = (PFN_vkGetMemoryFdKHR)(gdpa ? gdpa(ctx->vk_dev, "vkGetMemoryFdKHR") : NULL);
        if (!ctx->vkGetMemoryFdKHR)
            ctx->vkGetMemoryFdKHR = (PFN_vkGetMemoryFdKHR)ctx->gipa(ctx->vk_inst, "vkGetMemoryFdKHR");
        void *icd_h = ctx->vk_lib;
        if (!icd_h) {
            char bdir[1024];
            rn_self_vk_dir(bdir, sizeof(bdir));
            char ipath[1200];
            snprintf(ipath, sizeof(ipath), "%s/libvulkan_radeon.dylib",
                     bdir[0] ? bdir : "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk");
            icd_h = dlopen(ipath, RTLD_NOLOAD | RTLD_LAZY);
        }
        if (icd_h) {
            ctx->bridge_token_from_fd =
                (pfn_rn_bridge_bo_token_from_fd_t)dlsym(icd_h, "rn_bridge_bo_token_from_fd");
            ctx->bridge_share_publish =
                (pfn_rn_bridge_share_publish_t)dlsym(icd_h, "rn_bridge_share_publish");
        }
        if (ctx->vkGetMemoryFdKHR && ctx->bridge_token_from_fd && ctx->bridge_share_publish) {
            ctx->vram_share_ready = true;
        }
    }
    return 0;
}

rn_vk_video_ctx_t *rn_vk_video_open_shared(const rn_vk_video_shared_device_t *shared,
                                           const char *av_dir_override,
                                           rn_vk_video_caps_t *caps_out) {
    if (caps_out) memset(caps_out, 0, sizeof(*caps_out));
    if (!shared || !shared->instance || !shared->physical_device ||
        !shared->device || !shared->gipa || shared->decode_queue_family < 0) {
        if (caps_out) snprintf(caps_out->status_reason, sizeof(caps_out->status_reason),
                               "shared Vulkan Video device info unavailable");
        return NULL;
    }

    rn_vk_video_ctx_t *ctx = (rn_vk_video_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->owns_vk = false;
    ctx->caps.icd_loaded = true;
    ctx->caps.transfer_queue_family = (uint32_t)(shared->tx_queue_family >= 0 ? shared->tx_queue_family : 0);
    ctx->caps.video_queue_family = (uint32_t)shared->decode_queue_family;

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)shared->gipa;
    PFN_vkGetPhysicalDeviceProperties getProps =
        (PFN_vkGetPhysicalDeviceProperties)gipa((VkInstance)shared->instance, "vkGetPhysicalDeviceProperties");
    if (getProps) {
        VkPhysicalDeviceProperties props;
        memset(&props, 0, sizeof(props));
        getProps((VkPhysicalDevice)shared->physical_device, &props);
        snprintf(ctx->caps.device_name, sizeof(ctx->caps.device_name), "%s", props.deviceName);
    }

    if (!rn_load_ffmpeg(&ctx->ff, av_dir_override)) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "%s", ctx->ff.load_err);
        if (caps_out) *caps_out = ctx->caps;
        free(ctx);
        return NULL;
    }

    int err = rn_init_ff_hwdevice(ctx,
                                  shared->instance,
                                  shared->physical_device,
                                  shared->device,
                                  shared->gipa,
                                  shared->tx_queue_family >= 0 ? shared->tx_queue_family : 0,
                                  shared->decode_queue_family,
                                  shared->video_codec_ops,
                                  shared->enabled_dev_extensions,
                                  shared->enabled_dev_extension_count,
                                  (const VkPhysicalDeviceFeatures2 *)shared->device_features2);
    if (err < 0) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "av_hwdevice_ctx_init(shared) failed (%d)", err);
        if (caps_out) *caps_out = ctx->caps;
        rn_vk_video_close(ctx);
        return NULL;
    }

    ctx->caps.device_opened = true;
    ctx->caps.has_video_queue = true;
    rn_probe_video_caps(ctx, shared->instance, shared->physical_device, gipa, shared->video_codec_ops,
                        shared->enabled_dev_extensions, shared->enabled_dev_extension_count);
    snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason), "ok (shared VkDevice)");
    if (caps_out) *caps_out = ctx->caps;
    return ctx;
}

static int rn_has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) return 1;
    }
    return 0;
}

rn_vk_video_ctx_t *rn_vk_video_open(const char *vk_dir_override, rn_vk_video_caps_t *caps_out) {
    if (caps_out) memset(caps_out, 0, sizeof(*caps_out));
    rn_vk_video_ctx_t *ctx = (rn_vk_video_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->owns_vk = true;

    const char *dir = vk_dir_override;
    if (!dir || !dir[0]) dir = getenv("RN_VK_DIR");
    char bundle_vk[1024];
    rn_self_vk_dir(bundle_vk, sizeof(bundle_vk));

    const char *dirs[4];
    int nd = 0;
    if (dir && dir[0]) dirs[nd++] = dir;
    if (bundle_vk[0]) dirs[nd++] = bundle_vk;
    dirs[nd++] = "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk";
    dirs[nd++] = "/Library/Application Support/RedNavi/vk";

    for (int i = 0; i < nd; i++) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/libvulkan_radeon.dylib", dirs[i]);
        if (access(path, R_OK) != 0) continue;
        ctx->vk_lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (ctx->vk_lib) {
            snprintf(ctx->caps.icd_path, sizeof(ctx->caps.icd_path), "%s", path);
            break;
        }
    }
    if (!ctx->vk_lib) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "libvulkan_radeon.dylib not found");
        if (caps_out) *caps_out = ctx->caps;
        free(ctx);
        return NULL;
    }

    ctx->gipa = (PFN_vkGetInstanceProcAddr)dlsym(ctx->vk_lib, "vk_icdGetInstanceProcAddr");
    typedef VkResult (*neg_fn_t)(uint32_t *);
    neg_fn_t neg = (neg_fn_t)dlsym(ctx->vk_lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (!ctx->gipa) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "vk_icdGetInstanceProcAddr missing");
        if (caps_out) *caps_out = ctx->caps;
        rn_vk_video_close(ctx);
        return NULL;
    }
    uint32_t ver = 5;
    if (neg) neg(&ver);
    ctx->caps.icd_loaded = true;

    PFN_vkCreateInstance createInst = (PFN_vkCreateInstance)ctx->gipa(NULL, "vkCreateInstance");
    if (!createInst) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason), "vkCreateInstance missing");
        if (caps_out) *caps_out = ctx->caps;
        rn_vk_video_close(ctx);
        return NULL;
    }

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "RedNaviVideo",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    if (createInst(&ici, NULL, &ctx->vk_inst) != VK_SUCCESS) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "vkCreateInstance(1.3) failed");
        if (caps_out) *caps_out = ctx->caps;
        rn_vk_video_close(ctx);
        return NULL;
    }

    ctx->vkDestroyInstance =
        (PFN_vkDestroyInstance)ctx->gipa(ctx->vk_inst, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices enumPds =
        (PFN_vkEnumeratePhysicalDevices)ctx->gipa(ctx->vk_inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties getProps =
        (PFN_vkGetPhysicalDeviceProperties)ctx->gipa(ctx->vk_inst, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties2 getQf2 =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties2)ctx->gipa(ctx->vk_inst, "vkGetPhysicalDeviceQueueFamilyProperties2");
    PFN_vkGetPhysicalDeviceFeatures2 getFeat2 =
        (PFN_vkGetPhysicalDeviceFeatures2)ctx->gipa(ctx->vk_inst, "vkGetPhysicalDeviceFeatures2");
    PFN_vkEnumerateDeviceExtensionProperties enumDevExt =
        (PFN_vkEnumerateDeviceExtensionProperties)ctx->gipa(ctx->vk_inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice createDev =
        (PFN_vkCreateDevice)ctx->gipa(ctx->vk_inst, "vkCreateDevice");

    uint32_t npd = 1;
    if (!enumPds || !getProps || !getQf2 || !getFeat2 || !enumDevExt || !createDev ||
        (enumPds(ctx->vk_inst, &npd, &ctx->vk_pd) != VK_SUCCESS && npd == 0) || npd == 0) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "no Vulkan physical device");
        if (caps_out) *caps_out = ctx->caps;
        rn_vk_video_close(ctx);
        return NULL;
    }

    VkPhysicalDeviceProperties props;
    memset(&props, 0, sizeof(props));
    getProps(ctx->vk_pd, &props);
    snprintf(ctx->caps.device_name, sizeof(ctx->caps.device_name), "%s", props.deviceName);

    uint32_t nq = 0;
    getQf2(ctx->vk_pd, &nq, NULL);
    if (nq > 16) nq = 16;
    VkQueueFamilyProperties2 qf2[16];
    VkQueueFamilyVideoPropertiesKHR qfv[16];
    memset(qf2, 0, sizeof(qf2));
    memset(qfv, 0, sizeof(qfv));
    for (uint32_t i = 0; i < nq; i++) {
        qfv[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
        qf2[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
        qf2[i].pNext = &qfv[i];
    }
    getQf2(ctx->vk_pd, &nq, qf2);

    int tx_qf = -1, dec_qf = -1;
    uint32_t vid_ops = 0;
    for (uint32_t i = 0; i < nq; i++) {
        VkQueueFlags fl = qf2[i].queueFamilyProperties.queueFlags;
        if (dec_qf < 0 && (fl & VK_QUEUE_VIDEO_DECODE_BIT_KHR) && qfv[i].videoCodecOperations) {
            dec_qf = (int)i;
            vid_ops = qfv[i].videoCodecOperations;
        }
        if ((fl & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) == (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) {
            if (tx_qf < 0 || !(fl & VK_QUEUE_GRAPHICS_BIT)) tx_qf = (int)i;
        }
    }

    if (dec_qf < 0 || tx_qf < 0) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "VCN decode queue unavailable in RADV (dec_qf=%d tx_qf=%d)", dec_qf, tx_qf);
        if (caps_out) *caps_out = ctx->caps;
        return ctx;
    }

    ctx->caps.transfer_queue_family = (uint32_t)tx_qf;
    ctx->caps.video_queue_family = (uint32_t)dec_qf;

    uint32_t n_ext = 0;
    enumDevExt(ctx->vk_pd, NULL, &n_ext, NULL);
    VkExtensionProperties *exts = n_ext ? (VkExtensionProperties *)calloc(n_ext, sizeof(*exts)) : NULL;
    if (exts) enumDevExt(ctx->vk_pd, NULL, &n_ext, exts);

    static const char *const kExts[] = {
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME,
        VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    };
    ctx->owned_dev_ext_count = 0;
    for (size_t i = 0; i < sizeof(kExts) / sizeof(kExts[0]); i++) {
        if (exts && rn_has_ext(exts, n_ext, kExts[i])) {
            ctx->owned_dev_exts[ctx->owned_dev_ext_count++] = kExts[i];
        }
    }
    int has_vm1 = exts ? rn_has_ext(exts, n_ext, VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME) : 0;
    bool has_vp9 = exts && rn_has_ext(exts, n_ext, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME);
    free(exts);

    VkPhysicalDeviceVideoMaintenance1FeaturesKHR qvm1 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR,
    };
    VkPhysicalDeviceVulkan13Features q13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = has_vm1 ? &qvm1 : NULL,
    };
    VkPhysicalDeviceVulkan12Features q12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &q13,
    };
    VkPhysicalDeviceVulkan11Features q11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &q12,
    };
    VkPhysicalDeviceFeatures2 qf2_feat = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &q11,
    };
    ctx->owned_vp9.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR;
    if (has_vp9) {
        ctx->owned_vp9.pNext = q13.pNext;
        q13.pNext = &ctx->owned_vp9;
    }
    getFeat2(ctx->vk_pd, &qf2_feat);
    if (!ctx->owned_vp9.videoDecodeVP9) vid_ops &= ~VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;

    if (!q12.timelineSemaphore || !q13.synchronization2) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "timelineSemaphore or synchronization2 unsupported");
        if (caps_out) *caps_out = ctx->caps;
        return ctx;
    }

    ctx->owned_f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    ctx->owned_f11.samplerYcbcrConversion = q11.samplerYcbcrConversion;

    ctx->owned_f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    ctx->owned_f12.timelineSemaphore = VK_TRUE;
    ctx->owned_f12.bufferDeviceAddress = q12.bufferDeviceAddress;
    ctx->owned_f12.hostQueryReset = q12.hostQueryReset;
    ctx->owned_f12.vulkanMemoryModel = q12.vulkanMemoryModel;
    ctx->owned_f12.vulkanMemoryModelDeviceScope = q12.vulkanMemoryModel ? q12.vulkanMemoryModelDeviceScope : 0;

    ctx->owned_f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    ctx->owned_f13.synchronization2 = VK_TRUE;
    ctx->owned_f13.maintenance4 = q13.maintenance4;

    ctx->owned_vm1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR;
    ctx->owned_vm1.videoMaintenance1 = has_vm1 ? qvm1.videoMaintenance1 : VK_FALSE;

    ctx->owned_f11.pNext = &ctx->owned_f12;
    ctx->owned_f12.pNext = &ctx->owned_f13;
    ctx->owned_f13.pNext = (has_vm1 && ctx->owned_vm1.videoMaintenance1) ? &ctx->owned_vm1 : NULL;
    if (ctx->owned_vp9.videoDecodeVP9) {
        ctx->owned_vp9.pNext = ctx->owned_f13.pNext;
        ctx->owned_f13.pNext = &ctx->owned_vp9;
    }
    ctx->owned_feat2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    ctx->owned_feat2.pNext = &ctx->owned_f11;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qcis[2];
    uint32_t nqc = 0;
    qcis[nqc++] = (VkDeviceQueueCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = (uint32_t)tx_qf,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    if (dec_qf != tx_qf) {
        qcis[nqc++] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = (uint32_t)dec_qf,
            .queueCount = 1,
            .pQueuePriorities = &prio,
        };
    }

    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &ctx->owned_feat2,
        .queueCreateInfoCount = nqc,
        .pQueueCreateInfos = qcis,
        .enabledExtensionCount = ctx->owned_dev_ext_count,
        .ppEnabledExtensionNames = ctx->owned_dev_exts,
    };
    if (createDev(ctx->vk_pd, &dci, NULL, &ctx->vk_dev) != VK_SUCCESS) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "vkCreateDevice for VCN decode failed");
        if (caps_out) *caps_out = ctx->caps;
        return ctx;
    }
    ctx->vkDestroyDevice =
        (PFN_vkDestroyDevice)ctx->gipa(ctx->vk_inst, "vkDestroyDevice");

    if (!rn_load_ffmpeg(&ctx->ff, NULL)) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "%s", ctx->ff.load_err);
        if (caps_out) *caps_out = ctx->caps;
        return ctx;
    }

    int err = rn_init_ff_hwdevice(ctx, ctx->vk_inst, ctx->vk_pd, ctx->vk_dev, (void *)ctx->gipa,
                                  tx_qf, dec_qf, vid_ops,
                                  ctx->owned_dev_exts, ctx->owned_dev_ext_count, &ctx->owned_feat2);
    if (err < 0) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "av_hwdevice_ctx_init(standalone) failed (%d)", err);
        if (caps_out) *caps_out = ctx->caps;
        return ctx;
    }

    ctx->caps.device_opened = true;
    ctx->caps.has_video_queue = true;
    rn_probe_video_caps(ctx, ctx->vk_inst, ctx->vk_pd, ctx->gipa, vid_ops, ctx->owned_dev_exts, ctx->owned_dev_ext_count);
    snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason), "ok");
    if (caps_out) *caps_out = ctx->caps;
    return ctx;
}

void rn_vk_video_close(rn_vk_video_ctx_t *ctx) {
    if (!ctx) return;
    if (ctx->hw_dev_ref && ctx->ff.av_buffer_unref) {
        ctx->ff.av_buffer_unref(&ctx->hw_dev_ref);
    }
    if (ctx->owns_vk) {
        if (ctx->vk_dev && ctx->vkDestroyDevice) {
            ctx->vkDestroyDevice(ctx->vk_dev, NULL);
            ctx->vk_dev = VK_NULL_HANDLE;
        }
        if (ctx->vk_inst && ctx->vkDestroyInstance) {
            ctx->vkDestroyInstance(ctx->vk_inst, NULL);
            ctx->vk_inst = VK_NULL_HANDLE;
        }
        if (ctx->vk_lib) {
            dlclose(ctx->vk_lib);
            ctx->vk_lib = NULL;
        }
    }
    // Keep libavcodec/libavutil loaded in-process to avoid dyld teardown hazards with shared threads/caches.
    free(ctx);
}

const rn_vk_video_caps_t *rn_vk_video_caps(const rn_vk_video_ctx_t *ctx) {
    return ctx ? &ctx->caps : NULL;
}

static enum AVPixelFormat rn_vk_get_format(AVCodecContext *avctx, const enum AVPixelFormat *pix_fmts) {
    (void)avctx;
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == AV_PIX_FMT_VULKAN) return AV_PIX_FMT_VULKAN;
    }
    return AV_PIX_FMT_NONE;
}

// The sessions serve VideoToolbox, whose clients put frames in presentation order themselves. FFmpeg would hold a decoded picture back until enough
// later ones arrive to know its place (the reorder queue); the last pictures of a clip, or a still picture, would then never come out. So each picture is
// output as soon as its packet is decoded, in decode order: get_buffer2 runs once per frame, for the packet being decoded, and keeps a reference to it.
static int rn_vk_get_buffer2(AVCodecContext *avctx, AVFrame *frame, int flags) {
    rn_vk_video_session_t *s = (rn_vk_video_session_t *)avctx->opaque;
    int rc = s->ctx->ff.avcodec_default_get_buffer2(avctx, frame, flags);
    if (rc >= 0 && !s->early_frame->buf[0] && s->ctx->ff.av_frame_ref(s->early_frame, frame) < 0) s->ctx->ff.av_frame_unref(s->early_frame);
    return rc;
}

int rn_vk_video_session_create(rn_vk_video_ctx_t *ctx, const rn_vk_video_config_t *cfg,
                               rn_vk_video_session_t **out_session) {
    if (out_session) *out_session = NULL;
    if (!ctx || !cfg || !out_session) return -EINVAL;
    if (!ctx->caps.has_video_queue || !ctx->hw_dev_ref || !ctx->ff.loaded) return -ENODEV;
    if ((unsigned)cfg->codec >= RN_VDEC_CODEC_COUNT ||
        cfg->extradata_size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
        (cfg->extradata_size && !cfg->extradata)) return -EINVAL;
    if (!(ctx->caps.codecs_mask & (1u << cfg->codec)) ||
        !cfg->width || cfg->width > ctx->caps.max_width[cfg->codec] ||
        !cfg->height || cfg->height > ctx->caps.max_height[cfg->codec]) return -ENOTSUP;

    const AVCodec *codec = ctx->ff.avcodec_find_decoder(rn_codec_ids[cfg->codec]);
    if (!codec) return -ENOTSUP;

    rn_vk_video_session_t *s = (rn_vk_video_session_t *)calloc(1, sizeof(*s));
    if (!s) return -ENOMEM;
    s->ctx = ctx;
    s->cfg = *cfg;
    s->cfg.extradata = NULL;
    s->cfg.extradata_size = 0;
    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_init(&s->xfer_lock, NULL);

    s->avctx = ctx->ff.avcodec_alloc_context3(codec);
    s->pkt = ctx->ff.av_packet_alloc();
    s->hw_frame = ctx->ff.av_frame_alloc();
    s->sw_frame = ctx->ff.av_frame_alloc();
    s->xfer_sw_frame = ctx->ff.av_frame_alloc();
    s->early_frame = ctx->ff.av_frame_alloc();
    if (!s->avctx || !s->pkt || !s->hw_frame || !s->sw_frame || !s->xfer_sw_frame || !s->early_frame) {
        rn_vk_video_session_destroy(s);
        return -ENOMEM;
    }

    s->avctx->width = (int)cfg->width;
    s->avctx->height = (int)cfg->height;
    s->avctx->thread_count = 1;
    s->avctx->extra_hw_frames = 4;
    s->avctx->flags |= AV_CODEC_FLAG_COPY_OPAQUE;
    s->avctx->get_format = rn_vk_get_format;
    s->avctx->get_buffer2 = rn_vk_get_buffer2;
    s->avctx->opaque = s;
    s->avctx->hw_device_ctx = ctx->ff.av_buffer_ref(ctx->hw_dev_ref);
    if (!s->avctx->hw_device_ctx) {
        rn_vk_video_session_destroy(s);
        return -ENOMEM;
    }

    if (cfg->extradata && cfg->extradata_size > 0) {
        uint8_t *ed = (uint8_t *)ctx->ff.av_mallocz(cfg->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!ed) {
            rn_vk_video_session_destroy(s);
            return -ENOMEM;
        }
        memcpy(ed, cfg->extradata, cfg->extradata_size);
        s->avctx->extradata = ed;
        s->avctx->extradata_size = (int)cfg->extradata_size;
    }

    int rc = ctx->ff.avcodec_open2(s->avctx, codec, NULL);
    if (rc < 0) {
        rn_vk_video_session_destroy(s);
        return rc;
    }

    *out_session = s;
    return 0;
}

static void rn_video_host_cache_clear_locked(rn_vk_video_session_t *s) {
    rn_vk_video_ctx_t *ctx = s->ctx;
    for (uint32_t i = 0; i < RN_VIDEO_HOST_CACHE_MAX; i++) {
        rn_video_host_entry_t *e = &s->host_cache[i];
        if (e->buf != VK_NULL_HANDLE && ctx && ctx->vkDestroyBuffer)
            ctx->vkDestroyBuffer(ctx->vk_dev, e->buf, NULL);
        if (e->mem != VK_NULL_HANDLE && ctx && ctx->vkFreeMemory)
            ctx->vkFreeMemory(ctx->vk_dev, e->mem, NULL);
        if (e->owner && e->release)
            e->release(e->owner);
        memset(e, 0, sizeof(*e));
    }
    s->host_cache_bytes = 0;
}

static void rn_video_bounce_free_locked(rn_vk_video_session_t *s) {
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (!ctx || ctx->vk_dev == VK_NULL_HANDLE) return;
    if (s->xfer_bounce_map && s->xfer_bounce_mem != VK_NULL_HANDLE && ctx->vkUnmapMemory)
        ctx->vkUnmapMemory(ctx->vk_dev, s->xfer_bounce_mem);
    s->xfer_bounce_map = NULL;
    if (s->xfer_bounce_buf != VK_NULL_HANDLE && ctx->vkDestroyBuffer)
        ctx->vkDestroyBuffer(ctx->vk_dev, s->xfer_bounce_buf, NULL);
    s->xfer_bounce_buf = VK_NULL_HANDLE;
    if (s->xfer_bounce_mem != VK_NULL_HANDLE && ctx->vkFreeMemory)
        ctx->vkFreeMemory(ctx->vk_dev, s->xfer_bounce_mem, NULL);
    s->xfer_bounce_mem = VK_NULL_HANDLE;
    s->xfer_bounce_size = 0;
    s->xfer_bounce_coherent = false;
    if (s->xfer_vram_buf != VK_NULL_HANDLE && ctx->vkDestroyBuffer)
        ctx->vkDestroyBuffer(ctx->vk_dev, s->xfer_vram_buf, NULL);
    s->xfer_vram_buf = VK_NULL_HANDLE;
    if (s->xfer_vram_mem != VK_NULL_HANDLE && ctx->vkFreeMemory)
        ctx->vkFreeMemory(ctx->vk_dev, s->xfer_vram_mem, NULL);
    s->xfer_vram_mem = VK_NULL_HANDLE;
    s->xfer_vram_size = 0;
}

static void rn_video_twin_cache_clear_locked(rn_vk_video_session_t *s);
static void rn_video_xfer_cleanup_locked(rn_vk_video_session_t *s) {
    rn_vk_video_ctx_t *ctx = s->ctx;
    rn_video_twin_cache_clear_locked(s);
    rn_video_host_cache_clear_locked(s);
    rn_video_bounce_free_locked(s);
    if (ctx && ctx->vk_dev != VK_NULL_HANDLE) {
        if (s->xfer_fence != VK_NULL_HANDLE && ctx->vkDestroyFence)
            ctx->vkDestroyFence(ctx->vk_dev, s->xfer_fence, NULL);
        if (s->xfer_pool != VK_NULL_HANDLE && ctx->vkDestroyCommandPool)
            ctx->vkDestroyCommandPool(ctx->vk_dev, s->xfer_pool, NULL);
    }
    s->xfer_fence = VK_NULL_HANDLE;
    s->xfer_pool = VK_NULL_HANDLE;
    s->xfer_cmd = VK_NULL_HANDLE;
    s->xfer_vk_init = false;
}

void rn_vk_video_session_destroy(rn_vk_video_session_t *session) {
    if (!session) return;
    rn_vk_video_ctx_t *ctx = session->ctx;
    pthread_mutex_lock(&session->xfer_lock);
    rn_video_xfer_cleanup_locked(session);
    if (ctx && ctx->ff.loaded && session->xfer_sw_frame)
        ctx->ff.av_frame_free(&session->xfer_sw_frame);
    pthread_mutex_unlock(&session->xfer_lock);
    pthread_mutex_destroy(&session->xfer_lock);

    pthread_mutex_lock(&session->lock);
    if (ctx && ctx->ff.loaded) {
        if (session->avctx) ctx->ff.avcodec_free_context(&session->avctx);
        if (session->pkt) ctx->ff.av_packet_free(&session->pkt);
        if (session->hw_frame) ctx->ff.av_frame_free(&session->hw_frame);
        if (session->sw_frame) ctx->ff.av_frame_free(&session->sw_frame);
        if (session->early_frame) ctx->ff.av_frame_free(&session->early_frame);
    }
    free(session->pkt_buf);
    session->pkt_buf = NULL;
    pthread_mutex_unlock(&session->lock);
    pthread_mutex_destroy(&session->lock);
    free(session);
}

struct rn_vk_video_picture {
    rn_vk_video_session_t *session;
    enum AVPixelFormat format;
    AVFrame *frame;
    bool detached;
};

rn_vk_video_picture_t *rn_vk_video_picture_detach(rn_vk_video_picture_t *picture) {
    if (!picture || !picture->session || !picture->frame || picture->detached) return NULL;
    rn_ff_api_t *ff = &picture->session->ctx->ff;
    if (!ff->loaded || !ff->av_frame_alloc || !ff->av_frame_move_ref) return NULL;
    rn_vk_video_picture_t *det = (rn_vk_video_picture_t *)calloc(1, sizeof(*det));
    if (!det) return NULL;
    det->frame = ff->av_frame_alloc();
    if (!det->frame) {
        free(det);
        return NULL;
    }
    ff->av_frame_move_ref(det->frame, picture->frame);
    det->session = picture->session;
    det->format = picture->format;
    det->detached = true;
    return det;
}

void rn_vk_video_picture_release(rn_vk_video_picture_t *picture) {
    if (!picture || !picture->detached) return;
    if (picture->session && picture->session->ctx && picture->session->ctx->ff.loaded && picture->frame)
        picture->session->ctx->ff.av_frame_free(&picture->frame);
    free(picture);
}

void rn_vk_video_set_picture_output(rn_vk_video_session_t *session,
                                    rn_vk_video_picture_fn output, void *user_ctx) {
    if (!session) return;
    pthread_mutex_lock(&session->lock);
    session->picture_output = output;
    session->picture_ctx = user_ctx;
    pthread_mutex_unlock(&session->lock);
}

typedef struct {
    void *owner;
    void (*release)(void *);
} rn_plane_owner_t;

static void rn_plane_unref(void *opaque, uint8_t *data) {
    (void)data;
    rn_plane_owner_t *ref = opaque;
    ref->release(ref->owner);
    free(ref);
}

static void rn_copy_plane(uint8_t *dst, size_t dst_stride,
                          const uint8_t *src, size_t src_stride,
                          size_t row_bytes, uint32_t rows);

static int rn_video_xfer_init_locked(rn_vk_video_session_t *s) {
    if (s->xfer_vk_init) return 0;
    if (s->xfer_vk_failed) return -ENOTSUP;
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (!ctx || !ctx->direct_xfer_ready || ctx->vk_dev == VK_NULL_HANDLE || ctx->tx_queue == VK_NULL_HANDLE) {
        s->xfer_vk_failed = true;
        return -ENOTSUP;
    }
    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = ctx->caps.transfer_queue_family,
    };
    if (ctx->vkCreateCommandPool(ctx->vk_dev, &cpci, NULL, &s->xfer_pool) != VK_SUCCESS) {
        s->xfer_vk_failed = true;
        return -ENOMEM;
    }
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = s->xfer_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    if (ctx->vkAllocateCommandBuffers(ctx->vk_dev, &cbai, &s->xfer_cmd) != VK_SUCCESS) {
        rn_video_xfer_cleanup_locked(s);
        s->xfer_vk_failed = true;
        return -ENOMEM;
    }
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (ctx->vkCreateFence(ctx->vk_dev, &fci, NULL, &s->xfer_fence) != VK_SUCCESS) {
        rn_video_xfer_cleanup_locked(s);
        s->xfer_vk_failed = true;
        return -ENOMEM;
    }
    s->xfer_vk_init = true;
    return 0;
}

static rn_video_host_entry_t *rn_video_host_cache_acquire_locked(
    rn_vk_video_session_t *s, uintptr_t start, size_t span,
    void *owner, void (*retain)(void *), void (*release)(void *)) {
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (!ctx || !ctx->direct_xfer_ready || !ctx->vkGetMemoryHostPointerPropertiesEXT || !start || !span)
        return NULL;
    // Cache hit lookup (pooled IOSurfaceRef virtual mappings stay stable across frames).
    for (uint32_t i = 0; i < RN_VIDEO_HOST_CACHE_MAX; i++) {
        rn_video_host_entry_t *e = &s->host_cache[i];
        if (e->buf != VK_NULL_HANDLE && e->start == start && e->span == span && e->owner == owner) {
            e->last_used = ++s->host_cache_tick;
            s->host_cache_hits++;
            return e;
        }
    }
    s->host_cache_misses++;

    VkMemoryHostPointerPropertiesEXT hprops = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
    };
    if (ctx->vkGetMemoryHostPointerPropertiesEXT(
            ctx->vk_dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
            (void *)start, &hprops) != VK_SUCCESS || !hprops.memoryTypeBits)
        return NULL;

    VkExternalMemoryBufferCreateInfo embci = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &embci,
        .size = (VkDeviceSize)span,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    if (ctx->vkCreateBuffer(ctx->vk_dev, &bci, NULL, &buf) != VK_SUCCESS)
        return NULL;

    VkMemoryRequirements mr;
    ctx->vkGetBufferMemoryRequirements(ctx->vk_dev, buf, &mr);
    const uint32_t usable_types = mr.memoryTypeBits & hprops.memoryTypeBits;
    if (!usable_types || mr.size > (VkDeviceSize)span || (mr.alignment && (start % mr.alignment) != 0)) {
        ctx->vkDestroyBuffer(ctx->vk_dev, buf, NULL);
        return NULL;
    }
    static const VkMemoryPropertyFlags prefs[3] = {
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        0,
    };
    int mem_type = -1;
    for (int p = 0; p < 3 && mem_type < 0; p++) {
        for (uint32_t i = 0; i < ctx->mem_props.memoryTypeCount; i++) {
            if ((usable_types & (1u << i)) &&
                (ctx->mem_props.memoryTypes[i].propertyFlags & prefs[p]) == prefs[p]) {
                mem_type = (int)i;
                break;
            }
        }
    }
    if (mem_type < 0) {
        ctx->vkDestroyBuffer(ctx->vk_dev, buf, NULL);
        return NULL;
    }

    VkImportMemoryHostPointerInfoEXT import_info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = (void *)start,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import_info,
        .allocationSize = (VkDeviceSize)span,
        .memoryTypeIndex = (uint32_t)mem_type,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (ctx->vkAllocateMemory(ctx->vk_dev, &mai, NULL, &mem) != VK_SUCCESS) {
        ctx->vkDestroyBuffer(ctx->vk_dev, buf, NULL);
        return NULL;
    }
    if (ctx->vkBindBufferMemory(ctx->vk_dev, buf, mem, 0) != VK_SUCCESS) {
        ctx->vkFreeMemory(ctx->vk_dev, mem, NULL);
        ctx->vkDestroyBuffer(ctx->vk_dev, buf, NULL);
        return NULL;
    }

    // Evict LRU entries until a slot is free and cache bytes fit within budget.
    while (s->host_cache_bytes + span > RN_VIDEO_HOST_CACHE_BUDGET) {
        int victim = -1;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0; i < RN_VIDEO_HOST_CACHE_MAX; i++) {
            rn_video_host_entry_t *e = &s->host_cache[i];
            if (e->buf != VK_NULL_HANDLE && !e->in_use && e->last_used < oldest) {
                oldest = e->last_used;
                victim = (int)i;
            }
        }
        if (victim < 0) break;
        rn_video_host_entry_t *e = &s->host_cache[victim];
        ctx->vkDestroyBuffer(ctx->vk_dev, e->buf, NULL);
        ctx->vkFreeMemory(ctx->vk_dev, e->mem, NULL);
        if (e->owner && e->release) e->release(e->owner);
        s->host_cache_bytes -= e->span;
        memset(e, 0, sizeof(*e));
    }
    int slot = -1;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0; i < RN_VIDEO_HOST_CACHE_MAX; i++) {
        if (s->host_cache[i].buf == VK_NULL_HANDLE) { slot = (int)i; break; }
        if (!s->host_cache[i].in_use && s->host_cache[i].last_used < oldest) {
            oldest = s->host_cache[i].last_used;
            slot = (int)i;
        }
    }
    if (slot < 0) {
        ctx->vkFreeMemory(ctx->vk_dev, mem, NULL);
        ctx->vkDestroyBuffer(ctx->vk_dev, buf, NULL);
        return NULL;
    }
    rn_video_host_entry_t *e = &s->host_cache[slot];
    if (e->buf != VK_NULL_HANDLE) {
        ctx->vkDestroyBuffer(ctx->vk_dev, e->buf, NULL);
        ctx->vkFreeMemory(ctx->vk_dev, e->mem, NULL);
        if (e->owner && e->release) e->release(e->owner);
        s->host_cache_bytes -= e->span;
        memset(e, 0, sizeof(*e));
    }
    retain(owner);
    e->start = start;
    e->span = span;
    e->owner = owner;
    e->release = release;
    e->buf = buf;
    e->mem = mem;
    e->last_used = ++s->host_cache_tick;
    s->host_cache_bytes += span;
    return e;
}

static int rn_video_bounce_ensure_locked(rn_vk_video_session_t *s, size_t need_bytes) {
    if (s->xfer_bounce_failed) return -ENOTSUP;
    if (s->xfer_bounce_buf != VK_NULL_HANDLE && s->xfer_bounce_map && s->xfer_bounce_size >= need_bytes)
        return 0;
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (!ctx || !ctx->vkMapMemory || !ctx->vkUnmapMemory) {
        s->xfer_bounce_failed = true;
        return -ENOTSUP;
    }
    rn_video_bounce_free_locked(s);
    const size_t alloc_bytes = (need_bytes + 65535u) & ~(size_t)65535u;
    if (alloc_bytes < need_bytes) return -ENOMEM;

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)alloc_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (ctx->vkCreateBuffer(ctx->vk_dev, &bci, NULL, &s->xfer_bounce_buf) != VK_SUCCESS) {
        s->xfer_bounce_buf = VK_NULL_HANDLE;
        return -ENOMEM;
    }
    VkMemoryRequirements mr;
    ctx->vkGetBufferMemoryRequirements(ctx->vk_dev, s->xfer_bounce_buf, &mr);
    static const VkMemoryPropertyFlags prefs[3] = {
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
    };
    int mem_type = -1;
    for (int p = 0; p < 3 && mem_type < 0; p++) {
        for (uint32_t i = 0; i < ctx->mem_props.memoryTypeCount; i++) {
            if ((mr.memoryTypeBits & (1u << i)) &&
                (ctx->mem_props.memoryTypes[i].propertyFlags & prefs[p]) == prefs[p]) {
                mem_type = (int)i;
                break;
            }
        }
    }
    if (mem_type < 0) {
        rn_video_bounce_free_locked(s);
        s->xfer_bounce_failed = true;
        return -ENOTSUP;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = (uint32_t)mem_type,
    };
    if (ctx->vkAllocateMemory(ctx->vk_dev, &mai, NULL, &s->xfer_bounce_mem) != VK_SUCCESS) {
        s->xfer_bounce_mem = VK_NULL_HANDLE;
        rn_video_bounce_free_locked(s);
        return -ENOMEM;
    }
    if (ctx->vkBindBufferMemory(ctx->vk_dev, s->xfer_bounce_buf, s->xfer_bounce_mem, 0) != VK_SUCCESS) {
        rn_video_bounce_free_locked(s);
        return -EIO;
    }
    void *mapped = NULL;
    if (ctx->vkMapMemory(ctx->vk_dev, s->xfer_bounce_mem, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS || !mapped) {
        rn_video_bounce_free_locked(s);
        return -EIO;
    }
    s->xfer_bounce_map = (uint8_t *)mapped;
    s->xfer_bounce_size = alloc_bytes;
    s->xfer_bounce_coherent = (ctx->mem_props.memoryTypes[mem_type].propertyFlags &
                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    return 0;
}

static int rn_video_vram_bounce_ensure_locked(rn_vk_video_session_t *s, size_t need_bytes) {
    if (s->xfer_vram_failed) return -ENOTSUP;
    if (s->xfer_vram_buf != VK_NULL_HANDLE && s->xfer_vram_size >= need_bytes) return 0;
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (!ctx || !ctx->vkCmdCopyBuffer || !ctx->vkCreateBuffer || !ctx->vkAllocateMemory) {
        s->xfer_vram_failed = true;
        return -ENOTSUP;
    }
    if (s->xfer_vram_buf != VK_NULL_HANDLE && ctx->vkDestroyBuffer)
        ctx->vkDestroyBuffer(ctx->vk_dev, s->xfer_vram_buf, NULL);
    s->xfer_vram_buf = VK_NULL_HANDLE;
    if (s->xfer_vram_mem != VK_NULL_HANDLE && ctx->vkFreeMemory)
        ctx->vkFreeMemory(ctx->vk_dev, s->xfer_vram_mem, NULL);
    s->xfer_vram_mem = VK_NULL_HANDLE;
    s->xfer_vram_size = 0;
    const size_t alloc_bytes = (need_bytes + 65535u) & ~(size_t)65535u;
    if (alloc_bytes < need_bytes) return -ENOMEM;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)alloc_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (ctx->vkCreateBuffer(ctx->vk_dev, &bci, NULL, &s->xfer_vram_buf) != VK_SUCCESS) {
        s->xfer_vram_buf = VK_NULL_HANDLE;
        s->xfer_vram_failed = true;
        return -ENOMEM;
    }
    VkMemoryRequirements mr;
    ctx->vkGetBufferMemoryRequirements(ctx->vk_dev, s->xfer_vram_buf, &mr);
    int mem_type = -1;
    // Prefer pure DEVICE_LOCAL VRAM (non-host-visible) so detiling runs at full GDDR6/MALL bandwidth.
    for (int pass = 0; pass < 2 && mem_type < 0; pass++) {
        for (uint32_t i = 0; i < ctx->mem_props.memoryTypeCount; i++) {
            const VkMemoryPropertyFlags f = ctx->mem_props.memoryTypes[i].propertyFlags;
            if (!(mr.memoryTypeBits & (1u << i))) continue;
            if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0) continue;
            if (pass == 0 && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) continue;
            mem_type = (int)i;
            break;
        }
    }
    if (mem_type < 0) {
        ctx->vkDestroyBuffer(ctx->vk_dev, s->xfer_vram_buf, NULL);
        s->xfer_vram_buf = VK_NULL_HANDLE;
        s->xfer_vram_failed = true;
        return -ENOTSUP;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = (uint32_t)mem_type,
    };
    if (ctx->vkAllocateMemory(ctx->vk_dev, &mai, NULL, &s->xfer_vram_mem) != VK_SUCCESS) {
        ctx->vkDestroyBuffer(ctx->vk_dev, s->xfer_vram_buf, NULL);
        s->xfer_vram_buf = VK_NULL_HANDLE;
        s->xfer_vram_mem = VK_NULL_HANDLE;
        s->xfer_vram_failed = true;
        return -ENOMEM;
    }
    if (ctx->vkBindBufferMemory(ctx->vk_dev, s->xfer_vram_buf, s->xfer_vram_mem, 0) != VK_SUCCESS) {
        ctx->vkDestroyBuffer(ctx->vk_dev, s->xfer_vram_buf, NULL);
        ctx->vkFreeMemory(ctx->vk_dev, s->xfer_vram_mem, NULL);
        s->xfer_vram_buf = VK_NULL_HANDLE;
        s->xfer_vram_mem = VK_NULL_HANDLE;
        s->xfer_vram_failed = true;
        return -EIO;
    }
    s->xfer_vram_size = alloc_bytes;
    return 0;
}

static int rn_video_copy_hwframe_to_vkbuf_locked(
    rn_vk_video_session_t *s, AVFrame *hw_frame, uint32_t width, uint32_t height, unsigned depth,
    VkBuffer dst_buf, size_t y_off, size_t y_pitch, size_t uv_off, size_t uv_pitch) {
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (!hw_frame || !hw_frame->hw_frames_ctx || !hw_frame->hw_frames_ctx->data || !hw_frame->data[0])
        return -ENOTSUP;
    if (hw_frame->crop_left || hw_frame->crop_top) return -ENOTSUP;
    AVHWFramesContext *hw_frames = (AVHWFramesContext *)hw_frame->hw_frames_ctx->data;
    AVHWDeviceContext *hw_dev = hw_frames->device_ctx;
    if (!hw_dev || !hw_dev->hwctx || !hw_frames->hwctx) return -ENOTSUP;
    if (width > (uint32_t)hw_frames->width || height > (uint32_t)hw_frames->height) return -ENOTSUP;

    AVVulkanDeviceContext *vk_hw = (AVVulkanDeviceContext *)hw_dev->hwctx;
    AVVulkanFramesContext *vk_frames = (AVVulkanFramesContext *)hw_frames->hwctx;
    AVVkFrame *vkf = (AVVkFrame *)hw_frame->data[0];
    if (!vk_frames->lock_frame || !vk_frames->unlock_frame) return -ENOTSUP;
    if (vkf->img[0] == VK_NULL_HANDLE || vkf->img[2] != VK_NULL_HANDLE) return -ENOTSUP;

    const size_t bytes = depth == 8 ? 1u : 2u;
    const uint32_t uv_w = (width + 1u) / 2u;
    const uint32_t uv_h = (height + 1u) / 2u;
    if ((y_off % bytes) || (uv_off % (2u * bytes)) || (y_pitch % bytes) || (uv_pitch % (2u * bytes)))
        return -ENOTSUP;

    const uint32_t tx_qf = ctx->caps.transfer_queue_family;
    const uint32_t nb_imgs = (vkf->img[1] != VK_NULL_HANDLE) ? 2u : 1u;

    vk_frames->lock_frame(hw_frames, vkf);
    VkSemaphore pre_wait_sems[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    uint64_t pre_wait_vals[2] = {0, 0};
    for (uint32_t i = 0; i < nb_imgs; i++) {
        if (vkf->sem[i] == VK_NULL_HANDLE || vkf->layout[i] == VK_IMAGE_LAYOUT_UNDEFINED ||
            (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && vkf->queue_family[i] != tx_qf)) {
            vk_frames->unlock_frame(hw_frames, vkf);
            return -ENOTSUP;
        }
        pre_wait_sems[i] = vkf->sem[i];
        pre_wait_vals[i] = vkf->sem_value[i];
    }

    // Wait for VCN decode completion outside lock_frame and lock_queue so we never
    // hold FFmpeg's frame mutex or Vulkan's queue mutex across an in-kernel sync wait.
    bool pre_waited = false;
    if (ctx->vkWaitSemaphores) {
        vk_frames->unlock_frame(hw_frames, vkf);
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = nb_imgs,
            .pSemaphores = pre_wait_sems,
            .pValues = pre_wait_vals,
        };
        VkResult wres = ctx->vkWaitSemaphores(ctx->vk_dev, &wi, 2000000000ULL);
        if (wres != VK_SUCCESS)
            return wres == VK_TIMEOUT ? -ETIMEDOUT : -EIO;
        vk_frames->lock_frame(hw_frames, vkf);
        pre_waited = true;
        for (uint32_t i = 0; i < nb_imgs; i++) {
            if (vkf->sem[i] == VK_NULL_HANDLE || vkf->layout[i] == VK_IMAGE_LAYOUT_UNDEFINED ||
                (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && vkf->queue_family[i] != tx_qf)) {
                vk_frames->unlock_frame(hw_frames, vkf);
                return -ENOTSUP;
            }
            if (vkf->sem[i] != pre_wait_sems[i] || vkf->sem_value[i] != pre_wait_vals[i])
                pre_waited = false;
        }
    }
    if (ctx->vkResetFences(ctx->vk_dev, 1, &s->xfer_fence) != VK_SUCCESS ||
        ctx->vkResetCommandPool(ctx->vk_dev, s->xfer_pool, 0) != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }
    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (ctx->vkBeginCommandBuffer(s->xfer_cmd, &cbbi) != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }
    VkImageMemoryBarrier2 img_barriers[2];
    memset(img_barriers, 0, sizeof(img_barriers));
    const bool disjoint_multiplane =
        (nb_imgs == 1u) &&
        (((vk_frames->img_flags & VK_IMAGE_CREATE_DISJOINT_BIT) != 0) ||
         (vkf->mem[1] != VK_NULL_HANDLE));
    for (uint32_t i = 0; i < nb_imgs; i++) {
        VkImageAspectFlags aspect = disjoint_multiplane
            ? (VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT)
            : VK_IMAGE_ASPECT_COLOR_BIT;
        img_barriers[i] = (VkImageMemoryBarrier2){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .srcAccessMask = (VkAccessFlags2)vkf->access[i] | VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
            .oldLayout = vkf->layout[i],
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vkf->img[i],
            .subresourceRange = {aspect, 0, 1, 0, 1},
        };
    }
    VkDependencyInfo dep_pre = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = nb_imgs,
        .pImageMemoryBarriers = img_barriers,
    };
    ctx->vkCmdPipelineBarrier2(s->xfer_cmd, &dep_pre);

    const size_t y_bytes = y_pitch * (size_t)height;
    const size_t uv_bytes = uv_pitch * (size_t)uv_h;
    const size_t uv_vram_off = (y_bytes + 255u) & ~(size_t)255u;
    const bool use_vram = (uv_vram_off >= y_bytes && uv_vram_off + uv_bytes >= uv_vram_off &&
                           rn_video_vram_bounce_ensure_locked(s, uv_vram_off + uv_bytes) == 0);
    VkBuffer detile_dst = use_vram ? s->xfer_vram_buf : dst_buf;

    VkBufferImageCopy y_copy = {
        .bufferOffset = (VkDeviceSize)(use_vram ? 0u : y_off),
        .bufferRowLength = (uint32_t)(y_pitch / bytes),
        .bufferImageHeight = height,
        .imageSubresource = {
            .aspectMask = (nb_imgs == 1u) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {width, height, 1},
    };
    ctx->vkCmdCopyImageToBuffer(s->xfer_cmd, vkf->img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                detile_dst, 1, &y_copy);

    VkBufferImageCopy uv_copy = {
        .bufferOffset = (VkDeviceSize)(use_vram ? uv_vram_off : uv_off),
        .bufferRowLength = (uint32_t)(uv_pitch / (2u * bytes)),
        .bufferImageHeight = uv_h,
        .imageSubresource = {
            .aspectMask = (nb_imgs == 1u) ? VK_IMAGE_ASPECT_PLANE_1_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {uv_w, uv_h, 1},
    };
    ctx->vkCmdCopyImageToBuffer(s->xfer_cmd,
                                (nb_imgs == 1u) ? vkf->img[0] : vkf->img[1],
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                detile_dst, 1, &uv_copy);

    if (use_vram) {
        VkMemoryBarrier2 mid_barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
        };
        VkDependencyInfo dep_mid = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &mid_barrier,
        };
        ctx->vkCmdPipelineBarrier2(s->xfer_cmd, &dep_mid);
        VkBufferCopy regions[2] = {
            {.srcOffset = 0, .dstOffset = (VkDeviceSize)y_off, .size = (VkDeviceSize)y_bytes},
            {.srcOffset = (VkDeviceSize)uv_vram_off, .dstOffset = (VkDeviceSize)uv_off, .size = (VkDeviceSize)uv_bytes},
        };
        ctx->vkCmdCopyBuffer(s->xfer_cmd, s->xfer_vram_buf, dst_buf, 2, regions);
    }

    VkMemoryBarrier2 host_barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
        .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
    };
    VkDependencyInfo dep_post = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &host_barrier,
    };
    ctx->vkCmdPipelineBarrier2(s->xfer_cmd, &dep_post);

    if (ctx->vkEndCommandBuffer(s->xfer_cmd) != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }

    VkSemaphoreSubmitInfo waits[2], signals[2];
    memset(waits, 0, sizeof(waits));
    memset(signals, 0, sizeof(signals));
    for (uint32_t i = 0; i < nb_imgs; i++) {
        waits[i] = (VkSemaphoreSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = vkf->sem[i],
            .value = vkf->sem_value[i],
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
        signals[i] = (VkSemaphoreSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = vkf->sem[i],
            .value = vkf->sem_value[i] + 1u,
            .stageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        };
    }
    VkCommandBufferSubmitInfo cbsi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = s->xfer_cmd,
    };
    VkSubmitInfo2 submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = pre_waited ? 0u : nb_imgs,
        .pWaitSemaphoreInfos = pre_waited ? NULL : waits,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &cbsi,
        .signalSemaphoreInfoCount = nb_imgs,
        .pSignalSemaphoreInfos = signals,
    };

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (vk_hw->lock_queue) vk_hw->lock_queue(hw_dev, tx_qf, 0);
    VkResult sub_res = ctx->vkQueueSubmit2(ctx->tx_queue, 1, &submit, s->xfer_fence);
    if (vk_hw->unlock_queue) vk_hw->unlock_queue(hw_dev, tx_qf, 0);
#pragma clang diagnostic pop

    if (sub_res != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }
    for (uint32_t i = 0; i < nb_imgs; i++) {
        vkf->layout[i] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkf->access[i] = VK_ACCESS_TRANSFER_READ_BIT;
        vkf->sem_value[i] += 1u;
    }
    vk_frames->unlock_frame(hw_frames, vkf);

    if (ctx->vkWaitForFences(ctx->vk_dev, 1, &s->xfer_fence, VK_TRUE, 2000000000ULL) != VK_SUCCESS)
        return -ETIMEDOUT;
    return 0;
}


static inline uint64_t rn_align_up_u64(uint64_t v, uint64_t a) {
    return (v + a - 1ull) & ~(a - 1ull);
}

static bool rn_video_vcnzc_enabled(bool *out_phase2_allow) {
    static int cached_on = -1;
    static int cached_p2 = -1;
    static int is_allowlisted_proc = -1;
    static unsigned tick = 0;
    if (is_allowlisted_proc < 0) {
        const char *prog = getprogname();
        if (prog && strcmp(prog, "WallpaperAerialsExtension") == 0) {
            is_allowlisted_proc = 1;
        } else if (prog && strcmp(prog, "VTDecoderXPCService") == 0) {
            is_allowlisted_proc = 2;
        } else {
            is_allowlisted_proc = 0;
        }
    }
    if (cached_on < 0 || ((++tick) & 31u) == 0u) {
        if (access("/Users/Shared/rednavi-novcnzc", F_OK) == 0 || getenv("RN_NO_VCN_ZC") != NULL) {
            cached_on = 0;
            cached_p2 = 0;
        } else {
            const char *env = getenv("RN_VCN_ZC");
            cached_on = (env && env[0] == '0') ? 0 : 1;
            const char *p2e = getenv("RN_VCN_ZC_PHASE2");
            const bool p2_off = (p2e && p2e[0] == '0') ||
                                access("/Users/Shared/rednavi-novcnzc-p2", F_OK) == 0;
            const bool p2_flag = !p2_off;
            const bool proc_ok = (is_allowlisted_proc == 1) ||
                                 (is_allowlisted_proc == 2 && access("/Users/Shared/rednavi-vcnzc-vtdecxpc", F_OK) == 0);
            cached_p2 = (cached_on && p2_flag && proc_ok) ? 1 : 0;
        }
    }
    if (out_phase2_allow) *out_phase2_allow = (cached_p2 != 0);
    return cached_on != 0;
}

static bool rn_video_compute_twin_layout(uint32_t fourcc, uint32_t w, uint32_t h,
                                         struct rn_uc_share_layout *out_layout,
                                         size_t *out_total_bytes) {
    const bool is10 = (fourcc == 'x420' || fourcc == 'xf20');
    const bool is8  = (fourcc == '420v' || fourcc == '420f');
    if ((!is10 && !is8) || w == 0 || h == 0) return false;
    const uint32_t bpe0 = is10 ? 2u : 1u;
    const uint32_t bpe1 = is10 ? 4u : 2u;
    const uint32_t row0 = w * bpe0;
    const uint32_t row1 = ((w + 1u) / 2u) * bpe1;
    const uint32_t rows0 = h;
    const uint32_t rows1 = (h + 1u) / 2u;

    memset(out_layout, 0, sizeof(*out_layout));
    out_layout->fourcc = fourcc;
    out_layout->width = w;
    out_layout->height = h;
    out_layout->planes = 2u;
    out_layout->bpr[0] = (uint32_t)rn_align_up_u64(row0, 256ull);
    out_layout->bpr[1] = (uint32_t)rn_align_up_u64(row1, 256ull);
    out_layout->offset[0] = 0ull;
    out_layout->offset[1] = rn_align_up_u64((uint64_t)out_layout->bpr[0] * rows0, 4096ull);
    out_layout->mtl_pf[0] = is10 ? 20u : 10u;
    out_layout->mtl_pf[1] = is10 ? 60u : 30u;

    const uint64_t total = rn_align_up_u64(out_layout->offset[1] + (uint64_t)out_layout->bpr[1] * rows1, 4096ull);
    if (total > RN_VIDEO_TWIN_CACHE_BUDGET) return false;
    *out_total_bytes = (size_t)total;
    return true;
}

static void rn_video_twin_evict_one_locked(rn_vk_video_session_t *s, rn_video_twin_entry_t *e) {
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (e->published && e->surface_id && ctx && ctx->bridge_share_publish) {
        struct rn_uc_share_publish unpub;
        memset(&unpub, 0, sizeof(unpub));
        unpub.surface_id = e->surface_id;
        unpub.token_hi = e->token_hi;
        unpub.token_lo = e->token_lo;
        unpub.flags = RN_SHARE_UNPUBLISH;
        (void)ctx->bridge_share_publish(&unpub, NULL);
    }
    if (e->buf != VK_NULL_HANDLE && ctx && ctx->vkDestroyBuffer)
        ctx->vkDestroyBuffer(ctx->vk_dev, e->buf, NULL);
    if (e->mem != VK_NULL_HANDLE && ctx && ctx->vkFreeMemory)
        ctx->vkFreeMemory(ctx->vk_dev, e->mem, NULL);
    if (e->owner && e->release)
        e->release(e->owner);
    if (s->twin_cache_bytes >= e->alloc_bytes) s->twin_cache_bytes -= e->alloc_bytes;
    else s->twin_cache_bytes = 0;
    memset(e, 0, sizeof(*e));
}

static void rn_video_twin_cache_clear_locked(rn_vk_video_session_t *s) {
    for (uint32_t i = 0; i < RN_VIDEO_TWIN_CACHE_MAX; i++) {
        if (s->twin_cache[i].buf != VK_NULL_HANDLE)
            rn_video_twin_evict_one_locked(s, &s->twin_cache[i]);
    }
    s->twin_cache_bytes = 0;
    free(s->row_copy_scratch);
    s->row_copy_scratch = NULL;
    s->row_copy_cap = 0;
}

static rn_video_twin_entry_t *rn_video_twin_acquire_locked(
    rn_vk_video_session_t *s, uint32_t sid, uint32_t fourcc, uint32_t w, uint32_t h,
    void *owner, void (*retain)(void *), void (*release)(void *)) {
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (!ctx || !ctx->vram_share_ready || !sid || !owner || !retain || !release) return NULL;

    for (uint32_t i = 0; i < RN_VIDEO_TWIN_CACHE_MAX; i++) {
        rn_video_twin_entry_t *e = &s->twin_cache[i];
        if (e->buf != VK_NULL_HANDLE && e->surface_id == sid && e->owner == owner &&
            e->width == w && e->height == h && e->fourcc == fourcc) {
            e->last_used = ++s->twin_cache_tick;
            return e;
        }
    }

    for (uint32_t i = 0; i < RN_VIDEO_TWIN_CACHE_MAX; i++) {
        rn_video_twin_entry_t *e = &s->twin_cache[i];
        if (e->buf == VK_NULL_HANDLE) continue;
        const bool dead_io = (e->release == release && e->owner && CFGetRetainCount((CFTypeRef)e->owner) == 1);
        if (e->surface_id == sid || e->owner == owner || dead_io)
            rn_video_twin_evict_one_locked(s, e);
    }

    struct rn_uc_share_layout layout;
    size_t total_bytes = 0;
    if (!rn_video_compute_twin_layout(fourcc, w, h, &layout, &total_bytes)) return NULL;

    VkExternalMemoryBufferCreateInfo embci = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &embci,
        .size = (VkDeviceSize)total_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    if (ctx->vkCreateBuffer(ctx->vk_dev, &bci, NULL, &buf) != VK_SUCCESS) return NULL;

    VkMemoryRequirements mr;
    ctx->vkGetBufferMemoryRequirements(ctx->vk_dev, buf, &mr);
    int mem_type = -1;
    for (uint32_t i = 0; i < ctx->mem_props.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = ctx->mem_props.memoryTypes[i].propertyFlags;
        if (!(mr.memoryTypeBits & (1u << i))) continue;
        if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0 &&
            (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0) {
            mem_type = (int)i;
            break;
        }
    }
    if (mem_type < 0) {
        ctx->vkDestroyBuffer(ctx->vk_dev, buf, NULL);
        return NULL;
    }

    const size_t alloc_sz = (size_t)rn_align_up_u64((uint64_t)mr.size, 4096ull);
    while (s->twin_cache_bytes + alloc_sz > RN_VIDEO_TWIN_CACHE_BUDGET) {
        int victim = -1;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0; i < RN_VIDEO_TWIN_CACHE_MAX; i++) {
            if (s->twin_cache[i].buf != VK_NULL_HANDLE && s->twin_cache[i].last_used < oldest) {
                oldest = s->twin_cache[i].last_used;
                victim = (int)i;
            }
        }
        if (victim < 0) break;
        rn_video_twin_evict_one_locked(s, &s->twin_cache[victim]);
    }
    int slot = -1;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0; i < RN_VIDEO_TWIN_CACHE_MAX; i++) {
        if (s->twin_cache[i].buf == VK_NULL_HANDLE) { slot = (int)i; break; }
        if (s->twin_cache[i].last_used < oldest) { oldest = s->twin_cache[i].last_used; slot = (int)i; }
    }
    if (slot < 0) {
        ctx->vkDestroyBuffer(ctx->vk_dev, buf, NULL);
        return NULL;
    }
    if (s->twin_cache[slot].buf != VK_NULL_HANDLE)
        rn_video_twin_evict_one_locked(s, &s->twin_cache[slot]);

    VkExportMemoryAllocateInfo emai = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &emai,
        .allocationSize = (VkDeviceSize)alloc_sz,
        .memoryTypeIndex = (uint32_t)mem_type,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (ctx->vkAllocateMemory(ctx->vk_dev, &mai, NULL, &mem) != VK_SUCCESS) {
        ctx->vkDestroyBuffer(ctx->vk_dev, buf, NULL);
        return NULL;
    }
    if (ctx->vkBindBufferMemory(ctx->vk_dev, buf, mem, 0) != VK_SUCCESS) {
        ctx->vkFreeMemory(ctx->vk_dev, mem, NULL);
        ctx->vkDestroyBuffer(ctx->vk_dev, buf, NULL);
        return NULL;
    }

    VkMemoryGetFdInfoKHR gfi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = mem,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    int fd = -1;
    uint64_t tok_hi = 0, tok_lo = 0, tok_sz = 0;
    if (ctx->vkGetMemoryFdKHR(ctx->vk_dev, &gfi, &fd) != VK_SUCCESS || fd < 0 ||
        ctx->bridge_token_from_fd(fd, &tok_hi, &tok_lo, &tok_sz) != 0 ||
        (tok_hi == 0 && tok_lo == 0)) {
        if (fd >= 0) close(fd);
        ctx->vkFreeMemory(ctx->vk_dev, mem, NULL);
        ctx->vkDestroyBuffer(ctx->vk_dev, buf, NULL);
        return NULL;
    }
    close(fd);

    retain(owner);
    rn_video_twin_entry_t *e = &s->twin_cache[slot];
    e->surface_id = sid;
    e->fourcc = fourcc;
    e->width = w;
    e->height = h;
    e->owner = owner;
    e->release = release;
    e->buf = buf;
    e->mem = mem;
    e->alloc_bytes = alloc_sz;
    e->token_hi = tok_hi;
    e->token_lo = tok_lo;
    e->layout = layout;
    e->last_used = ++s->twin_cache_tick;
    s->twin_cache_bytes += alloc_sz;
    return e;
}

static int rn_video_copy_hwframe_with_twin_locked(
    rn_vk_video_session_t *s, AVFrame *hw_frame, uint32_t width, uint32_t height, unsigned depth,
    rn_video_twin_entry_t *twin,
    VkBuffer dst_buf, size_t y_off, size_t y_pitch, size_t uv_off, size_t uv_pitch) {
    if (!twin) {
        return rn_video_copy_hwframe_to_vkbuf_locked(
            s, hw_frame, width, height, depth, dst_buf, y_off, y_pitch, uv_off, uv_pitch);
    }
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (!hw_frame || !hw_frame->hw_frames_ctx || !hw_frame->hw_frames_ctx->data || !hw_frame->data[0])
        return -ENOTSUP;
    if (hw_frame->crop_left || hw_frame->crop_top) return -ENOTSUP;
    AVHWFramesContext *hw_frames = (AVHWFramesContext *)hw_frame->hw_frames_ctx->data;
    AVHWDeviceContext *hw_dev = hw_frames->device_ctx;
    if (!hw_dev || !hw_dev->hwctx || !hw_frames->hwctx) return -ENOTSUP;
    if (width > (uint32_t)hw_frames->width || height > (uint32_t)hw_frames->height) return -ENOTSUP;

    AVVulkanDeviceContext *vk_hw = (AVVulkanDeviceContext *)hw_dev->hwctx;
    AVVulkanFramesContext *vk_frames = (AVVulkanFramesContext *)hw_frames->hwctx;
    AVVkFrame *vkf = (AVVkFrame *)hw_frame->data[0];
    if (!vk_frames->lock_frame || !vk_frames->unlock_frame) return -ENOTSUP;
    if (vkf->img[0] == VK_NULL_HANDLE || vkf->img[2] != VK_NULL_HANDLE) return -ENOTSUP;

    const size_t bytes = depth == 8 ? 1u : 2u;
    const uint32_t uv_w = (width + 1u) / 2u;
    const uint32_t uv_h = (height + 1u) / 2u;
    const size_t y_row = (size_t)width * bytes;
    const size_t uv_row = (size_t)uv_w * 2u * bytes;
    const size_t ty_pitch = twin->layout.bpr[0];
    const size_t tuv_pitch = twin->layout.bpr[1];
    const size_t tuv_off = (size_t)twin->layout.offset[1];

    const uint32_t tx_qf = ctx->caps.transfer_queue_family;
    const uint32_t nb_imgs = (vkf->img[1] != VK_NULL_HANDLE) ? 2u : 1u;

    vk_frames->lock_frame(hw_frames, vkf);
    VkSemaphore pre_wait_sems[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    uint64_t pre_wait_vals[2] = {0, 0};
    for (uint32_t i = 0; i < nb_imgs; i++) {
        if (vkf->sem[i] == VK_NULL_HANDLE || vkf->layout[i] == VK_IMAGE_LAYOUT_UNDEFINED ||
            (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && vkf->queue_family[i] != tx_qf)) {
            vk_frames->unlock_frame(hw_frames, vkf);
            return -ENOTSUP;
        }
        pre_wait_sems[i] = vkf->sem[i];
        pre_wait_vals[i] = vkf->sem_value[i];
    }

    bool pre_waited = false;
    if (ctx->vkWaitSemaphores) {
        vk_frames->unlock_frame(hw_frames, vkf);
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = nb_imgs,
            .pSemaphores = pre_wait_sems,
            .pValues = pre_wait_vals,
        };
        VkResult wres = ctx->vkWaitSemaphores(ctx->vk_dev, &wi, 2000000000ULL);
        if (wres != VK_SUCCESS) return wres == VK_TIMEOUT ? -ETIMEDOUT : -EIO;
        vk_frames->lock_frame(hw_frames, vkf);
        pre_waited = true;
        for (uint32_t i = 0; i < nb_imgs; i++) {
            if (vkf->sem[i] == VK_NULL_HANDLE || vkf->layout[i] == VK_IMAGE_LAYOUT_UNDEFINED ||
                (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && vkf->queue_family[i] != tx_qf)) {
                vk_frames->unlock_frame(hw_frames, vkf);
                return -ENOTSUP;
            }
            if (vkf->sem[i] != pre_wait_sems[i] || vkf->sem_value[i] != pre_wait_vals[i])
                pre_waited = false;
        }
    }

    if (ctx->vkResetFences(ctx->vk_dev, 1, &s->xfer_fence) != VK_SUCCESS ||
        ctx->vkResetCommandPool(ctx->vk_dev, s->xfer_pool, 0) != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }
    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (ctx->vkBeginCommandBuffer(s->xfer_cmd, &cbbi) != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }

    VkImageMemoryBarrier2 img_barriers[2];
    memset(img_barriers, 0, sizeof(img_barriers));
    const bool disjoint_multiplane =
        (nb_imgs == 1u) &&
        (((vk_frames->img_flags & VK_IMAGE_CREATE_DISJOINT_BIT) != 0) ||
         (vkf->mem[1] != VK_NULL_HANDLE));
    for (uint32_t i = 0; i < nb_imgs; i++) {
        VkImageAspectFlags aspect = disjoint_multiplane
            ? (VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT)
            : VK_IMAGE_ASPECT_COLOR_BIT;
        img_barriers[i] = (VkImageMemoryBarrier2){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .srcAccessMask = (VkAccessFlags2)vkf->access[i] | VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
            .oldLayout = vkf->layout[i],
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vkf->img[i],
            .subresourceRange = {aspect, 0, 1, 0, 1},
        };
    }
    VkDependencyInfo dep_pre = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = nb_imgs,
        .pImageMemoryBarriers = img_barriers,
    };
    ctx->vkCmdPipelineBarrier2(s->xfer_cmd, &dep_pre);

    VkBufferImageCopy y_copy = {
        .bufferOffset = 0,
        .bufferRowLength = (uint32_t)(ty_pitch / bytes),
        .bufferImageHeight = height,
        .imageSubresource = {
            .aspectMask = (nb_imgs == 1u) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {width, height, 1},
    };
    ctx->vkCmdCopyImageToBuffer(s->xfer_cmd, vkf->img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                twin->buf, 1, &y_copy);

    VkBufferImageCopy uv_copy = {
        .bufferOffset = (VkDeviceSize)tuv_off,
        .bufferRowLength = (uint32_t)(tuv_pitch / (2u * bytes)),
        .bufferImageHeight = uv_h,
        .imageSubresource = {
            .aspectMask = (nb_imgs == 1u) ? VK_IMAGE_ASPECT_PLANE_1_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {uv_w, uv_h, 1},
    };
    ctx->vkCmdCopyImageToBuffer(s->xfer_cmd,
                                (nb_imgs == 1u) ? vkf->img[0] : vkf->img[1],
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                twin->buf, 1, &uv_copy);

    if (dst_buf != VK_NULL_HANDLE) {
        VkMemoryBarrier2 mid_barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
        };
        VkDependencyInfo dep_mid = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &mid_barrier,
        };
        ctx->vkCmdPipelineBarrier2(s->xfer_cmd, &dep_mid);

        if (y_pitch == ty_pitch && uv_pitch == tuv_pitch) {
            VkBufferCopy regions[2] = {
                {.srcOffset = 0, .dstOffset = (VkDeviceSize)y_off, .size = (VkDeviceSize)(ty_pitch * height)},
                {.srcOffset = (VkDeviceSize)tuv_off, .dstOffset = (VkDeviceSize)uv_off, .size = (VkDeviceSize)(tuv_pitch * uv_h)},
            };
            ctx->vkCmdCopyBuffer(s->xfer_cmd, twin->buf, dst_buf, 2, regions);
        } else {
            const size_t total_rows = (size_t)height + (size_t)uv_h;
            if (total_rows > s->row_copy_cap) {
                VkBufferCopy *nr = (VkBufferCopy *)realloc(s->row_copy_scratch, total_rows * sizeof(VkBufferCopy));
                if (!nr) { vk_frames->unlock_frame(hw_frames, vkf); return -ENOMEM; }
                s->row_copy_scratch = nr;
                s->row_copy_cap = total_rows;
            }
            size_t idx = 0;
            for (uint32_t r = 0; r < height; r++) {
                s->row_copy_scratch[idx++] = (VkBufferCopy){
                    .srcOffset = (VkDeviceSize)((size_t)r * ty_pitch),
                    .dstOffset = (VkDeviceSize)(y_off + (size_t)r * y_pitch),
                    .size = (VkDeviceSize)y_row,
                };
            }
            for (uint32_t r = 0; r < uv_h; r++) {
                s->row_copy_scratch[idx++] = (VkBufferCopy){
                    .srcOffset = (VkDeviceSize)(tuv_off + (size_t)r * tuv_pitch),
                    .dstOffset = (VkDeviceSize)(uv_off + (size_t)r * uv_pitch),
                    .size = (VkDeviceSize)uv_row,
                };
            }
            ctx->vkCmdCopyBuffer(s->xfer_cmd, twin->buf, dst_buf, (uint32_t)idx, s->row_copy_scratch);
        }
    }

    VkMemoryBarrier2 post_barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = (dst_buf != VK_NULL_HANDLE)
            ? (VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT)
            : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = (dst_buf != VK_NULL_HANDLE)
            ? (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT)
            : VK_ACCESS_2_MEMORY_READ_BIT,
    };
    VkDependencyInfo dep_post = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &post_barrier,
    };
    ctx->vkCmdPipelineBarrier2(s->xfer_cmd, &dep_post);

    if (ctx->vkEndCommandBuffer(s->xfer_cmd) != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }

    VkSemaphoreSubmitInfo waits[2], signals[2];
    memset(waits, 0, sizeof(waits));
    memset(signals, 0, sizeof(signals));
    for (uint32_t i = 0; i < nb_imgs; i++) {
        waits[i] = (VkSemaphoreSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = vkf->sem[i],
            .value = vkf->sem_value[i],
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
        signals[i] = (VkSemaphoreSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = vkf->sem[i],
            .value = vkf->sem_value[i] + 1u,
            .stageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        };
    }
    VkCommandBufferSubmitInfo cbsi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = s->xfer_cmd,
    };
    VkSubmitInfo2 submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = pre_waited ? 0u : nb_imgs,
        .pWaitSemaphoreInfos = pre_waited ? NULL : waits,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &cbsi,
        .signalSemaphoreInfoCount = nb_imgs,
        .pSignalSemaphoreInfos = signals,
    };

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (vk_hw->lock_queue) vk_hw->lock_queue(hw_dev, tx_qf, 0);
    VkResult sub_res = ctx->vkQueueSubmit2(ctx->tx_queue, 1, &submit, s->xfer_fence);
    if (vk_hw->unlock_queue) vk_hw->unlock_queue(hw_dev, tx_qf, 0);
#pragma clang diagnostic pop

    if (sub_res != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }
    for (uint32_t i = 0; i < nb_imgs; i++) {
        vkf->layout[i] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkf->access[i] = VK_ACCESS_TRANSFER_READ_BIT;
        vkf->sem_value[i] += 1u;
    }
    vk_frames->unlock_frame(hw_frames, vkf);

    if (ctx->vkWaitForFences(ctx->vk_dev, 1, &s->xfer_fence, VK_TRUE, 2000000000ULL) != VK_SUCCESS)
        return -ETIMEDOUT;
    return 0;
}

int rn_vk_video_transfer_picture_vram(rn_vk_video_picture_t *picture,
                                      const rn_vk_video_frame_out_t *out,
                                      void *allocation, size_t allocation_bytes, void *owner,
                                      void (*retain)(void *), void (*release)(void *),
                                      rn_vk_video_vram_share_t *share_io) {
    if (share_io) {
        share_io->twin_written = false;
        share_io->host_skipped = false;
        share_io->token_hi = 0;
        share_io->token_lo = 0;
    }
    if (!picture || !picture->session || !picture->frame || !out || !owner || !retain || !release)
        return -EINVAL;

    rn_vk_video_session_t *s = picture->session;
    rn_vk_video_ctx_t *ctx = s->ctx;
    AVFrame *hw = picture->frame;
    const unsigned depth = picture->format == AV_PIX_FMT_NV12 ? 8 : 10;
    if (out->width != (unsigned)hw->width || out->height != (unsigned)hw->height ||
        out->bit_depth != depth || !out->y_plane || !out->uv_plane)
        return -EINVAL;

    bool phase2_allow = false;
    const bool want_twin = share_io && share_io->surface_id != 0 &&
                           ctx->vram_share_ready && rn_video_vcnzc_enabled(&phase2_allow);
    if (!want_twin) {
        return rn_vk_video_transfer_picture(picture, out, allocation, allocation_bytes, owner, retain, release);
    }

    uintptr_t start = 0;
    size_t span = 0;
    int layout = rn_video_import_span((uintptr_t)allocation, allocation_bytes,
                                      (uintptr_t)out->y_plane, out->y_stride,
                                      (uintptr_t)out->uv_plane, out->uv_stride,
                                      out->width, out->height, depth,
                                      ctx->host_addr_align, ctx->host_size_align,
                                      &start, &span);
    if (layout < 0) return -EINVAL;

    pthread_mutex_lock(&s->xfer_lock);
    if (rn_video_xfer_init_locked(s) != 0) {
        pthread_mutex_unlock(&s->xfer_lock);
        return rn_vk_video_transfer_picture(picture, out, allocation, allocation_bytes, owner, retain, release);
    }

    rn_video_twin_entry_t *twin = rn_video_twin_acquire_locked(
        s, share_io->surface_id, share_io->fourcc, out->width, out->height, owner, retain, release);
    if (!twin) {
        pthread_mutex_unlock(&s->xfer_lock);
        return rn_vk_video_transfer_picture(picture, out, allocation, allocation_bytes, owner, retain, release);
    }

    const bool skip_host = phase2_allow && !share_io->force_host_copy &&
                           twin->consumer_ok != 0 && twin->stale_without_lookup < 120u;
    if (skip_host) {
        int trc = rn_video_copy_hwframe_with_twin_locked(
            s, hw, out->width, out->height, depth, twin, VK_NULL_HANDLE, 0, 0, 0, 0);
        if (trc == 0) {
            twin->host_stale = true;
            share_io->twin_written = true;
            share_io->host_skipped = true;
            share_io->token_hi = twin->token_hi;
            share_io->token_lo = twin->token_lo;
            pthread_mutex_unlock(&s->xfer_lock);
            return 0;
        }
    }

    if (layout > 0) {
        rn_video_host_entry_t *entry =
            rn_video_host_cache_acquire_locked(s, start, span, owner, retain, release);
        if (entry) {
            entry->in_use = true;
            const size_t y_off = (uintptr_t)out->y_plane - start;
            const size_t uv_off = (uintptr_t)out->uv_plane - start;
            int drc = rn_video_copy_hwframe_with_twin_locked(
                s, hw, out->width, out->height, depth, twin,
                entry->buf, y_off, out->y_stride, uv_off, out->uv_stride);
            entry->in_use = false;
            if (drc == 0) {
                twin->host_stale = false;
                share_io->twin_written = true;
                share_io->host_skipped = false;
                share_io->token_hi = twin->token_hi;
                share_io->token_lo = twin->token_lo;
                pthread_mutex_unlock(&s->xfer_lock);
                return 0;
            }
        }
    }

    const size_t bytes = depth == 8 ? 1u : 2u;
    const size_t y_row = (size_t)out->width * bytes;
    const size_t uv_row = ((size_t)out->width / 2u + out->width % 2u) * 2u * bytes;
    const uint32_t uv_rows = (out->height + 1u) / 2u;
    if (!s->xfer_bounce_failed && rn_video_bounce_ensure_locked(s, twin->alloc_bytes) == 0) {
        int brc = rn_video_copy_hwframe_with_twin_locked(
            s, hw, out->width, out->height, depth, twin,
            s->xfer_bounce_buf, 0, twin->layout.bpr[0],
            (size_t)twin->layout.offset[1], twin->layout.bpr[1]);
        if (brc == 0) {
            if (!s->xfer_bounce_coherent && ctx->vkInvalidateMappedMemoryRanges) {
                VkMappedMemoryRange rng = {
                    .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                    .memory = s->xfer_bounce_mem, .offset = 0, .size = VK_WHOLE_SIZE,
                };
                ctx->vkInvalidateMappedMemoryRanges(ctx->vk_dev, 1, &rng);
            }
            rn_copy_plane(out->y_plane, out->y_stride, s->xfer_bounce_map, twin->layout.bpr[0], y_row, out->height);
            rn_copy_plane(out->uv_plane, out->uv_stride, s->xfer_bounce_map + twin->layout.offset[1],
                          twin->layout.bpr[1], uv_row, uv_rows);
            twin->host_stale = false;
            share_io->twin_written = true;
            share_io->host_skipped = false;
            share_io->token_hi = twin->token_hi;
            share_io->token_lo = twin->token_lo;
            pthread_mutex_unlock(&s->xfer_lock);
            return 0;
        }
    }

    pthread_mutex_unlock(&s->xfer_lock);
    return rn_vk_video_transfer_picture(picture, out, allocation, allocation_bytes, owner, retain, release);
}

int rn_vk_video_publish_vram_twin(rn_vk_video_picture_t *picture,
                                  const rn_vk_video_vram_share_t *share,
                                  uint32_t post_unlock_seed) {
    if (!picture || !picture->session || !share || !share->twin_written || !share->surface_id)
        return -EINVAL;
    rn_vk_video_session_t *s = picture->session;
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (!ctx || !ctx->bridge_share_publish) return -ENOTSUP;

    pthread_mutex_lock(&s->xfer_lock);
    rn_video_twin_entry_t *twin = NULL;
    for (uint32_t i = 0; i < RN_VIDEO_TWIN_CACHE_MAX; i++) {
        rn_video_twin_entry_t *e = &s->twin_cache[i];
        if (e->buf != VK_NULL_HANDLE && e->surface_id == share->surface_id &&
            e->token_hi == share->token_hi && e->token_lo == share->token_lo) {
            twin = e;
            break;
        }
    }
    if (!twin) {
        pthread_mutex_unlock(&s->xfer_lock);
        return -ENOENT;
    }

    struct rn_uc_share_publish pub;
    struct rn_uc_share_publish_result res;
    memset(&pub, 0, sizeof(pub));
    memset(&res, 0, sizeof(res));
    pub.surface_id = twin->surface_id;
    pub.seed = post_unlock_seed;
    pub.token_hi = twin->token_hi;
    pub.token_lo = twin->token_lo;
    pub.flags = share->host_skipped ? RN_SHARE_HOST_STALE : 0u;
    pub.layout = twin->layout;

    int rc = ctx->bridge_share_publish(&pub, &res);
    if (rc == 0) {
        twin->published = true;
        twin->consumer_ok = res.consumer_ok;
        if (res.lookups != twin->last_lookups) {
            twin->last_lookups = res.lookups;
            twin->stale_without_lookup = 0;
        } else if (share->host_skipped) {
            twin->stale_without_lookup++;
        }
    }
    pthread_mutex_unlock(&s->xfer_lock);
    return rc;
}

int rn_vk_video_materialize_vram_twin(rn_vk_video_session_t *session,
                                      uint32_t surface_id,
                                      rn_vk_video_frame_out_t *out) {
    if (!session || !surface_id || !out || !out->y_plane || !out->uv_plane) return -EINVAL;
    rn_vk_video_ctx_t *ctx = session->ctx;
    if (!ctx || !ctx->direct_xfer_ready) return -ENOTSUP;

    pthread_mutex_lock(&session->xfer_lock);
    rn_video_twin_entry_t *twin = NULL;
    for (uint32_t i = 0; i < RN_VIDEO_TWIN_CACHE_MAX; i++) {
        if (session->twin_cache[i].buf != VK_NULL_HANDLE &&
            session->twin_cache[i].surface_id == surface_id) {
            twin = &session->twin_cache[i];
            break;
        }
    }
    if (!twin) { pthread_mutex_unlock(&session->xfer_lock); return -ENOENT; }
    if (!twin->host_stale) { pthread_mutex_unlock(&session->xfer_lock); return 0; }
    if (rn_video_xfer_init_locked(session) != 0 ||
        rn_video_bounce_ensure_locked(session, twin->alloc_bytes) != 0) {
        pthread_mutex_unlock(&session->xfer_lock);
        return -ENOMEM;
    }

    if (ctx->vkResetFences(ctx->vk_dev, 1, &session->xfer_fence) != VK_SUCCESS ||
        ctx->vkResetCommandPool(ctx->vk_dev, session->xfer_pool, 0) != VK_SUCCESS) {
        pthread_mutex_unlock(&session->xfer_lock);
        return -EIO;
    }
    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ctx->vkBeginCommandBuffer(session->xfer_cmd, &cbbi);
    VkBufferCopy reg = { .srcOffset = 0, .dstOffset = 0, .size = (VkDeviceSize)twin->alloc_bytes };
    ctx->vkCmdCopyBuffer(session->xfer_cmd, twin->buf, session->xfer_bounce_buf, 1, &reg);
    VkMemoryBarrier2 hb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
        .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
    };
    VkDependencyInfo dep = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &hb };
    ctx->vkCmdPipelineBarrier2(session->xfer_cmd, &dep);
    ctx->vkEndCommandBuffer(session->xfer_cmd);

    VkCommandBufferSubmitInfo cbsi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = session->xfer_cmd };
    VkSubmitInfo2 sub = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbsi };
    if (ctx->vkQueueSubmit2(ctx->tx_queue, 1, &sub, session->xfer_fence) != VK_SUCCESS ||
        ctx->vkWaitForFences(ctx->vk_dev, 1, &session->xfer_fence, VK_TRUE, 2000000000ULL) != VK_SUCCESS) {
        pthread_mutex_unlock(&session->xfer_lock);
        return -EIO;
    }
    if (!session->xfer_bounce_coherent && ctx->vkInvalidateMappedMemoryRanges) {
        VkMappedMemoryRange rng = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = session->xfer_bounce_mem, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        ctx->vkInvalidateMappedMemoryRanges(ctx->vk_dev, 1, &rng);
    }
    const size_t bpe = (twin->fourcc == 'x420' || twin->fourcc == 'xf20') ? 2u : 1u;
    const size_t y_row = (size_t)twin->width * bpe;
    const size_t uv_row = ((size_t)twin->width + 1u) / 2u * 2u * bpe;
    const uint32_t uv_h = (twin->height + 1u) / 2u;
    rn_copy_plane(out->y_plane, out->y_stride, session->xfer_bounce_map, twin->layout.bpr[0], y_row, twin->height);
    rn_copy_plane(out->uv_plane, out->uv_stride, session->xfer_bounce_map + twin->layout.offset[1],
                  twin->layout.bpr[1], uv_row, uv_h);
    twin->host_stale = false;
    pthread_mutex_unlock(&session->xfer_lock);
    return 0;
}

int rn_vk_video_transfer_picture(rn_vk_video_picture_t *picture,
                                 const rn_vk_video_frame_out_t *out,
                                 void *allocation, size_t allocation_bytes, void *owner,
                                 void (*retain)(void *), void (*release)(void *)) {
    if (!picture || !picture->session || !picture->frame || !out || !owner || !retain || !release) return -EINVAL;
    rn_vk_video_session_t *s = picture->session;
    rn_vk_video_ctx_t *ctx = s->ctx;
    rn_ff_api_t *ff = &ctx->ff;
    AVFrame *hw = picture->frame;
    const unsigned depth = picture->format == AV_PIX_FMT_NV12 ? 8 : 10;
    if (out->width != (unsigned)hw->width || out->height != (unsigned)hw->height ||
        out->bit_depth != depth || !out->y_plane || !out->uv_plane) return -EINVAL;
    const size_t bytes = depth == 8 ? 1 : 2;
    const size_t y_row = (size_t)out->width * bytes;
    const size_t uv_row = ((size_t)out->width / 2 + out->width % 2u) * 2 * bytes;
    const uint32_t uv_rows = out->height / 2u + out->height % 2u;

    uintptr_t start = 0;
    size_t span = 0;
    int layout = rn_video_import_span((uintptr_t)allocation, allocation_bytes,
                                      (uintptr_t)out->y_plane, out->y_stride,
                                      (uintptr_t)out->uv_plane, out->uv_stride,
                                      out->width, out->height, depth,
                                      ctx->host_addr_align, ctx->host_size_align,
                                      &start, &span);
    if (layout < 0) return -EINVAL;

    pthread_mutex_lock(&s->xfer_lock);
    // Fast path 1: Zero-copy persistent-host-import direct DMA into pooled IOSurface memory.
    if (layout > 0 && ctx->direct_xfer_ready && rn_video_xfer_init_locked(s) == 0) {
        rn_video_host_entry_t *entry =
            rn_video_host_cache_acquire_locked(s, start, span, owner, retain, release);
        if (entry) {
            entry->in_use = true;
            const size_t y_off = (uintptr_t)out->y_plane - start;
            const size_t uv_off = (uintptr_t)out->uv_plane - start;
            int drc = rn_video_copy_hwframe_to_vkbuf_locked(
                s, hw, out->width, out->height, depth,
                entry->buf, y_off, out->y_stride, uv_off, out->uv_stride);
            entry->in_use = false;
            if (drc == 0) {
                pthread_mutex_unlock(&s->xfer_lock);
                return 0;
            }
        }
    }
    // Fast path 2: Persistent HOST_CACHED Vulkan staging download (zero USERPTR/VA_MAP churn).
    if (ctx->direct_xfer_ready && !s->xfer_bounce_failed && rn_video_xfer_init_locked(s) == 0) {
        const size_t y_pitch = (y_row + 255u) & ~(size_t)255u;
        const size_t uv_pitch = (uv_row + 255u) & ~(size_t)255u;
        const size_t y_bytes = y_pitch * (size_t)out->height;
        const size_t uv_off = (y_bytes + 4095u) & ~(size_t)4095u;
        const size_t uv_bytes = uv_pitch * (size_t)uv_rows;
        const size_t total_bytes = (uv_off + uv_bytes + 4095u) & ~(size_t)4095u;
        if (y_pitch >= y_row && uv_pitch >= uv_row && total_bytes >= uv_off + uv_bytes &&
            rn_video_bounce_ensure_locked(s, total_bytes) == 0) {
            int brc = rn_video_copy_hwframe_to_vkbuf_locked(
                s, hw, out->width, out->height, depth,
                s->xfer_bounce_buf, 0, y_pitch, uv_off, uv_pitch);
            if (brc == 0) {
                if (!s->xfer_bounce_coherent && ctx->vkInvalidateMappedMemoryRanges) {
                    VkMappedMemoryRange rng = {
                        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                        .memory = s->xfer_bounce_mem,
                        .offset = 0,
                        .size = VK_WHOLE_SIZE,
                    };
                    ctx->vkInvalidateMappedMemoryRanges(ctx->vk_dev, 1, &rng);
                }
                rn_copy_plane(out->y_plane, out->y_stride, s->xfer_bounce_map, y_pitch, y_row, out->height);
                rn_copy_plane(out->uv_plane, out->uv_stride, s->xfer_bounce_map + uv_off, uv_pitch, uv_row, uv_rows);
                pthread_mutex_unlock(&s->xfer_lock);
                return 0;
            }
        }
    }

    // Fallback: FFmpeg av_hwframe_transfer_data into session's dedicated xfer_sw_frame.
    AVFrame *dst = s->xfer_sw_frame;
    int rc;
    if (layout == 0) {
        dst->format = picture->format;
        rc = ff->av_hwframe_transfer_data(dst, hw, 0);
        if (rc >= 0) {
            if (dst->format != (int)picture->format || dst->width != (int)out->width ||
                dst->height != (int)out->height || !dst->data[0] || !dst->data[1] ||
                dst->linesize[0] <= 0 || dst->linesize[1] <= 0 ||
                (size_t)dst->linesize[0] < y_row || (size_t)dst->linesize[1] < uv_row) {
                rc = -EIO;
            } else {
                rn_copy_plane(out->y_plane, out->y_stride, dst->data[0], (size_t)dst->linesize[0],
                              y_row, out->height);
                rn_copy_plane(out->uv_plane, out->uv_stride, dst->data[1], (size_t)dst->linesize[1],
                              uv_row, uv_rows);
                rc = 0;
            }
        }
        ff->av_frame_unref(dst);
        pthread_mutex_unlock(&s->xfer_lock);
        return rc;
    }

    dst->format = picture->format;
    dst->width = out->width;
    dst->height = out->height;
    dst->data[0] = out->y_plane;
    dst->data[1] = out->uv_plane;
    dst->linesize[0] = (int)out->y_stride;
    dst->linesize[1] = (int)out->uv_stride;
    rc = -ENOMEM;
    rn_plane_owner_t *ref = malloc(sizeof(*ref));
    if (!ref) goto done;
    ref->owner = owner;
    ref->release = release;
    retain(owner);
    dst->buf[0] = ff->av_buffer_create((uint8_t *)start, span, rn_plane_unref, ref, 0);
    if (!dst->buf[0]) {
        rn_plane_unref(ref, NULL);
        goto done;
    }
    rc = ff->av_hwframe_transfer_data(dst, hw, 0);
done:
    ff->av_frame_unref(dst);
    pthread_mutex_unlock(&s->xfer_lock);
    return rc;
}

// Outputs one decoded picture (picture callback, or a copy to host memory for the emit callback). The caller unrefs the frame.
static int rn_output_frame_locked(rn_vk_video_session_t *s, AVFrame *f, rn_vk_video_emit_fn emit_cb, void *user_ctx) {
    rn_vk_video_ctx_t *ctx = s->ctx;
    if (f->format != AV_PIX_FMT_VULKAN) return -ENOTSUP;

    void *opaque = NULL;
    if (f->opaque_ref && f->opaque_ref->data) {
        rn_opaque_box_t *box = (rn_opaque_box_t *)f->opaque_ref->data;
        opaque = box->frame_opaque;
    }

    if (s->picture_output) {
        AVHWFramesContext *frames = (AVHWFramesContext *)f->hw_frames_ctx->data;
        rn_vk_video_picture_t picture = {s, frames->sw_format, f, false};
        unsigned depth = frames->sw_format == AV_PIX_FMT_NV12 ? 8 :
                         frames->sw_format == AV_PIX_FMT_P010LE ? 10 : 0;
        return depth ? s->picture_output(s->picture_ctx, opaque, &picture, f->width, f->height, depth) : -ENOTSUP;
    }

    int rc = ctx->ff.av_hwframe_transfer_data(s->sw_frame, f, 0);
    if (rc < 0) { ctx->ff.av_frame_unref(s->sw_frame); return rc; }

    uint32_t bit_depth = 8;
    if (s->sw_frame->format == AV_PIX_FMT_P010LE || s->sw_frame->format == AV_PIX_FMT_P010BE) {
        bit_depth = 10;
    } else if (s->sw_frame->format != AV_PIX_FMT_NV12) {
        ctx->ff.av_frame_unref(s->sw_frame);
        return -ENOTSUP;
    }
    if (emit_cb) {
        emit_cb(user_ctx, opaque, (uint32_t)s->sw_frame->width, (uint32_t)s->sw_frame->height, bit_depth,
                s->sw_frame->data[0], (size_t)s->sw_frame->linesize[0], s->sw_frame->data[1], (size_t)s->sw_frame->linesize[1]);
    }
    ctx->ff.av_frame_unref(s->sw_frame);
    return 0;
}

// The picture of the packet just sent, if its decode started (see rn_vk_get_buffer2).
static int rn_output_early_locked(rn_vk_video_session_t *s, rn_vk_video_emit_fn emit_cb, void *user_ctx) {
    if (!s->early_frame->buf[0]) return 0;
    s->early_frame->width = s->avctx->width;                        // the coded size is padded to the macroblock; receive_frame would have cropped it
    s->early_frame->height = s->avctx->height;
    int rc = rn_output_frame_locked(s, s->early_frame, emit_cb, user_ctx);
    s->ctx->ff.av_frame_unref(s->early_frame);
    return rc;
}

// Frames FFmpeg returns were output already when their packet was decoded: only receive them, so that it can release its references.
static int rn_drain_frames_locked(rn_vk_video_session_t *s,
                                  rn_vk_video_emit_fn emit_cb,
                                  void *user_ctx,
                                  int *emitted_out) {
    (void)emit_cb; (void)user_ctx;
    rn_vk_video_ctx_t *ctx = s->ctx;
    for (;;) {
        int rc = ctx->ff.avcodec_receive_frame(s->avctx, s->hw_frame);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
            if (emitted_out) *emitted_out = 0;
            return 0;
        }
        ctx->ff.av_frame_unref(s->hw_frame);
        if (rc < 0) return rc;
    }
}

int rn_vk_video_decode_submit_timed(rn_vk_video_session_t *session,
                              const uint8_t *sample_data, size_t sample_size,
                              bool is_keyframe, int64_t pts, int64_t dts,
                              void *frame_opaque,
                              rn_vk_video_opaque_release_fn opaque_release,
                              rn_vk_video_emit_fn emit_cb,
                              void *user_ctx) {
    if (!session || !session->avctx || !sample_data || sample_size == 0 || sample_size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        if (opaque_release) opaque_release(frame_opaque);
        return -EINVAL;
    }

    rn_vk_video_ctx_t *ctx = session->ctx;
    pthread_mutex_lock(&session->lock);

    size_t need = sample_size + AV_INPUT_BUFFER_PADDING_SIZE;
    if (need > session->pkt_cap) {
        uint8_t *nb = (uint8_t *)realloc(session->pkt_buf, need);
        if (!nb) {
            pthread_mutex_unlock(&session->lock);
            if (opaque_release) opaque_release(frame_opaque);
            return -ENOMEM;
        }
        session->pkt_buf = nb;
        session->pkt_cap = need;
    }
    memcpy(session->pkt_buf, sample_data, sample_size);
    memset(session->pkt_buf + sample_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

    ctx->ff.av_packet_unref(session->pkt);
    session->pkt->data = session->pkt_buf;
    session->pkt->size = (int)sample_size;
    session->pkt->pts = pts;
    session->pkt->dts = dts;
    if (is_keyframe) session->pkt->flags |= AV_PKT_FLAG_KEY;

    if (frame_opaque || opaque_release) {
        rn_opaque_box_t *box = (rn_opaque_box_t *)calloc(1, sizeof(*box));
        if (!box) {
            ctx->ff.av_packet_unref(session->pkt);
            pthread_mutex_unlock(&session->lock);
            if (opaque_release) opaque_release(frame_opaque);
            return -ENOMEM;
        }
        box->frame_opaque = frame_opaque;
        box->release_fn = opaque_release;
        session->pkt->opaque_ref =
            ctx->ff.av_buffer_create((uint8_t *)box, sizeof(*box), rn_opaque_box_free, NULL, 0);
        if (!session->pkt->opaque_ref) {
            free(box);
            ctx->ff.av_packet_unref(session->pkt);
            pthread_mutex_unlock(&session->lock);
            if (opaque_release) opaque_release(frame_opaque);
            return -ENOMEM;
        }
    }

    int rc = ctx->ff.avcodec_send_packet(session->avctx, session->pkt);
    if (rc == AVERROR(EAGAIN)) {
        rc = rn_drain_frames_locked(session, emit_cb, user_ctx, NULL);
        if (rc == 0) {
            rc = ctx->ff.avcodec_send_packet(session->avctx, session->pkt);
        }
    }
    ctx->ff.av_packet_unref(session->pkt);

    if (rc < 0) {
        ctx->ff.av_frame_unref(session->early_frame);
        pthread_mutex_unlock(&session->lock);
        return rc;
    }

    rc = rn_output_early_locked(session, emit_cb, user_ctx);
    int rc2 = rn_drain_frames_locked(session, emit_cb, user_ctx, NULL);
    pthread_mutex_unlock(&session->lock);
    return rc ? rc : rc2;
}

int rn_vk_video_decode_flush(rn_vk_video_session_t *session,
                             rn_vk_video_emit_fn emit_cb,
                             void *user_ctx) {
    if (!session || !session->avctx) return -EINVAL;
    rn_vk_video_ctx_t *ctx = session->ctx;
    pthread_mutex_lock(&session->lock);
    int rc = ctx->ff.avcodec_send_packet(session->avctx, NULL);
    if (rc == AVERROR(EAGAIN)) {
        rc = rn_drain_frames_locked(session, emit_cb, user_ctx, NULL);
        if (rc == 0) rc = ctx->ff.avcodec_send_packet(session->avctx, NULL);
    }
    if (rc == 0 || rc == AVERROR_EOF) {
        rc = rn_drain_frames_locked(session, emit_cb, user_ctx, NULL);
    }
    ctx->ff.avcodec_flush_buffers(session->avctx);
    pthread_mutex_unlock(&session->lock);
    return rc;
}

typedef struct {
    rn_vk_video_frame_out_t *out;
    int                      got_frame;
} rn_copy_frame_ctx_t;

static void rn_copy_plane(uint8_t *dst, size_t dst_stride,
                          const uint8_t *src, size_t src_stride,
                          size_t row_bytes, uint32_t rows) {
    for (uint32_t r = 0; r < rows; r++) {
        memcpy(dst + (size_t)r * dst_stride, src + (size_t)r * src_stride, row_bytes);
    }
}

static void rn_copy_frame_cb(void *user_ctx, void *frame_opaque,
                             uint32_t width, uint32_t height, uint32_t bit_depth,
                             const uint8_t *y_plane, size_t y_stride,
                             const uint8_t *uv_plane, size_t uv_stride) {
    (void)frame_opaque;
    rn_copy_frame_ctx_t *c = (rn_copy_frame_ctx_t *)user_ctx;
    if (!c || !c->out || !y_plane || !uv_plane) return;
    rn_vk_video_frame_out_t *out = c->out;
    uint32_t copy_w = (out->width && out->width < width) ? out->width : width;
    uint32_t copy_h = (out->height && out->height < height) ? out->height : height;
    size_t bpp = (bit_depth > 8) ? 2u : 1u;
    size_t row_bytes = (size_t)copy_w * bpp;

    if (out->y_plane && out->y_stride >= row_bytes) {
        rn_copy_plane(out->y_plane, out->y_stride, y_plane, y_stride, row_bytes, copy_h);
    }
    if (out->uv_plane && out->uv_stride >= row_bytes) {
        rn_copy_plane(out->uv_plane, out->uv_stride, uv_plane, uv_stride, row_bytes, (copy_h + 1u) / 2u);
    }
    out->width = copy_w;
    out->height = copy_h;
    out->bit_depth = bit_depth;
    c->got_frame = 1;
}

int rn_vk_video_decode_frame(rn_vk_video_session_t *session,
                             const uint8_t *sample_data, size_t sample_size,
                             bool is_keyframe, uint64_t pts_ns,
                             rn_vk_video_frame_out_t *out_frame) {
    if (!out_frame) return -EINVAL;
    rn_copy_frame_ctx_t copy = {.out = out_frame, .got_frame = 0};
    int rc = rn_vk_video_decode_submit(session, sample_data, sample_size, is_keyframe,
                                       (int64_t)pts_ns, NULL, NULL, rn_copy_frame_cb, &copy);
    if (rc < 0) return rc;
    return copy.got_frame ? 0 : -EAGAIN;
}

#else // !RN_HAVE_FFMPEG_HEADERS

struct rn_vk_video_ctx {
    rn_vk_video_caps_t caps;
};

struct rn_vk_video_session {
    int unused;
};

rn_vk_video_ctx_t *rn_vk_video_open(const char *vk_dir_override, rn_vk_video_caps_t *caps_out) {
    (void)vk_dir_override;
    if (caps_out) {
        memset(caps_out, 0, sizeof(*caps_out));
        snprintf(caps_out->status_reason, sizeof(caps_out->status_reason),
                 "built without FFmpeg LGPL headers (RN_HAVE_FFMPEG_HEADERS=0)");
    }
    return NULL;
}

rn_vk_video_ctx_t *rn_vk_video_open_shared(const rn_vk_video_shared_device_t *shared,
                                           const char *av_dir_override,
                                           rn_vk_video_caps_t *caps_out) {
    (void)shared;
    (void)av_dir_override;
    if (caps_out) {
        memset(caps_out, 0, sizeof(*caps_out));
        snprintf(caps_out->status_reason, sizeof(caps_out->status_reason),
                 "built without FFmpeg LGPL headers (RN_HAVE_FFMPEG_HEADERS=0)");
    }
    return NULL;
}

void rn_vk_video_close(rn_vk_video_ctx_t *ctx) { free(ctx); }
const rn_vk_video_caps_t *rn_vk_video_caps(const rn_vk_video_ctx_t *ctx) { return ctx ? &ctx->caps : NULL; }

int rn_vk_video_session_create(rn_vk_video_ctx_t *ctx, const rn_vk_video_config_t *cfg,
                               rn_vk_video_session_t **out_session) {
    (void)ctx;
    (void)cfg;
    if (out_session) *out_session = NULL;
    return -ENOTSUP;
}

void rn_vk_video_session_destroy(rn_vk_video_session_t *session) { free(session); }

void rn_vk_video_set_picture_output(rn_vk_video_session_t *session,
                                    rn_vk_video_picture_fn output, void *user_ctx) {
    (void)session; (void)output; (void)user_ctx;
}

int rn_vk_video_transfer_picture(rn_vk_video_picture_t *picture,
                                 const rn_vk_video_frame_out_t *out,
                                 void *allocation, size_t allocation_bytes, void *owner,
                                 void (*retain)(void *), void (*release)(void *)) {
    (void)picture; (void)out; (void)allocation; (void)allocation_bytes; (void)owner; (void)retain; (void)release;
    return -ENOTSUP;
}

int rn_vk_video_transfer_picture_vram(rn_vk_video_picture_t *picture,
                                      const rn_vk_video_frame_out_t *out,
                                      void *allocation, size_t allocation_bytes, void *owner,
                                      void (*retain)(void *), void (*release)(void *),
                                      rn_vk_video_vram_share_t *share_io) {
    (void)picture; (void)out; (void)allocation; (void)allocation_bytes; (void)owner; (void)retain; (void)release; (void)share_io;
    return -ENOTSUP;
}

int rn_vk_video_publish_vram_twin(rn_vk_video_picture_t *picture,
                                  const rn_vk_video_vram_share_t *share,
                                  uint32_t post_unlock_seed) {
    (void)picture; (void)share; (void)post_unlock_seed;
    return -ENOTSUP;
}

int rn_vk_video_materialize_vram_twin(rn_vk_video_session_t *session,
                                      uint32_t surface_id,
                                      rn_vk_video_frame_out_t *out) {
    (void)session; (void)surface_id; (void)out;
    return -ENOTSUP;
}

rn_vk_video_picture_t *rn_vk_video_picture_detach(rn_vk_video_picture_t *picture) {
    (void)picture;
    return NULL;
}

void rn_vk_video_picture_release(rn_vk_video_picture_t *picture) {
    (void)picture;
}

int rn_vk_video_decode_frame(rn_vk_video_session_t *session,
                             const uint8_t *sample_data, size_t sample_size,
                             bool is_keyframe, uint64_t pts_ns,
                             rn_vk_video_frame_out_t *out_frame) {
    (void)session; (void)sample_data; (void)sample_size; (void)is_keyframe; (void)pts_ns; (void)out_frame;
    return -ENOTSUP;
}

int rn_vk_video_decode_submit_timed(rn_vk_video_session_t *session,
                              const uint8_t *sample_data, size_t sample_size,
                              bool is_keyframe, int64_t pts, int64_t dts,
                              void *frame_opaque,
                              rn_vk_video_opaque_release_fn opaque_release,
                              rn_vk_video_emit_fn emit_cb,
                              void *user_ctx) {
    (void)session; (void)sample_data; (void)sample_size; (void)is_keyframe; (void)pts; (void)dts;
    (void)emit_cb; (void)user_ctx;
    if (opaque_release) opaque_release(frame_opaque);
    return -ENOTSUP;
}

int rn_vk_video_decode_flush(rn_vk_video_session_t *session,
                             rn_vk_video_emit_fn emit_cb,
                             void *user_ctx) {
    (void)session; (void)emit_cb; (void)user_ctx;
    return -ENOTSUP;
}

#endif

int rn_vk_video_decode_submit(rn_vk_video_session_t *session,
                              const uint8_t *sample_data, size_t sample_size,
                              bool is_keyframe, int64_t pts, void *frame_opaque,
                              rn_vk_video_opaque_release_fn opaque_release,
                              rn_vk_video_emit_fn emit_cb, void *user_ctx) {
    return rn_vk_video_decode_submit_timed(session, sample_data, sample_size, is_keyframe,
                                          pts, INT64_MIN, frame_opaque, opaque_release,
                                          emit_cb, user_ctx);
}
