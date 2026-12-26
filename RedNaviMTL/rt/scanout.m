// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// CoreDisplay's scanout surfaces (IOSurfaceName "CoreDisplay Scanout"). Their pixels live in one private texture a surface, in device memory, which every MTLTexture over the surface
// is a view of: CoreDisplay makes a new texture for each frame and draws only what changed. At the commit of a command buffer that wrote one, the finished frame is copied by the GPU,
// in that command buffer:
//  - in WindowServer, for a surface the kext knows display head 0 shows: into a display surface leased from the kext (rn_uapi.h RN_PRESENT_LEASE), which the kext flips to once the
//    copy is done and committed;
//  - else into the surface's own pages, from which the accelerator's display transaction takes it to the screen. So every frame reaches the screen, a test process never owns a
//    display surface, and a second head is served by that road too.
// Only the head 0 lease is used, and no frame is held back for a second command buffer that draws into the same surface (compute.m's deferred copy).
#import "rt.h"
#import <IOSurface/IOSurface.h>
#include "rn_uapi.h"
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

// ---- the display, through the bridge inside our Vulkan driver
static int (*rn_scan_map)(uint32_t, uint32_t *, uint32_t *, uint32_t *, void **, size_t *);
static int (*rn_scan_info)(uint32_t *, uint32_t *, uint32_t *, uint32_t *);
static int (*rn_scan_present)(uint32_t, int);
static pthread_mutex_t rn_present_mutex = PTHREAD_MUTEX_INITIALIZER;     // a surface's id is two calls and must not be another thread's in between

static BOOL rn_display_usable(void) {
    static BOOL usable;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (strcmp(getprogname(), "WindowServer") != 0 || access("/Users/Shared/rednavi-nodirectscan", F_OK) == 0) return;
        void *driver = rn_driver_path() ? dlopen(rn_driver_path(), RTLD_NOLOAD | RTLD_NOW) : NULL;
        if (driver) {
            rn_scan_map = dlsym(driver, "rn_bridge_scanout");
            rn_scan_info = dlsym(driver, "rn_bridge_scanout_info");
            rn_scan_present = dlsym(driver, "rn_bridge_present");
        }
        usable = rn_scan_map && rn_scan_info && rn_scan_present;
        if (!usable) rn_log("scanout: the Vulkan driver has no display calls");
    });
    return usable;
}
static void rn_name_surface(uint32_t id) {      // rn_present_mutex held
    rn_scan_present(RN_PRESENT_ID_LO | (id & 0xFFFF), 0);
    rn_scan_present(RN_PRESENT_ID_HI | id >> 16, 0);
}

// A display surface of the mode as a buffer of the runtime's, or nil: mapped once for each pointer the bridge gives.
static RedNaviMTLBuffer *rn_slot_buffer(id<MTLDevice> d, uint32_t slot, size_t w, size_t h, uint32_t *pitch) {
    static NSMutableDictionary<NSValue *, RedNaviMTLBuffer *> *made;
    uint32_t sw = 0, sh = 0;
    void *cpu = NULL;
    size_t length = 0;
    if (rn_scan_map(slot, &sw, &sh, pitch, &cpu, &length) || !cpu || sw != w || sh != h || (size_t)*pitch * h > length) return nil;
    @synchronized ([RedNaviMTLBuffer class]) {
        if (!made) made = [NSMutableDictionary new];
        NSValue *key = [NSValue valueWithPointer:cpu];
        if (!made[key]) made[key] = [[RedNaviMTLBuffer alloc] initWithDevice:d noCopy:cpu length:length options:MTLResourceStorageModeShared deallocator:nil];
        return made[key];
    }
}

// ---- the surfaces
@implementation RedNaviScanout {
@public
    RedNaviMTLTexture *shadow;
    RedNaviMTLBuffer *pages;
    IOSurfaceRef surface;
}
- (void)dealloc { if (surface) CFRelease(surface); }
- (RedNaviMTLTexture *)texture { return shadow; }
@end

static BOOL rn_scanout_format(MTLPixelFormat f) { return f == MTLPixelFormatBGRA8Unorm || f == MTLPixelFormatBGRA8Unorm_sRGB; }      // what the display scans: XRGB8888

RedNaviScanout *rn_scanout(id<MTLDevice> d, MTLTextureDescriptor *x, IOSurfaceRef io) {
    if (!rn_scanout_format(x.pixelFormat) || x.textureType != MTLTextureType2D || x.width != IOSurfaceGetWidth(io) || x.height != IOSurfaceGetHeight(io) || IOSurfaceGetPlaneCount(io)) return nil;
    NSString *name = CFBridgingRelease(IOSurfaceCopyValue(io, CFSTR("IOSurfaceName")));
    if (![name isKindOfClass:[NSString class]] || ![name isEqualToString:@"CoreDisplay Scanout"]) return nil;
    static NSMutableDictionary<NSNumber *, RedNaviScanout *> *all;
    static NSMutableArray<NSNumber *> *order;      // least recently used first
    static RedNaviScanout *last;                  // the newest: what a new surface of the ring starts from
    static id<MTLCommandQueue> queue;
    @synchronized ([RedNaviScanout class]) {
        if (!all) { all = [NSMutableDictionary new]; order = [NSMutableArray new]; }
        NSNumber *key = @(IOSurfaceGetID(io));
        RedNaviScanout *s = all[key];
        if (s && s->surface == io) { [order removeObject:key]; [order addObject:key]; return s; }
        s = [RedNaviScanout new];
        MTLTextureDescriptor *own = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:x.width height:x.height mipmapped:NO];
        own.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
        own.storageMode = MTLStorageModePrivate;
        s->shadow = (RedNaviMTLTexture *)[d newTextureWithDescriptor:own];
        const size_t page = getpagesize(), length = (IOSurfaceGetAllocSize(io) + page - 1) & ~(page - 1);
        s->pages = rn_surface_pages(d, io, IOSurfaceGetBaseAddress(io), length);
        if (!s->shadow || !s->pages) return nil;
        s->surface = (IOSurfaceRef)CFRetain(io);
        // CoreDisplay draws only what changed: a new surface of the ring starts from the newest frame, else from what its pages hold.
        if (!queue) queue = [d newCommandQueue];
        id<MTLCommandBuffer> c = [queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
        if (last && last->shadow.width == x.width && last->shadow.height == x.height) [e copyFromTexture:last->shadow toTexture:s->shadow];
        else [e copyFromBuffer:s->pages sourceOffset:0 sourceBytesPerRow:IOSurfaceGetBytesPerRow(io) sourceBytesPerImage:0 sourceSize:MTLSizeMake(x.width, x.height, 1)
                     toTexture:s->shadow destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [e endEncoding];
        [c commit];
        if (order.count >= 16) { [all removeObjectForKey:order[0]]; [order removeObjectAtIndex:0]; }
        all[key] = s; [order removeObject:key]; [order addObject:key];
        last = s;
        return s;
    }
}

// ---- presentation
@implementation RedNaviStage {
@public
    uint32_t id_[2], slot[2], n;      // the display surfaces this command buffer's copies went into
    NSMutableArray<dispatch_block_t> *presents;
}
- (void)present:(dispatch_block_t)block { if (!presents) presents = [NSMutableArray new]; [presents addObject:block]; }
- (void)completed {
    [self commit];
    for (dispatch_block_t present in presents) present();      // the drawable's surface is finished
    presents = nil;
}
- (void)commit {
    if (!n) return;
    pthread_mutex_lock(&rn_present_mutex);
    for (uint32_t i = 0; i < n; i++) {
        rn_name_surface(id_[i]);
        if (rn_scan_present(RN_PRESENT_COMMIT | slot[i], 0) == 0) rn_scan_present(RN_PRESENT_FRAME_DONE, 0);
    }
    pthread_mutex_unlock(&rn_present_mutex);
    n = 0;
}
@end

BOOL rn_scanout_presents(void) { return rn_display_usable(); }

// A leased display surface for `s`, or nil: the kext has to have seen head 0 show the surface (an intermediate surface of the same name is never shown).
static RedNaviMTLBuffer *rn_lease(id<MTLDevice> d, RedNaviScanout *s, RedNaviStage *stage, uint32_t *pitch) {
    uint32_t w = 0, h = 0, p = 0, surfaces = 0;
    const uint32_t id = IOSurfaceGetID(s->surface);
    if (!stage || stage->n >= 2 || rn_scan_info(&w, &h, &p, &surfaces) || surfaces < 3 || w != s->shadow.width || h != s->shadow.height) return nil;
    pthread_mutex_lock(&rn_present_mutex);
    rn_name_surface(id);
    const int slot = rn_scan_present(RN_PRESENT_QUERY_HEAD, 0) == 0 ? rn_scan_present(RN_PRESENT_LEASE, 0) : -1;
    pthread_mutex_unlock(&rn_present_mutex);
    if (slot < 0 || slot > 2) return nil;
    RedNaviMTLBuffer *b = rn_slot_buffer(d, (uint32_t)slot, w, h, pitch);
    if (b) { stage->id_[stage->n] = id; stage->slot[stage->n] = (uint32_t)slot; stage->n++; }
    return b;
}

void rn_scanout_encode(id<MTLCommandBuffer> c, NSSet<RedNaviScanout *> *written, RedNaviStage *stage) {
    for (RedNaviScanout *s in written) {
        uint32_t pitch = 0;
        RedNaviMTLBuffer *to = rn_display_usable() ? rn_lease(c.device, s, stage, &pitch) : nil;
        if (!to) { to = s->pages; pitch = (uint32_t)IOSurfaceGetBytesPerRow(s->surface); }
        id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
        [e copyFromTexture:s->shadow sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(s->shadow.width, s->shadow.height, 1) toBuffer:to
            destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:(NSUInteger)pitch * s->shadow.height];
        [e endEncoding];
    }
}
