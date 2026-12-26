// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// What two processes share: events and textures. Both are done as the old plug-in does them (compute.m, rn_mtl3_shared_texture.inc).
//
// An event is the runtime's, in this process. Once its handle has been asked for, its value is also kept in a POSIX shared memory object: a signal of this process is put there when its
// command buffer has completed (after the seeds of the surfaces it wrote have moved), and a wait of another process is fed from there into its own runtime event by a thread that looks
// every 200 µs, for 10 s at most (60 s for a listener).
//
// A shared texture is a texture over an IOSurface made for it; its handle carries the surface through XPC. The processes share the surface and nothing else, as with every IOSurface texture.
#import "rt.h"
#import <IOSurface/IOSurfaceObjC.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <unistd.h>

// ---------------------------------------------------------------------------------------------------------------------------------------------------------- events
@interface RedNaviSharedEventHandle : MTLSharedEventHandle <NSSecureCoding> {
@public
    NSString *shmName;
    NSString *label_;
    RedNaviMTLSharedEvent *local;      // in this process the handle opens the event itself
}
@end
@implementation RedNaviSharedEventHandle
+ (BOOL)supportsSecureCoding { return YES; }
- (NSString *)label { return label_; }
- (void)encodeWithCoder:(NSCoder *)c { [c encodeObject:shmName forKey:@"shm"]; [c encodeObject:label_ forKey:@"label"]; }
- (instancetype)initWithCoder:(NSCoder *)c {
    if ((self = [super init])) { shmName = [c decodeObjectOfClass:[NSString class] forKey:@"shm"]; label_ = [c decodeObjectOfClass:[NSString class] forKey:@"label"]; }
    return self;
}
@end

static void rn_raise(_Atomic uint64_t *at, uint64_t v) {
    uint64_t old = atomic_load(at);
    while (old < v && !atomic_compare_exchange_weak(at, &old, v)) {}
}

@implementation RedNaviMTLSharedEvent {
    id<MTLDevice> dev;
    NSString *shmName;
    _Atomic(_Atomic uint64_t *) shared;      // the value in shared memory, once there is one
    BOOL owner;
}
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d {
    if (!(self = [super init])) return nil;
    dev = d;
    e = rn_rt_event_new(rn_rt());
    if (!e) rn_log("shared event: %s", rn_rt_error());
    return e ? self : nil;
}
- (void)dealloc {
    rn_rt_event_free(e);
    if (shared) munmap((void *)atomic_load(&shared), 4096);
    if (owner) shm_unlink(shmName.UTF8String);
}
- (BOOL)map:(NSString *)name create:(BOOL)create {
    const int fd = shm_open(name.UTF8String, create ? (O_CREAT | O_EXCL | O_RDWR) : O_RDWR, 0600);
    if (fd < 0 || (create && ftruncate(fd, 4096) != 0)) { if (fd >= 0) { close(fd); shm_unlink(name.UTF8String); } rn_log("shared event %s: no shared memory (%d)", name.UTF8String, errno); return NO; }
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { if (create) shm_unlink(name.UTF8String); return NO; }
    shmName = name; owner = create; atomic_store(&shared, p);
    return YES;
}
- (id<MTLDevice>)device { return dev; }
- (uint64_t)signaledValue {
    _Atomic uint64_t *s = atomic_load(&shared);
    const uint64_t here = rn_rt_event_value(e), there = s ? atomic_load(s) : 0;
    return MAX(here, there);
}
- (void)setSignaledValue:(uint64_t)v {
    rn_rt_event_set(e, v);
    _Atomic uint64_t *s = atomic_load(&shared);
    if (s) atomic_store(s, v);
}
- (void)mirror:(uint64_t)v { _Atomic uint64_t *s = atomic_load(&shared); if (s) rn_raise(s, v); }
// Brings the runtime's event up to what another process has put in shared memory, until it has reached `value`.
- (void)pump:(uint64_t)value seconds:(unsigned)seconds {
    if (!atomic_load(&shared) || rn_rt_event_value(e) >= value) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        const uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + seconds * 1000000000ull;
        for (;;) {
            const uint64_t there = atomic_load(atomic_load(&self->shared));
            if (there > rn_rt_event_value(self->e)) rn_rt_event_set(self->e, there);
            if (rn_rt_event_value(self->e) >= value || clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline) break;
            usleep(200);
        }
    });
}
- (BOOL)waitUntilSignaledValue:(uint64_t)v timeoutMS:(uint64_t)ms {
    [self pump:v seconds:(unsigned)MIN(ms / 1000 + 1, 60)];
    return rn_rt_event_wait(e, v, ms) == 1;
}
static void rn_notified(void *context, uint64_t value) { ((void (^)(uint64_t))CFBridgingRelease(context))(value); }
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
    // The block has the event, and so keeps it: a listener stays registered however its owner drops the event.
    void (^told)(uint64_t) = ^(uint64_t v) { dispatch_async(listener.dispatchQueue, ^{ block(self, v); }); };
    void *context = (void *)CFBridgingRetain([told copy]);
    if (!rn_rt_event_notify(e, value, rn_notified, context)) { CFRelease(context); rn_refused("notifyListener"); }
    [self pump:value seconds:60];
}
- (MTLSharedEventHandle *)newSharedEventHandle {
    @synchronized (self) {
        static _Atomic unsigned counter;
        if (!atomic_load(&shared) && [self map:[NSString stringWithFormat:@"/rnev.%d.%u", getpid(), atomic_fetch_add(&counter, 1)] create:YES])
            atomic_store(atomic_load(&shared), rn_rt_event_value(e));
    }
    RedNaviSharedEventHandle *h = [RedNaviSharedEventHandle new];
    h->shmName = shmName; h->label_ = self.label; h->local = self;      // no shared memory (a sandbox without it): the handle serves this process only
    return h;
}
+ (RedNaviMTLSharedEvent *)eventWithDevice:(id<MTLDevice>)d handle:(id)handle {
    if (![handle isKindOfClass:[RedNaviSharedEventHandle class]]) return nil;
    RedNaviSharedEventHandle *h = handle;
    if (h->local) return h->local;
    RedNaviMTLSharedEvent *made = [[RedNaviMTLSharedEvent alloc] initWithDevice:d];
    return h->shmName && [made map:h->shmName create:NO] ? made : nil;
}
@end

// -------------------------------------------------------------------------------------------------------------------------------------------------------- textures
static uint32_t rn_shared_fourcc(MTLPixelFormat pf, size_t *bytes) {
    switch (pf) {
    case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: *bytes = 4; return 'BGRA';
    case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: *bytes = 4; return 'RGBA';
    case MTLPixelFormatRGBA16Float: *bytes = 8; return 'RGhA';
    case MTLPixelFormatRGB10A2Unorm: *bytes = 4; return 'R10k';
    case MTLPixelFormatBGR10A2Unorm: *bytes = 4; return 'l10r';
    case MTLPixelFormatR8Unorm: *bytes = 1; return 'L008';
    case MTLPixelFormatRG8Unorm: *bytes = 2; return '2C08';
    case MTLPixelFormatR16Unorm: *bytes = 2; return 'L016';
    case MTLPixelFormatRG16Unorm: *bytes = 4; return '2C16';
    case MTLPixelFormatR16Float: *bytes = 2; return 'L00h';
    case MTLPixelFormatRG16Float: *bytes = 4; return '2C0h';
    case MTLPixelFormatR32Float: *bytes = 4; return 'L00f';
    default: *bytes = 0; return 0;
    }
}

@interface RedNaviMTLSharedTextureHandle : MTLSharedTextureHandle <NSSecureCoding> {
@public
    id<MTLDevice> dev_;
    NSString *label_;
    IOSurfaceRef surf_;
    uint64_t registryID_;
    MTLPixelFormat pf_;
    NSUInteger w_, h_;
    MTLTextureUsage usage_;
}
@end
@implementation RedNaviMTLSharedTextureHandle
+ (BOOL)supportsSecureCoding { return YES; }
- (void)dealloc { if (surf_) CFRelease(surf_); }
- (id<MTLDevice>)device { return dev_; }
- (NSString *)label { return label_; }
- (void)encodeWithCoder:(NSCoder *)c {
    if (![c isKindOfClass:[NSXPCCoder class]] || !surf_) { [c failWithError:[NSError errorWithDomain:NSCocoaErrorDomain code:NSCoderInvalidValueError userInfo:nil]]; return; }
    [c encodeObject:(__bridge IOSurface *)surf_ forKey:@"rn_surface"];
    [c encodeInt64:(int64_t)registryID_ forKey:@"rn_registry"];
    [c encodeInteger:(NSInteger)pf_ forKey:@"rn_pf"];
    [c encodeInteger:(NSInteger)w_ forKey:@"rn_w"];
    [c encodeInteger:(NSInteger)h_ forKey:@"rn_h"];
    [c encodeInteger:(NSInteger)usage_ forKey:@"rn_usage"];
    if (label_) [c encodeObject:label_ forKey:@"rn_label"];
}
- (instancetype)initWithCoder:(NSCoder *)c {
    if (![c isKindOfClass:[NSXPCCoder class]] || !(self = [super init])) return nil;
    IOSurface *s = [c decodeObjectOfClass:[IOSurface class] forKey:@"rn_surface"];
    if (!s) return nil;
    surf_ = (IOSurfaceRef)CFBridgingRetain(s);
    registryID_ = (uint64_t)[c decodeInt64ForKey:@"rn_registry"];
    pf_ = (MTLPixelFormat)[c decodeIntegerForKey:@"rn_pf"];
    w_ = (NSUInteger)[c decodeIntegerForKey:@"rn_w"];
    h_ = (NSUInteger)[c decodeIntegerForKey:@"rn_h"];
    usage_ = (MTLTextureUsage)[c decodeIntegerForKey:@"rn_usage"];
    label_ = [c decodeObjectOfClass:[NSString class] forKey:@"rn_label"];
    return self;
}
@end

static id<MTLTexture> rn_over(id<MTLDevice> dev, MTLTextureDescriptor *d, IOSurfaceRef io) {
    RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:d surface:io plane:0];
    if (t) t->shareable = YES;
    return t;
}
static id<MTLTexture> rn_new_shared_texture(id<MTLDevice> dev, MTLTextureDescriptor *desc) {
    size_t bytes = 0;
    const uint32_t fourcc = desc ? rn_shared_fourcc(desc.pixelFormat, &bytes) : 0;
    if (!fourcc || desc.textureType != MTLTextureType2D || desc.sampleCount != 1 || desc.mipmapLevelCount != 1 || desc.arrayLength != 1 || !desc.width || !desc.height ||
        desc.storageMode == MTLStorageModeMemoryless) { rn_log("newSharedTexture: needs a single-sample 2D texture of one level, of a format a surface can have"); return nil; }
    const size_t bpr = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, desc.width * bytes);
    IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(desc.width), (id)kIOSurfaceHeight: @(desc.height), (id)kIOSurfaceBytesPerElement: @(bytes),
        (id)kIOSurfaceBytesPerRow: @(bpr), (id)kIOSurfaceAllocSize: @(bpr * desc.height), (id)kIOSurfacePixelFormat: @(fourcc)});
    if (!io) { rn_log("newSharedTexture: IOSurfaceCreate failed"); return nil; }
    id<MTLTexture> t = rn_over(dev, desc, io);
    CFRelease(io);
    return t;
}
static id<MTLTexture> rn_new_texture_from_handle(id<MTLDevice> dev, id handle) {
    if (![handle isKindOfClass:[RedNaviMTLSharedTextureHandle class]]) return nil;
    RedNaviMTLSharedTextureHandle *h = handle;
    size_t bytes = 0;
    if (!h->surf_ || (h->dev_ && h->dev_ != dev) || (!h->dev_ && h->registryID_ != dev.registryID)) return nil;
    if (!rn_shared_fourcc(h->pf_, &bytes) || bytes != IOSurfaceGetBytesPerElement(h->surf_) || h->w_ != IOSurfaceGetWidth(h->surf_) || h->h_ != IOSurfaceGetHeight(h->surf_) ||
        IOSurfaceGetPlaneCount(h->surf_)) return nil;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:h->pf_ width:h->w_ height:h->h_ mipmapped:NO];
    d.usage = h->usage_;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = rn_over(dev, d, h->surf_);
    t.label = h->label_;
    return t;
}
MTLSharedTextureHandle *rn_shared_texture_handle(RedNaviMTLTexture *t) {
    if (!t->shareable || !t.iosurface) return nil;
    RedNaviMTLSharedTextureHandle *h = [RedNaviMTLSharedTextureHandle new];
    h->dev_ = t.device; h->surf_ = (IOSurfaceRef)CFRetain(t.iosurface); h->registryID_ = t.device.registryID;
    h->pf_ = t.pixelFormat; h->w_ = t.width; h->h_ = t.height; h->usage_ = t.usage; h->label_ = [t.label copy];
    return h;
}

void rn_shared_install(Class k, Class sup) {
    rn_make(k, sup, "newSharedEventWithHandle:", "@24@0:8@16", ^uintptr_t(id self, id handle) { return GIVE([RedNaviMTLSharedEvent eventWithDevice:self handle:handle]); });
    rn_make(k, sup, "newSharedTextureWithDescriptor:", "@24@0:8@16", ^uintptr_t(id self, MTLTextureDescriptor *x) { return GIVE(rn_new_shared_texture(self, x)); });
    rn_make(k, sup, "newSharedTextureWithHandle:", "@24@0:8@16", ^uintptr_t(id self, id handle) { return GIVE(rn_new_texture_from_handle(self, handle)); });
}
