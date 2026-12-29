// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// The VCN's H.264 and HEVC encoder as a VideoToolbox encoder, registered in the process the Metal plug-in is loaded into, the way rn_vt_decoder.m registers the decoder.
//
// The legacy plug-in rebound the VTCompressionSession calls of every image that is not Apple's. A registered encoder needs none of that: VideoToolbox lists it, picks it for
// sessions that want hardware and converts the pictures to a format it takes, no import table is written to (but one entry in Discord, rn_vt_lowlatency.m), and Apple's own
// frameworks find it too. The encoder
// itself (rn_vk_video_encode.c) is darrenintr's; the session and property code follows the legacy bridge (rn_vt_bridge.m at 809bf30).
//
// Off by default: RN_VT_ENCODE=1 turns it on for one process, the file /Users/Shared/rednavi-vtenc-on for all; RN_VT_ENCODE=0 wins over the file. WindowServer never.
// Limits: 8 bits, no B frames, BT.709 video range, and the profile is the encoder's own whatever level the client names.
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

#include "rn_vk_venc_device.h"

void rn_log(const char *fmt, ...);
const char *rn_vk_dir(void);
BOOL rn_vcn_ready(void);                                            // rn_vt_decoder.m
void rn_vt_lowlatency_install(void);                                // rn_vt_lowlatency.m

// --------------------------------------------------------------------------------------------------------------------------------- the private encoder interface

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef struct OpaqueCMBaseClass *CMBaseClassID;
typedef struct OpaqueVTVideoEncoder *VTVideoEncoderRef;
typedef struct OpaqueVTVideoEncoderSession *VTVideoEncoderSession;
typedef struct OpaqueVTVideoEncoderFrame *VTVideoEncoderFrame;

#pragma pack(push, 4)
typedef struct {
    uint32_t version;                                               // CMBaseClassVersion (32 bits on x86_64)
    size_t derivedStorageSize;
    Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
    OSStatus (*invalidate)(CMBaseObjectRef);
    void (*finalize)(CMBaseObjectRef);
    CFStringRef (*copyDebugDescription)(CMBaseObjectRef);
    OSStatus (*copyProperty)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
    OSStatus (*setProperty)(CMBaseObjectRef, CFStringRef, CFTypeRef);
    OSStatus (*notificationBarrier)(CMBaseObjectRef);
    const void *protocolTable;
} rn_cm_base_class;

// Read off VideoToolbox of macOS 26.7.5 with a dummy encoder that logged each call. From version 2 on, prepareToEncodeFrames is called. The slots after it were never called; they stay NULL.
typedef struct {
    uint32_t version;
    OSStatus (*startSession)(VTVideoEncoderRef, VTVideoEncoderSession, CMVideoDimensions);
    OSStatus (*encodeFrame)(VTVideoEncoderRef, VTVideoEncoderFrame, CVPixelBufferRef, CMTime pts, CMTime duration, CFDictionaryRef options, VTEncodeInfoFlags *);
    OSStatus (*completeFrames)(VTVideoEncoderRef, CMTime until);
    OSStatus (*copySupportedPropertyDictionary)(VTVideoEncoderRef, CFDictionaryRef *);
    OSStatus (*setProperties)(VTVideoEncoderRef, CFDictionaryRef);
    OSStatus (*copySerializableProperties)(VTVideoEncoderRef, CFAllocatorRef, CFDictionaryRef *);
    OSStatus (*prepareToEncodeFrames)(VTVideoEncoderRef);
    void *reserved[16];
} rn_vt_encoder_class;

typedef struct { uint8_t pad[4]; rn_cm_base_class c; } rn_padded_base_class;
typedef struct { uint8_t pad[4]; rn_vt_encoder_class c; } rn_padded_encoder_class;
#pragma pack(pop)

typedef struct {
    const void *reserved;
    const rn_cm_base_class *baseClass;
    const rn_vt_encoder_class *encoderClass;
} rn_vt_encoder_vtable;

_Static_assert(__builtin_offsetof(rn_padded_base_class, c.derivedStorageSize) == 8, "CMBaseClass function pointers must be 8-byte aligned");
_Static_assert(__builtin_offsetof(rn_padded_encoder_class, c.startSession) == 8, "VTVideoEncoderClass function pointers must be 8-byte aligned");

extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *vtable, CMBaseClassID, CMBaseObjectRef *);
extern void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
extern CMBaseClassID VTVideoEncoderGetClassID(void);
extern OSStatus VTEncoderSessionEmitEncodedFrame(VTVideoEncoderSession, VTVideoEncoderFrame, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);
extern OSStatus VTEncoderSessionSetPixelBufferAttributes(VTVideoEncoderSession, CFDictionaryRef);
extern OSStatus VTRegisterVideoEncoderWithInfo(FourCharCode codec, CFDictionaryRef info, OSStatus (*factory)(FourCharCode, CFAllocatorRef, VTVideoEncoderRef *));

// ------------------------------------------------------------------------------------------------------------------------------------------ the encoder's device

// One Vulkan device for the process, opened by the first session and kept. Its sessions share two queues, and vkQueueSubmit wants a queue used by one thread at a time.
static pthread_mutex_t g_card = PTHREAD_MUTEX_INITIALIZER;
static rn_vk_venc_ctx_t *g_ctx;
static rn_vk_venc_caps_t g_caps;
static atomic_int g_dead;                                           // the card did not finish a picture: no new session is made in this process, VideoToolbox's own encoder takes over

static rn_vk_venc_ctx_t *rn_open_device(void) {
    static dispatch_once_t once;
    if (atomic_load(&g_dead)) return NULL;
    dispatch_once(&once, ^{
        g_ctx = rn_vk_venc_open_own(rn_vk_dir(), &g_caps);
        rn_log("RedNaviVTEncoder: %s in %s: codecs 0x%x, %s", g_ctx ? "device open" : "no device", getprogname(), g_caps.codecs_mask, g_caps.status_reason);
    });
    return g_ctx;
}

// ------------------------------------------------------------------------------------------------------------------------------------------------------ a session

enum { RN_ROOM = 3 };                                               // pictures accepted and not yet encoded
static const int64_t kRoomWait = 12 * NSEC_PER_SEC;                 // longer than the two 5 s waits a stuck picture can take in rn_vk_video_encode.c

@interface RNVTEncoder : NSObject {
@public
    VTVideoEncoderSession vt;
    CMVideoCodecType codec;
    dispatch_queue_t work;                                          // owns everything below it; the card is waited for here
    dispatch_queue_t out;                                           // the client's callback runs here, never on the queue the session's own calls wait for
    dispatch_semaphore_t room;
    rn_vk_venc_config_t cfg;
    rn_vk_venc_session_t *enc;
    CMVideoFormatDescriptionRef fmt;
    uint8_t *annexb, *avcc;
    size_t cap;
    BOOL rateLimited;
    NSMutableDictionary *kept;                                      // properties that are stored and given back, without an effect on the stream
    BOOL closed;                                                    // on out: VideoToolbox's session is gone, nothing is emitted any more
    atomic_int invalid;                                             // nothing more is accepted
    BOOL torn;                                                      // on work: the session is gone and is not made again
    unsigned encoded, failed;
}
@end

static char kWorkKey, kOutKey;

@implementation RNVTEncoder
- (instancetype)init {
    if (!(self = [super init])) return nil;
    work = dispatch_queue_create("org.rednavi.vt.encode", DISPATCH_QUEUE_SERIAL);
    out = dispatch_queue_create("org.rednavi.vt.encode.out", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_set_specific(work, &kWorkKey, (__bridge void *)self, NULL);
    dispatch_queue_set_specific(out, &kOutKey, (__bridge void *)self, NULL);
    room = dispatch_semaphore_create(RN_ROOM);
    kept = [NSMutableDictionary dictionary];
    return self;
}
- (void)dealloc {
    if (fmt) CFRelease(fmt);
    free(annexb);
    free(avcc);
}
@end

typedef struct { void *obj; } rn_encoder_storage;                   // a retained RNVTEncoder
static RNVTEncoder *rn_of(void *o) { return (__bridge RNVTEncoder *)((rn_encoder_storage *)CMBaseObjectGetDerivedStorage((CMBaseObjectRef)o))->obj; }

static void rn_on_work(RNVTEncoder *e, dispatch_block_t block) {
    if (dispatch_get_specific(&kWorkKey) == (__bridge void *)e) block();
    else dispatch_sync(e->work, block);
}
static void rn_drain(RNVTEncoder *e) {
    rn_on_work(e, ^{});
    if (dispatch_get_specific(&kOutKey) != (__bridge void *)e) dispatch_sync(e->out, ^{});
}

static CMVideoFormatDescriptionRef rn_make_format(rn_vk_venc_session_t *enc, rn_vk_venc_codec_t codec) {
    uint8_t hdr[4096];
    size_t len = 0;
    if (rn_vk_venc_get_headers(enc, hdr, sizeof(hdr), &len) || len <= 2) return NULL;
    const uint8_t *set[12] = {0};
    size_t size[12] = {0};
    const int n = rn_vk_venc_extract_param_sets(codec, hdr, len, set, size, 12);
    CMVideoFormatDescriptionRef fmt = NULL;
    if (codec == RN_VENC_H264 && n >= 2) CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, (size_t)n, set, size, 4, &fmt);
    if (codec == RN_VENC_HEVC && n >= 3) CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, (size_t)n, set, size, 4, NULL, &fmt);
    return fmt;
}

// On work.
static OSStatus rn_ensure_session(RNVTEncoder *e) {
    if (e->enc) return noErr;
    if (e->torn) return kVTInvalidSessionErr;                       // not `invalid`: a picture accepted before the end still gets its session
    if (atomic_load(&g_dead) || !g_ctx) return kVTVideoEncoderMalfunctionErr;
    if (!e->cap) {
        const size_t cap = (size_t)e->cfg.width * e->cfg.height * 2 + 65536;
        e->annexb = malloc(cap);
        e->avcc = malloc(cap);
        if (!e->annexb || !e->avcc) return kVTAllocationFailedErr;
        e->cap = cap;
    }
    pthread_mutex_lock(&g_card);
    const int rc = rn_vk_venc_session_create(g_ctx, &e->cfg, &e->enc);
    if (!rc && e->enc) e->fmt = rn_make_format(e->enc, e->cfg.codec);
    if (e->enc && !e->fmt) { rn_vk_venc_session_destroy(e->enc); e->enc = NULL; }
    pthread_mutex_unlock(&g_card);
    if (!e->enc) {
        rn_log("RedNaviVTEncoder: session %ux%u not made (%d)", e->cfg.width, e->cfg.height, rc);
        return kVTVideoEncoderMalfunctionErr;
    }
    return noErr;
}

static void rn_close(RNVTEncoder *e) {
    if (!e) return;
    if (atomic_exchange(&e->invalid, 1)) {
        // Closed before, perhaps from the client's callback, which may still run: VideoToolbox frees what that callback returns to as soon as we are done here.
        if (dispatch_get_specific(&kOutKey) != (__bridge void *)e && dispatch_get_specific(&kWorkKey) != (__bridge void *)e) dispatch_sync(e->out, ^{});
        return;
    }
    rn_drain(e);                                                    // what was accepted still reaches the client
    rn_on_work(e, ^{
        e->torn = YES;
        if (!e->enc) return;
        pthread_mutex_lock(&g_card);
        rn_vk_venc_session_destroy(e->enc);
        pthread_mutex_unlock(&g_card);
        e->enc = NULL;
        rn_log("RedNaviVTEncoder: session closed, %u pictures encoded, %u failed", e->encoded, e->failed);
    });
    if (dispatch_get_specific(&kOutKey) == (__bridge void *)e) e->closed = YES;     // closed from the client's callback: what is still queued behind it is dropped
    else dispatch_sync(e->out, ^{ e->closed = YES; });
}

static OSStatus rn_invalidate(CMBaseObjectRef o) { rn_close(rn_of(o)); return noErr; }
static void rn_finalize(CMBaseObjectRef o) {
    rn_encoder_storage *st = CMBaseObjectGetDerivedStorage(o);
    if (!st->obj) return;
    RNVTEncoder *e = CFBridgingRelease(st->obj);
    st->obj = NULL;
    rn_close(e);
}
static CFStringRef rn_describe(CMBaseObjectRef o) { (void)o; return CFSTR("RedNavi VCN encoder"); }

// A key frame is what a viewer who lost a picture asks for, and until all of it is through he sees the old one. 0.3 s of the rate is also what WebRTC's own encoders allow one.
static uint32_t rn_frame_ms(void) {
    const char *e = getenv("RN_VT_ENCODE_FRAME_MS");                // for tests; 0 = no limit
    return e ? (uint32_t)MIN(10000, MAX(0, atoi(e))) : 300;
}

static rn_vk_venc_rc_mode_t rn_rate_mode(void) {
    const char *e = getenv("RN_VT_ENCODE_RC");                      // for tests
    return e && !strcmp(e, "cbr") ? RN_VENC_RC_CBR : RN_VENC_RC_VBR;
}

static OSStatus rn_start_session(VTVideoEncoderRef o, VTVideoEncoderSession vt, CMVideoDimensions dim) {
    RNVTEncoder *e = rn_of(o);
    const rn_vk_venc_codec_t codec = e->codec == kCMVideoCodecType_HEVC ? RN_VENC_HEVC : RN_VENC_H264;
    const rn_vk_venc_config_t want = {
        .codec = codec, .width = (uint32_t)dim.width, .height = (uint32_t)dim.height, .bit_depth = 8, .fps_num = 60, .fps_den = 1, .gop_length = 60, .max_frame_ms = rn_frame_ms(),
        .rc_mode = rn_rate_mode(), .target_bitrate_bps = 8000000, .max_bitrate_bps = 12000000, .constant_qp = 26,
    };
    OSStatus st = noErr;
    if (dim.width <= 0 || dim.height <= 0 || rn_vk_venc_validate_config(&want, &e->cfg)) st = kVTCouldNotFindVideoEncoderErr;
    else if (!rn_open_device() || !(g_caps.codecs_mask & (1u << codec))) st = kVTCouldNotFindVideoEncoderErr;
    else if (e->cfg.width > g_caps.max_width[codec] || e->cfg.height > g_caps.max_height[codec]) st = kVTCouldNotFindVideoEncoderErr;
    if (!st) {
        e->vt = vt;
        // VideoToolbox converts whatever else the client has to one of these.
        NSDictionary *attrs = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @[@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange), @(kCVPixelFormatType_32BGRA)],
            (__bridge NSString *)kCVPixelBufferWidthKey: @(dim.width),
            (__bridge NSString *)kCVPixelBufferHeightKey: @(dim.height),
            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
        };
        st = VTEncoderSessionSetPixelBufferAttributes(vt, (__bridge CFDictionaryRef)attrs);
    }
    rn_log("RedNaviVTEncoder: session %s %dx%d in %s: %d", codec == RN_VENC_HEVC ? "HEVC" : "H.264", dim.width, dim.height, getprogname(), (int)st);
    return st;
}

static OSStatus rn_prepare(VTVideoEncoderRef o) {
    RNVTEncoder *e = rn_of(o);
    if (atomic_load(&e->invalid)) return kVTInvalidSessionErr;
    __block OSStatus st = noErr;
    rn_on_work(e, ^{ st = rn_ensure_session(e); });
    return st;
}

// On work. The parameter sets stay in the format description, as in Apple's sample buffers.
static OSStatus rn_make_sample(RNVTEncoder *e, const rn_vk_venc_frame_out_t *o, CMTime pts, CMTime duration, CMSampleBufferRef *out) {
    uint32_t nalus = 0;
    const int n = rn_vk_venc_annexb_to_length_prefixed_vcl(o->bitstream, o->bitstream_size, e->cfg.codec, e->avcc, e->cap, &nalus);
    if (n <= 0) return kVTVideoEncoderMalfunctionErr;
    const size_t size = (size_t)n;
    CMBlockBufferRef block = NULL;
    OSStatus st = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, NULL, NULL, 0, size, kCMBlockBufferAssureMemoryNowFlag, &block);
    if (!st) st = CMBlockBufferReplaceDataBytes(e->avcc, block, 0, size);
    const CMSampleTimingInfo timing = {.duration = duration, .presentationTimeStamp = pts, .decodeTimeStamp = kCMTimeInvalid};    // no reordering
    if (!st) st = CMSampleBufferCreateReady(NULL, block, e->fmt, 1, 1, &timing, 1, &size, out);
    if (block) CFRelease(block);
    if (st) return st;
    // Set on key frames too: WebRTC reads "key frame" as "the attachments are there and NotSync is not among them".
    CFArrayRef all = CMSampleBufferGetSampleAttachmentsArray(*out, true);
    if (all && CFArrayGetCount(all) > 0) {
        CFMutableDictionaryRef d = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(all, 0);
        CFDictionarySetValue(d, kCMSampleAttachmentKey_DependsOnOthers, o->is_keyframe ? kCFBooleanFalse : kCFBooleanTrue);
        if (!o->is_keyframe) CFDictionarySetValue(d, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    }
    return noErr;
}

// On work.
static OSStatus rn_encode(RNVTEncoder *e, CVPixelBufferRef pb, CMTime pts, CMTime duration, BOOL key, CMSampleBufferRef *out) {
    OSStatus st = rn_ensure_session(e);
    if (st) return st;
    static int wait = -1;
    if (wait < 0) wait = !getenv("RN_VT_ENCODE_NO_WAIT");           // for tests
    int late = 0;
    if (wait && CVPixelBufferGetIOSurface(pb)) {
        pthread_mutex_lock(&g_card);
        late = atomic_load(&g_dead) ? 0 : rn_vk_venc_wait_writers(e->enc);
        pthread_mutex_unlock(&g_card);
    }
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return kVTPixelTransferNotSupportedErr;
    rn_vk_venc_frame_out_t o = {.bitstream = e->annexb, .bitstream_cap = e->cap};
    int rc;
    pthread_mutex_lock(&g_card);
    if (late || atomic_load(&g_dead)) {
        rc = late ? late : -EIO;
    } else if (CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_32BGRA) {
        IOSurfaceRef io = CVPixelBufferGetIOSurface(pb);
        const rn_vk_venc_rgb_frame_in_t in = {
            .width = e->cfg.width, .height = e->cfg.height, .format = RN_VENC_RGB_BGRA8, .rgb_plane = CVPixelBufferGetBaseAddress(pb), .rgb_stride = CVPixelBufferGetBytesPerRow(pb),
            .rgb_alloc_size = io ? IOSurfaceGetAllocSize(io) : CVPixelBufferGetDataSize(pb), .pts = pts.value, .force_keyframe = key,
        };
        rc = rn_vk_venc_encode_frame_rgb(e->enc, &in, &o);
    } else {
        const rn_vk_venc_frame_in_t in = {
            .width = e->cfg.width, .height = e->cfg.height, .bit_depth = 8, .y_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 0), .y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
            .uv_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 1), .uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1), .pts = pts.value, .force_keyframe = key,
        };
        rc = rn_vk_venc_encode_frame(e->enc, &in, &o);
    }
    const BOOL bad = rc != 0 || o.bitstream_size == 0;
    if (bad && !atomic_exchange(&g_dead, 1))
        rn_log("RedNaviVTEncoder: a %ux%u picture failed (%d, %zu bytes); new sessions in %s get VideoToolbox's own encoder", e->cfg.width, e->cfg.height, rc, o.bitstream_size, getprogname());
    pthread_mutex_unlock(&g_card);
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return bad ? kVTVideoEncoderMalfunctionErr : rn_make_sample(e, &o, pts, duration, out);
}

static BOOL rn_truth(CFTypeRef v) {
    if (!v) return NO;
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) return CFBooleanGetValue(v);
    return CFGetTypeID(v) == CFNumberGetTypeID() && [(__bridge NSNumber *)v intValue] != 0;
}

// An error returned from here reaches the client through VideoToolbox, which calls its callback with it; only an accepted picture is emitted by us.
static OSStatus rn_encode_frame(VTVideoEncoderRef o, VTVideoEncoderFrame frame, CVPixelBufferRef pb, CMTime pts, CMTime duration, CFDictionaryRef options, VTEncodeInfoFlags *info) {
    RNVTEncoder *e = rn_of(o);
    if (atomic_load(&e->invalid) || !pb) return kVTInvalidSessionErr;
    const OSType pf = CVPixelBufferGetPixelFormatType(pb);
    if ((pf != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange && pf != kCVPixelFormatType_32BGRA) || CVPixelBufferGetWidth(pb) != e->cfg.width ||
        CVPixelBufferGetHeight(pb) != e->cfg.height) return kVTPixelTransferNotSupportedErr;
    const BOOL key = options && rn_truth(CFDictionaryGetValue(options, kVTEncodeFrameOptionKey_ForceKeyFrame));
    const BOOL inside = dispatch_get_specific(&kWorkKey) == (__bridge void *)e;
    if (!inside && dispatch_semaphore_wait(e->room, dispatch_time(DISPATCH_TIME_NOW, kRoomWait))) return kVTVideoEncoderMalfunctionErr;
    CVPixelBufferRetain(pb);
    dispatch_async(e->work, ^{
        CMSampleBufferRef sample = NULL;
        const OSStatus st = rn_encode(e, pb, pts, duration, key, &sample);
        CVPixelBufferRelease(pb);
        if (st) e->failed++; else e->encoded++;
        dispatch_async(e->out, ^{
            if (!e->closed) VTEncoderSessionEmitEncodedFrame(e->vt, frame, st, 0, sample);
            if (sample) CFRelease(sample);
        });
        if (!inside) dispatch_semaphore_signal(e->room);
    });
    if (info) *info |= kVTEncodeInfo_Asynchronous;
    return noErr;
}

static OSStatus rn_complete(VTVideoEncoderRef o, CMTime until) {
    (void)until;                                                    // without reordering everything accepted so far is on its way
    rn_drain(rn_of(o));
    return noErr;
}

// --------------------------------------------------------------------------------------------------------------------------------------------------- properties

#define KEY(k) ((__bridge NSString *)kVTCompressionPropertyKey_##k)

static NSDictionary *rn_supported(void) {
    static NSDictionary *all;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSDictionary *rw = @{(__bridge NSString *)kVTPropertyReadWriteStatusKey: (__bridge NSString *)kVTPropertyReadWriteStatus_ReadWrite};
        NSDictionary *ro = @{(__bridge NSString *)kVTPropertyReadWriteStatusKey: (__bridge NSString *)kVTPropertyReadWriteStatus_ReadOnly};
        NSMutableDictionary *d = [NSMutableDictionary dictionary];
        d[KEY(UsingHardwareAcceleratedVideoEncoder)] = ro;
        for (NSString *k in @[KEY(AverageBitRate), KEY(DataRateLimits), KEY(MaxKeyFrameInterval), KEY(MaxKeyFrameIntervalDuration), KEY(ExpectedFrameRate), KEY(RealTime),
                              KEY(AllowFrameReordering), KEY(AllowOpenGOP), KEY(AllowTemporalCompression), KEY(MaxFrameDelayCount), KEY(ProfileLevel), KEY(ColorPrimaries),
                              KEY(TransferFunction), KEY(YCbCrMatrix), KEY(PrioritizeEncodingSpeedOverQuality)]) d[k] = rw;
        if (@available(macOS 15.0, *)) d[KEY(MaximumRealTimeFrameRate)] = rw;
        all = d;
    });
    return all;
}
static OSStatus rn_copy_supported(VTVideoEncoderRef o, CFDictionaryRef *out) {
    (void)o;
    if (!out) return kVTParameterErr;
    *out = CFBridgingRetain(rn_supported());
    return noErr;
}

static OSStatus rn_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef a, void *out) {
    (void)a;
    RNVTEncoder *e = rn_of(o);
    NSString *k = (__bridge NSString *)key;
    if (!k || !out) return kVTParameterErr;
    __block id v = nil;
    rn_on_work(e, ^{
        if ([k isEqual:KEY(UsingHardwareAcceleratedVideoEncoder)]) v = @YES;
        else if ([k isEqual:KEY(AverageBitRate)]) v = @(e->cfg.target_bitrate_bps);
        else if ([k isEqual:KEY(MaxKeyFrameInterval)]) v = @(e->cfg.gop_length);
        else if ([k isEqual:KEY(ExpectedFrameRate)]) v = @((double)e->cfg.fps_num / e->cfg.fps_den);
        else if ([k isEqual:KEY(RealTime)]) v = @(e->cfg.low_latency);
        else if ([k isEqual:KEY(AllowFrameReordering)]) v = @NO;
        else v = e->kept[k];
    });
    if (!v) return rn_supported()[k] ? -12783 : kVTPropertyNotSupportedErr;           // kCMBaseObjectError_ValueNotAvailable
    *(CFTypeRef *)out = CFBridgingRetain(v);
    return noErr;
}

// On work: hand a change of the rate, the frame rate or the key frame distance to a session that runs already.
static void rn_update(RNVTEncoder *e) {
    if (!e->enc) return;
    pthread_mutex_lock(&g_card);
    rn_vk_venc_update_rate_control(e->enc, e->cfg.target_bitrate_bps, e->cfg.max_bitrate_bps, e->cfg.fps_num, e->cfg.fps_den, e->cfg.gop_length);
    pthread_mutex_unlock(&g_card);
}

static const uint32_t kNoKeyFrames = 36000;                         // "0" and very long distances: ten minutes at 60 pictures a second

static OSStatus rn_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value) {
    RNVTEncoder *e = rn_of(o);
    NSString *k = (__bridge NSString *)key;
    id v = (__bridge id)value;
    if (!k) return kVTParameterErr;
    if (atomic_load(&e->invalid)) return kVTInvalidSessionErr;
    NSNumber *n = [v isKindOfClass:[NSNumber class]] ? v : nil;
    __block OSStatus st = noErr;
    rn_on_work(e, ^{
        rn_vk_venc_config_t *c = &e->cfg;
        if ([k isEqual:KEY(AverageBitRate)]) {
            if (n.longLongValue <= 0) return;
            c->target_bitrate_bps = n.unsignedLongLongValue;
            if (!e->rateLimited || c->max_bitrate_bps < c->target_bitrate_bps) c->max_bitrate_bps = c->target_bitrate_bps * 3 / 2;
            rn_update(e);
        } else if ([k isEqual:KEY(DataRateLimits)]) {               // bytes, seconds, and maybe more pairs: the first one counts
            NSArray *l = [v isKindOfClass:[NSArray class]] ? v : nil;
            if (l.count < 2 || ![l[0] isKindOfClass:[NSNumber class]] || ![l[1] isKindOfClass:[NSNumber class]]) return;
            const double bytes = [l[0] doubleValue], secs = [l[1] doubleValue];
            if (bytes <= 0 || secs <= 0) return;
            const uint64_t bps = (uint64_t)(bytes * 8 / secs);
            e->rateLimited = YES;
            c->max_bitrate_bps = MAX(bps, c->target_bitrate_bps);
            e->kept[k] = l;
            rn_update(e);
        } else if ([k isEqual:KEY(MaxKeyFrameInterval)]) {
            if (!n || n.longLongValue < 0) return;
            c->gop_length = n.longLongValue == 0 ? kNoKeyFrames : (uint32_t)MIN(n.longLongValue, kNoKeyFrames);
            rn_update(e);
        } else if ([k isEqual:KEY(MaxKeyFrameIntervalDuration)]) {
            if (n.doubleValue <= 0) return;                         // 0 means no limit
            c->gop_length = (uint32_t)MAX(1.0, MIN((double)kNoKeyFrames, n.doubleValue * c->fps_num / c->fps_den + 0.5));
            e->kept[k] = n;
            rn_update(e);
        } else if ([k isEqual:KEY(RealTime)]) {
            c->low_latency = n.boolValue;
        } else if ([k isEqual:KEY(AllowFrameReordering)]) {
            // accepted, and never used: the encoder makes no B frames here
        } else if ([k isEqual:KEY(ProfileLevel)] && [v isKindOfClass:[NSString class]] &&
                   ([v containsString:@"422"] || [v containsString:@"444"] || [v containsString:@"Main10"] || [v containsString:@"10Bit"])) {
            st = kVTPropertyNotSupportedErr;                        // 8 bits, 4:2:0
        } else {
            BOOL rate = [k isEqual:KEY(ExpectedFrameRate)];
            if (@available(macOS 15.0, *)) rate = rate || [k isEqual:KEY(MaximumRealTimeFrameRate)];
            if (rate) {
                if (n.doubleValue < 1) return;
                c->fps_num = (uint32_t)MIN(1000.0, n.doubleValue + 0.5);
                c->fps_den = 1;
                rn_update(e);
            } else if (rn_supported()[k]) {
                e->kept[k] = v;                                     // nil takes it out
            } else {
                st = kVTPropertyNotSupportedErr;
            }
        }
    });
    return st;
}

static OSStatus rn_set_properties(VTVideoEncoderRef o, CFDictionaryRef p) {
    OSStatus first = noErr;
    NSDictionary *d = (__bridge NSDictionary *)p;
    for (NSString *k in d) {
        const OSStatus st = rn_set_property((CMBaseObjectRef)o, (__bridge CFStringRef)k, (__bridge CFTypeRef)d[k]);
        if (st && !first) first = st;
    }
    return first;
}
static OSStatus rn_copy_serializable(VTVideoEncoderRef o, CFAllocatorRef a, CFDictionaryRef *out) { (void)o; (void)a; if (out) *out = NULL; return -12782; }

// --------------------------------------------------------------------------------------------------------------------------------------------- the registration

static const rn_padded_base_class kBaseClass = {{0}, {1, sizeof(rn_encoder_storage), NULL, rn_invalidate, rn_finalize, rn_describe, rn_copy_property, rn_set_property, NULL, NULL}};
static const rn_padded_encoder_class kEncoderClass = {{0}, {2, rn_start_session, rn_encode_frame, rn_complete, rn_copy_supported, rn_set_properties, rn_copy_serializable, rn_prepare, {NULL}}};
static const rn_vt_encoder_vtable kVTable = {NULL, &kBaseClass.c, &kEncoderClass.c};

static OSStatus RedNaviVTEncoder_CreateInstance(FourCharCode codec, CFAllocatorRef allocator, VTVideoEncoderRef *out) {
    if (!out) return kVTParameterErr;
    if (atomic_load(&g_dead)) return kVTCouldNotFindVideoEncoderErr;
    CMBaseObjectRef o = NULL;
    const OSStatus st = CMDerivedObjectCreate(allocator, &kVTable, VTVideoEncoderGetClassID(), &o);
    if (st) return st;
    RNVTEncoder *e = [[RNVTEncoder alloc] init];
    e->codec = codec;
    ((rn_encoder_storage *)CMBaseObjectGetDerivedStorage(o))->obj = (void *)CFBridgingRetain(e);
    *out = (VTVideoEncoderRef)o;
    return noErr;
}

static OSStatus rn_register(FourCharCode codec, NSString *name) {
    NSDictionary *info = @{@"VTCodecType": name, @"VTIsHardwareAccelerated": @YES, @"VTPerformanceRating": @1000, @"VTQualityRating": @1000, @"VTRating": @1000};
    return VTRegisterVideoEncoderWithInfo(codec, (__bridge CFDictionaryRef)info, RedNaviVTEncoder_CreateInstance);
}

__attribute__((constructor)) static void rn_vt_encoder_register(void) {
    if (strcmp(getprogname(), "WindowServer") == 0) return;
    const char *env = getenv("RN_VT_ENCODE");
    if (env ? atoi(env) == 0 : access("/Users/Shared/rednavi-vtenc-on", F_OK) != 0) return;
    if (!rn_vcn_ready()) return;
    const OSStatus a = rn_register(kCMVideoCodecType_H264, @"avc1");
    const OSStatus h = rn_register(kCMVideoCodecType_HEVC, @"hvc1");
    rn_log("RedNaviVTEncoder: registered in %s (avc1 %d, hvc1 %d)", getprogname(), (int)a, (int)h);
    if (!a) rn_vt_lowlatency_install();
}
