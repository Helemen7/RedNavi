// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// RedNaviVTDecoder: a VideoToolbox decoder that decodes H.264, HEVC, AV1 and VP9 on the VCN.
//
// AVPlayer (the video wallpaper, QuickTime Player, Safari) decodes inside VideoToolbox, where the in-process GOT hooks of the bridge cannot reach (MediaToolbox sits in
// the shared cache and binds its calls directly). VideoToolbox ignores third-party decoder bundles in /Library/Video/Plug-Ins for the codecs it decodes itself, but a
// decoder registered with VTRegisterVideoDecoderWithInfo and {VTIsHardwareAccelerated: true} is selected for every session that wants hardware decode, which AVPlayer
// does. The Metal plug-in links this file and registers the decoder in every process it is loaded into (rn_vt_decoder_register); each session goes to darrenintr's
// bridge (rn_vt_bridge.m, rn_vt_direct_*), which decodes through FFmpeg's Vulkan Video on RADV. Built on its own (RedNaviVTDecoder.bundle) it serves the in-process
// test: RN_VT_REGISTER=<its binary> RN_REQUIRE_HW=1 rn_vt_decode_test movie.
//
// AV1 (av01) follows darrenintr's registration of the VCN decoders in RedNavi_navi33 (commit 8c14384). These Macs have no hardware AV1 decoder of their own, so
// with this registration VideoToolbox reports AV1 hardware decode and an AV1 track in AVFoundation (AVPlayer, AVAssetReader) decodes on the VCN. Only 4:2:0 streams of 8 or 10 bits are taken (seq_profile 0,
// which is what YouTube and the streaming services send); the bridge refuses the others and VideoToolbox reports no decoder for them.
//
// The decoder interface (CMBaseClass, VTVideoDecoderClass, VTDecoderSessionEmitDecodedFrame) is private. Its layout is the one WebKit declares for its own VP9 decoder
// (Source/ThirdParty/libwebrtc/Source/webrtc/webkit_sdk/WebKit/CMBaseObjectSPI.h and VTVideoDecoderSPI.h, BSD-2-Clause): written from those declarations, not copied.
// On x86_64 the class version is 32 bits and the structs are packed to 4 bytes, behind 4 bytes of padding, so that the function pointers are 8-byte aligned.

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdarg.h>

#include "rn_vk_video.h"
#include "rn_vt_bridge.h"

// --------------------------------------------------------------------------------------------------------------------------------- the private decoder interface

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef struct OpaqueCMBaseClass *CMBaseClassID;
typedef struct OpaqueVTVideoDecoder *VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;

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

typedef struct {
    uint32_t version;                                               // kVTVideoDecoder_ClassVersion_1
    OSStatus (*startSession)(VTVideoDecoderRef, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
    OSStatus (*decodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *);
    OSStatus (*copySupportedPropertyDictionary)(VTVideoDecoderRef, CFDictionaryRef *);
    OSStatus (*setProperties)(VTVideoDecoderRef, CFDictionaryRef);
    OSStatus (*copySerializableProperties)(VTVideoDecoderRef, CFAllocatorRef, CFDictionaryRef *);
    Boolean (*canAcceptFormatDescription)(VTVideoDecoderRef, CMVideoFormatDescriptionRef);
    OSStatus (*finishDelayedFrames)(VTVideoDecoderRef);
    OSStatus (*reserved[3])(VTVideoDecoderRef);
} rn_vt_decoder_class;

typedef struct { uint8_t pad[4]; rn_cm_base_class c; } rn_padded_base_class;
typedef struct { uint8_t pad[4]; rn_vt_decoder_class c; } rn_padded_decoder_class;
#pragma pack(pop)

typedef struct {
    const void *reserved;
    const rn_cm_base_class *baseClass;
    const rn_vt_decoder_class *decoderClass;
} rn_vt_decoder_vtable;

_Static_assert(__builtin_offsetof(rn_padded_base_class, c.derivedStorageSize) == 8, "CMBaseClass function pointers must be 8-byte aligned");
_Static_assert(__builtin_offsetof(rn_padded_decoder_class, c.startSession) == 8, "VTVideoDecoderClass function pointers must be 8-byte aligned");

extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *vtable, CMBaseClassID, CMBaseObjectRef *);
extern void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
extern CMBaseClassID VTVideoDecoderGetClassID(void);
extern OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession, VTVideoDecoderFrame, OSStatus, VTDecodeInfoFlags, CVImageBufferRef);
extern CFDictionaryRef VTDecoderSessionGetDestinationPixelBufferAttributes(VTVideoDecoderSession);

// ------------------------------------------------------------------------------------------------------------------ what the bridge needs from the Metal plug-in

void rn_log(const char *fmt, ...);
#ifndef RN_IN_MTL_PLUGIN                                            // inside the Metal plug-in these come from plugin.m and rn_vk.c
// The libraries (RADV, FFmpeg) are the ones the Metal plug-in carries.
static const char *const kVkDir = "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk";

void rn_log(const char *fmt, ...) {
    static os_log_t log;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ log = os_log_create("org.rednavi.video", "decoder"); });
    char text[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    os_log(log, "%{public}s", text);
}

const char *rn_vk_dir(void) { return getenv("RN_VK_DIR") ? getenv("RN_VK_DIR") : kVkDir; }
int rn_vk_video_client_allowed(void) { return !getenv("RN_VIDEO_DISABLE"); }
int rn_vk_get_video_device_info(const rn_vk *vk, rn_vk_video_device_info *out) { (void)vk; (void)out; return 0; }   // no shared device: the bridge opens its own

#endif

// The bridge asks for the shared Metal device first; there is none here, any non-NULL handle makes it open a decode device of its own (rn_vk_video_open).
static rn_vk *rn_no_shared_device(void) { return (rn_vk *)(uintptr_t)1; }

// ----------------------------------------------------------------------------------------------------------------------------------------------- the decoder

typedef struct {
    VTVideoDecoderSession vt;                                       // VideoToolbox's side of the session
    VTDecompressionSessionRef rn;                                   // the bridge's session
    FourCharCode codec;
    os_unfair_lock lock;
    CFMutableSetRef pending;                                        // frames handed to the bridge and not emitted yet: VideoToolbox waits for every one
    unsigned emitted, dropped;
    VTPixelTransferSessionRef xfer;                                 // set when the client wants a pixel format the bridge does not write (RGhA for the lock screen)
    CVPixelBufferPoolRef outPool;
} rn_decoder;

static rn_decoder *rn_decoder_of(VTVideoDecoderRef d) { return (rn_decoder *)CMBaseObjectGetDerivedStorage((CMBaseObjectRef)d); }

static void rn_emit(void *ref, void *frame, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts, CMTime duration) {
    (void)pts; (void)duration;
    rn_decoder *dec = ref;
    os_unfair_lock_lock(&dec->lock);
    const Boolean known = dec->pending && CFSetContainsValue(dec->pending, frame);
    if (known) { CFSetRemoveValue(dec->pending, frame); dec->emitted++; }
    os_unfair_lock_unlock(&dec->lock);
    if (!known) return;                                             // emitted already, as dropped
    CVPixelBufferRef conv = NULL;
    if (image && dec->xfer && dec->outPool && CVPixelBufferPoolCreatePixelBuffer(NULL, dec->outPool, &conv) == kCVReturnSuccess) {
        CVBufferPropagateAttachments(image, conv);
        if (VTPixelTransferSessionTransferImage(dec->xfer, image, conv) == noErr) image = conv;
        else status = kVTVideoDecoderBadDataErr, image = NULL;
    }
    if (image) {                                                    // the GPU writes do not bump the IOSurface seed: do it, so the compositor sees a new frame
        IOSurfaceRef io = CVPixelBufferGetIOSurface(image);
        if (io && IOSurfaceLock(io, 0, NULL) == kIOReturnSuccess) IOSurfaceUnlock(io, 0, NULL);
    }
    VTDecoderSessionEmitDecodedFrame(dec->vt, (VTVideoDecoderFrame)frame, status, flags, image);
    if (conv) CVPixelBufferRelease(conv);
}

// The bridge holds back frames it never outputs (the tail of the reorder queue); VideoToolbox waits for each, so they are emitted as dropped.
static void rn_emit_leftovers(rn_decoder *dec) {
    os_unfair_lock_lock(&dec->lock);
    CFIndex n = dec->pending ? CFSetGetCount(dec->pending) : 0;
    const void **left = n ? malloc(n * sizeof(void *)) : NULL;
    if (n) { CFSetGetValues(dec->pending, left); CFSetRemoveAllValues(dec->pending); dec->dropped += (unsigned)n; }
    os_unfair_lock_unlock(&dec->lock);
    for (CFIndex i = 0; i < n; i++) VTDecoderSessionEmitDecodedFrame(dec->vt, (VTVideoDecoderFrame)left[i], noErr, kVTDecodeInfo_FrameDropped, NULL);
    free(left);
}

static void rn_drop_converter(rn_decoder *dec) {
    if (dec->xfer) { VTPixelTransferSessionInvalidate(dec->xfer); CFRelease(dec->xfer); dec->xfer = NULL; }
    if (dec->outPool) { CVPixelBufferPoolRelease(dec->outPool); dec->outPool = NULL; }
}

static void rn_drop_session(rn_decoder *dec) {
    if (!dec->rn) return;
    rn_vt_direct_invalidate(dec->rn);
    rn_emit_leftovers(dec);
    rn_log("RedNaviVTDecoder: session closed, %u frames out, %u dropped", dec->emitted, dec->dropped);
    CFRelease(dec->rn);
    dec->rn = NULL;
}

static OSStatus rn_invalidate(CMBaseObjectRef o) { rn_drop_session(CMBaseObjectGetDerivedStorage(o)); return noErr; }
static void rn_finalize(CMBaseObjectRef o) {
    rn_decoder *dec = CMBaseObjectGetDerivedStorage(o);
    rn_drop_session(dec);
    rn_drop_converter(dec);
    if (dec->pending) CFRelease(dec->pending);
}
static CFStringRef rn_describe(CMBaseObjectRef o) { (void)o; return CFSTR("RedNavi VCN decoder"); }

static OSStatus rn_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef a, void *out) {
    (void)o; (void)a;
    if (out && CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
        *(CFBooleanRef *)out = kCFBooleanTrue;
        return noErr;
    }
    return -12783;                                                  // kCMBaseObjectError_ValueNotAvailable
}

static OSStatus rn_start_session(VTVideoDecoderRef d, VTVideoDecoderSession vt, CMVideoFormatDescriptionRef fmt) {
    rn_decoder *dec = rn_decoder_of(d);
    dec->vt = vt;
    rn_drop_session(dec);
    rn_drop_converter(dec);
    VTDecompressionOutputCallbackRecord cb = {(VTDecompressionOutputCallback)rn_emit, dec};
    CFDictionaryRef attrs = VTDecoderSessionGetDestinationPixelBufferAttributes(vt);
    OSStatus st = rn_vt_direct_create(fmt, attrs, &cb, &dec->rn);
    if (st && attrs && CFDictionaryContainsKey(attrs, kCVPixelBufferPixelFormatTypeKey)) {
        // A pixel format the bridge does not write: decode to its own format and convert each frame (VTPixelTransferSession) to what the client asked for.
        NSMutableDictionary *out = [(__bridge NSDictionary *)attrs mutableCopy];
        if (!out[(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey]) out[(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey] = @{};
        if (!out[(__bridge NSString *)kCVPixelBufferWidthKey]) out[(__bridge NSString *)kCVPixelBufferWidthKey] = @(CMVideoFormatDescriptionGetDimensions(fmt).width);
        if (!out[(__bridge NSString *)kCVPixelBufferHeightKey]) out[(__bridge NSString *)kCVPixelBufferHeightKey] = @(CMVideoFormatDescriptionGetDimensions(fmt).height);
        if (CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)out, &dec->outPool) == kCVReturnSuccess && VTPixelTransferSessionCreate(NULL, &dec->xfer) == noErr)
            st = rn_vt_direct_create(fmt, NULL, &cb, &dec->rn);
        if (st) rn_drop_converter(dec);
    }
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
    FourCharCode c = CMFormatDescriptionGetMediaSubType(fmt);
    CFDictionaryRef want = VTDecoderSessionGetDestinationPixelBufferAttributes(vt);
    rn_log("RedNaviVTDecoder: session %c%c%c%c %dx%d in %s: %d, client wants %s", (char)(c >> 24), (char)(c >> 16), (char)(c >> 8), (char)c, dim.width, dim.height, getprogname(), (int)st,
           want ? [[[(__bridge NSDictionary *)want description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] UTF8String] : "nothing");
    return st;
}

static OSStatus rn_decode_frame(VTVideoDecoderRef d, VTVideoDecoderFrame frame, CMSampleBufferRef sample, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
    rn_decoder *dec = rn_decoder_of(d);
    if (!dec->rn) return kVTInvalidSessionErr;
    os_unfair_lock_lock(&dec->lock);
    CFSetAddValue(dec->pending, frame);
    os_unfair_lock_unlock(&dec->lock);
    OSStatus st = rn_vt_direct_decode(dec->rn, sample, flags, frame, info);
    if (st) {                                                       // VideoToolbox emits nothing for a frame whose decode call failed
        os_unfair_lock_lock(&dec->lock);
        CFSetRemoveValue(dec->pending, frame);
        os_unfair_lock_unlock(&dec->lock);
    }
    return st;
}

// VideoToolbox calls finishDelayedFrames only for a decoder class of version 2 or later (darrenintr found this in VTDecompressionSessionFinishDelayedFrames),
// and then from every WaitForAsynchronousFrames, not only at the end of a stream. Nothing is held back for later here: H.264 and HEVC pictures are output
// when their packet is decoded, AV1 and VP9 ones as FFmpeg returns them, and decoding is synchronous (one FFmpeg thread). So this waits for the decodes
// queued so far and emits the frames still pending as dropped (packets without a picture of their own); it does not flush FFmpeg, which would drop its
// references and break the next frames that are not sync samples.
static OSStatus rn_finish_delayed(VTVideoDecoderRef d) {
    rn_decoder *dec = rn_decoder_of(d);
    if (!dec->rn) return noErr;
    OSStatus st = rn_vt_direct_wait(dec->rn);
    rn_emit_leftovers(dec);
    return st;
}

static OSStatus rn_copy_supported(VTVideoDecoderRef d, CFDictionaryRef *out) { (void)d; if (out) *out = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks); return noErr; }
static OSStatus rn_set_properties(VTVideoDecoderRef d, CFDictionaryRef p) { (void)d; (void)p; return noErr; }
static OSStatus rn_copy_serializable(VTVideoDecoderRef d, CFAllocatorRef a, CFDictionaryRef *out) { (void)d; (void)a; if (out) *out = NULL; return -12782; }
static Boolean rn_can_accept(VTVideoDecoderRef d, CMVideoFormatDescriptionRef f) { (void)d; (void)f; return true; }

static const rn_padded_base_class kBaseClass = {{0}, {1, sizeof(rn_decoder), NULL, rn_invalidate, rn_finalize, rn_describe, rn_copy_property, NULL, NULL, NULL}};
// Version 2 makes VideoToolbox call rn_finish_delayed. The file /Users/Shared/rednavi-vtdec-v1 keeps version 1 (finishDelayedFrames never called), as before.
static const rn_padded_decoder_class kDecoderClass = {{0}, {2, rn_start_session, rn_decode_frame, rn_copy_supported, rn_set_properties, rn_copy_serializable, rn_can_accept, rn_finish_delayed, {NULL, NULL, NULL}}};
static const rn_padded_decoder_class kDecoderClassV1 = {{0}, {1, rn_start_session, rn_decode_frame, rn_copy_supported, rn_set_properties, rn_copy_serializable, rn_can_accept, rn_finish_delayed, {NULL, NULL, NULL}}};
static const rn_vt_decoder_vtable kVTable = {NULL, &kBaseClass.c, &kDecoderClass.c};
static const rn_vt_decoder_vtable kVTableV1 = {NULL, &kBaseClass.c, &kDecoderClassV1.c};

// The factory named by CMFactoryFunction in Info.plist.
__attribute__((visibility("default"))) OSStatus RedNaviVTDecoder_CreateInstance(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *out) {
    if (!out) return kVTParameterErr;
    static dispatch_once_t once;
    static const rn_vt_decoder_vtable *vtable;
    dispatch_once(&once, ^{
        rn_vt_direct_enable(rn_no_shared_device, RN_VDEC_MASK_H264 | RN_VDEC_MASK_HEVC | RN_VDEC_MASK_AV1 | RN_VDEC_MASK_VP9);
        vtable = access("/Users/Shared/rednavi-vtdec-v1", F_OK) == 0 ? &kVTableV1 : &kVTable;
    });
    CMBaseObjectRef o = NULL;
    OSStatus st = CMDerivedObjectCreate(allocator, vtable, VTVideoDecoderGetClassID(), &o);
    if (st) return st;
    rn_decoder *dec = CMBaseObjectGetDerivedStorage(o);
    memset(dec, 0, sizeof(*dec));
    dec->codec = codec;
    dec->lock = OS_UNFAIR_LOCK_INIT;
    dec->pending = CFSetCreateMutable(kCFAllocatorDefault, 0, NULL);
    *out = (VTVideoDecoderRef)o;
    return noErr;
}

#ifdef RN_IN_MTL_PLUGIN
// VTRegisterVideoDecoder(codec, factory) is VTRegisterVideoDecoderWithInfo(codec, NULL, factory); the info is the CMMatchingInfo of a bundle's Info.plist.
extern OSStatus VTRegisterVideoDecoderWithInfo(FourCharCode codec, CFDictionaryRef info, OSStatus (*factory)(FourCharCode, CFAllocatorRef, VTVideoDecoderRef *));

static OSStatus rn_register(FourCharCode codec, CFStringRef name) {
    // VTRating orders the candidates, highest first: Apple's AVD decoders declare 400, its software H.264 200 and VCP HEVC none. Without a rating, sessions created
    // through VTDecoderXPCService (AVPlayer and the wallpaper's playback) went to VCP HEVC in software even with this decoder registered in the service.
    NSDictionary *info = @{@"VTCodecType": (__bridge NSString *)name, @"VTIsHardwareAccelerated": @YES, @"VTRating": @1000};
    return VTRegisterVideoDecoderWithInfo(codec, (__bridge CFDictionaryRef)info, RedNaviVTDecoder_CreateInstance);
}

// VideoToolbox does not load third-party decoder bundles for codecs it decodes itself, but it keeps a per-process table of registered decoders, and a decoder
// registered as hardware accelerated is picked for sessions that want one (VTIsHardwareDecodeSupported turns true). The Metal plug-in is loaded into every Metal
// client, VTDecoderXPCService included, so it registers the decoder at load. Opt-in while it is new: the file /Users/Shared/rednavi-vtdec. WindowServer never.
__attribute__((constructor)) static void rn_vt_decoder_register(void) {
    if (strcmp(getprogname(), "WindowServer") == 0) return;
    const int on = access("/Users/Shared/rednavi-vtdec", F_OK) == 0;
    if (!on) return;
    OSStatus h = rn_register('hvc1', CFSTR("hvc1"));
    OSStatus a = rn_register('avc1', CFSTR("avc1"));
    // AV1 and VP9 can be turned off on their own (the files /Users/Shared/rednavi-vtdec-av1-off and -vp9-off): they are new, and no hardware decoder of the
    // system is behind them on these Macs (VP9 has the system's software decoder).
    const int av1 = access("/Users/Shared/rednavi-vtdec-av1-off", F_OK) != 0;
    const int vp9 = access("/Users/Shared/rednavi-vtdec-vp9-off", F_OK) != 0;
    OSStatus v = av1 ? rn_register('av01', CFSTR("av01")) : noErr;
    OSStatus p = vp9 ? rn_register('vp09', CFSTR("vp09")) : noErr;
    rn_log("RedNaviVTDecoder: registered in %s (hvc1 %d, avc1 %d, av01 %s %d, vp09 %s %d)", getprogname(), (int)h, (int)a, av1 ? "on" : "off", (int)v,
           vp9 ? "on" : "off", (int)p);
}
#endif
