// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors

// A stand-in for the VCN encoder, for tools/rn_vt_encode_test.m: the functions of rn_vk_video_encode.h that reach the card, served by Apple's software encoder. Everything in
// RedNaviVideo/rn_vt_encoder.m then runs with real streams and no Vulkan device. FAKE_FAIL_AT=n makes picture n fail as a card that does not answer; FAKE_NO_DEVICE=1 has no encoder.
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include "rn_vk_venc_device.h"

struct rn_vk_venc_session { rn_vk_venc_config_t cfg; VTCompressionSessionRef vt; NSMutableData *last; NSMutableData *hdr; BOOL key; OSStatus st; unsigned n; };

int fake_updates, fake_live;
BOOL rn_vcn_ready(void) { return YES; }
const char *rn_vk_dir(void) { return "/nowhere"; }
void rn_log(const char *fmt, ...) { va_list a; va_start(a, fmt); printf("    log: "); vprintf(fmt, a); printf("\n"); va_end(a); }

rn_vk_venc_ctx_t *fake_open_own(const char *dir, rn_vk_venc_caps_t *caps) {
    (void)dir;
    memset(caps, 0, sizeof(*caps));
    if (getenv("FAKE_NO_DEVICE")) { strcpy(caps->status_reason, "none, as asked"); return NULL; }
    caps->codecs_mask = RN_VENC_MASK_H264 | RN_VENC_MASK_HEVC;
    for (int i = 0; i < 2; i++) { caps->max_width[i] = i ? 8192 : 4096; caps->max_height[i] = i ? 4352 : 4096; }
    strcpy(caps->status_reason, "software stand-in");
    return (rn_vk_venc_ctx_t *)caps;
}

static void add_nal(NSMutableData *d, const uint8_t *p, size_t n) { [d appendBytes:"\0\0\0\1" length:4]; [d appendBytes:p length:n]; }

static void got(void *ref, void *f, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb) {
    (void)f; (void)fl;
    rn_vk_venc_session_t *s = ref;
    s->st = st;
    if (st || !sb) return;
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
    const BOOL hevc = s->cfg.codec == RN_VENC_HEVC;
    CFArrayRef all = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    s->key = !(all && CFArrayGetCount(all) && CFDictionaryGetValue(CFArrayGetValueAtIndex(all, 0), kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue);   // Apple's HEVC encoder writes "false"
    if (!s->hdr) {
        s->hdr = [NSMutableData data];
        size_t n = 0;
        if (hevc) CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, NULL, NULL, &n, NULL); else CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, NULL, NULL, &n, NULL);
        for (size_t i = 0; i < n; i++) {
            const uint8_t *p; size_t len;
            if (hevc) CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &p, &len, NULL, NULL); else CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &p, &len, NULL, NULL);
            add_nal(s->hdr, p, len);
        }
    }
    s->last = [NSMutableData data];
    if (s->key) [s->last appendData:s->hdr];                        // the VCN repeats them in front of a key frame
    CMBlockBufferRef b = CMSampleBufferGetDataBuffer(sb);
    NSMutableData *raw = [NSMutableData dataWithLength:CMBlockBufferGetDataLength(b)];
    CMBlockBufferCopyDataBytes(b, 0, raw.length, raw.mutableBytes);
    const uint8_t *p = raw.bytes;
    for (size_t o = 0; o + 4 <= raw.length;) { const uint32_t n = OSReadBigInt32(p, o); add_nal(s->last, p + o + 4, n); o += 4 + n; }
}

static int feed(rn_vk_venc_session_t *s, CVPixelBufferRef pb, bool key) {
    s->last = nil;
    const OSStatus st = VTCompressionSessionEncodeFrame(s->vt, pb, CMTimeMake(s->n++, 60), kCMTimeInvalid, (__bridge CFDictionaryRef)@{(id)kVTEncodeFrameOptionKey_ForceKeyFrame: @(key)}, NULL, NULL);
    VTCompressionSessionCompleteFrames(s->vt, kCMTimeInvalid);
    return st || s->st || !s->last ? -EIO : 0;
}

int fake_session_create(rn_vk_venc_ctx_t *c, const rn_vk_venc_config_t *cfg, rn_vk_venc_session_t **out) {
    (void)c;
    rn_vk_venc_session_t *s = calloc(1, sizeof(*s));
    s->cfg = *cfg;
    const BOOL hevc = cfg->codec == RN_VENC_HEVC;
    NSDictionary *spec = @{(id)kVTVideoEncoderSpecification_EncoderID: hevc ? @"com.apple.videotoolbox.videoencoder.hevc.vcp" : @"com.apple.videotoolbox.videoencoder.h264"};
    const OSStatus st = VTCompressionSessionCreate(NULL, (int)cfg->width, (int)cfg->height, hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264, (__bridge CFDictionaryRef)spec, NULL, NULL, got, s, &s->vt);
    if (st) { printf("    fake: Apple's encoder: %d\n", (int)st); free(s); return -ENODEV; }
    VTSessionSetProperty(s->vt, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(s->vt, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(s->vt, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(cfg->target_bitrate_bps));
    VTSessionSetProperty(s->vt, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(cfg->gop_length));
    CVPixelBufferRef pb = NULL;                                     // one picture, for the parameter sets
    CVPixelBufferCreate(NULL, cfg->width, cfg->height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, NULL, &pb);
    const int rc = feed(s, pb, true);
    CVPixelBufferRelease(pb);
    s->n = 0;
    fake_live++;
    *out = s;
    return rc;
}
void fake_session_destroy(rn_vk_venc_session_t *s) {
    if (!s) return;
    VTCompressionSessionInvalidate(s->vt);
    CFRelease(s->vt);
    s->last = s->hdr = nil;
    free(s);
    fake_live--;
}
int fake_get_headers(rn_vk_venc_session_t *s, uint8_t *dst, size_t cap, size_t *n) {
    if (s->hdr.length > cap) return -ENOSPC;
    memcpy(dst, s->hdr.bytes, s->hdr.length);
    *n = s->hdr.length;
    return 0;
}
int fake_update(rn_vk_venc_session_t *s, uint64_t rate, uint64_t max, uint32_t num, uint32_t den, uint32_t gop) {
    (void)max; (void)num; (void)den; (void)gop;
    fake_updates++;
    return VTSessionSetProperty(s->vt, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(rate));
}
static int give(rn_vk_venc_session_t *s, CVPixelBufferRef pb, bool key, int64_t pts, rn_vk_venc_frame_out_t *o) {
    const char *f = getenv("FAKE_FAIL_AT");
    int rc = f && atoi(f) == (int)s->n ? -ETIMEDOUT : feed(s, pb, key || s->n == 0);
    CVPixelBufferRelease(pb);
    if (rc) return rc;
    if (s->last.length > o->bitstream_cap) return -ENOSPC;
    memcpy(o->bitstream, s->last.bytes, s->last.length);
    o->bitstream_size = s->last.length;
    o->is_keyframe = s->key;
    o->pts = o->dts = pts;
    return 0;
}
int fake_encode_frame(rn_vk_venc_session_t *s, const rn_vk_venc_frame_in_t *in, rn_vk_venc_frame_out_t *o) {
    CVPixelBufferRef pb = NULL;
    CVPixelBufferCreate(NULL, in->width, in->height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, NULL, &pb);
    CVPixelBufferLockBaseAddress(pb, 0);
    for (int p = 0; p < 2; p++) for (uint32_t y = 0; y < in->height >> p; y++)
        memcpy((uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, p) + y * CVPixelBufferGetBytesPerRowOfPlane(pb, p), (p ? in->uv_plane : in->y_plane) + y * (p ? in->uv_stride : in->y_stride), in->width);
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return give(s, pb, in->force_keyframe, in->pts, o);
}
int fake_encode_frame_rgb(rn_vk_venc_session_t *s, const rn_vk_venc_rgb_frame_in_t *in, rn_vk_venc_frame_out_t *o) {
    CVPixelBufferRef pb = NULL;
    CVPixelBufferCreateWithBytes(NULL, in->width, in->height, kCVPixelFormatType_32BGRA, (void *)in->rgb_plane, in->rgb_stride, NULL, NULL, NULL, &pb);
    return give(s, pb, in->force_keyframe, in->pts, o);
}

int fake_wait_writers(rn_vk_venc_session_t *s) { (void)s; return 0; }
