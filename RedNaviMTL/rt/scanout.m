// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// The display's side of CoreDisplay's scanout surfaces (IOSurfaceName "CoreDisplay Scanout"), whose pixels the cache of surface.m holds: CoreDisplay makes a new texture for each frame
// and draws only what changed. In WindowServer, the copy of a finished frame goes, instead of into the surface's pages, into a display surface leased from the kext (rn_uapi.h
// RN_PRESENT_LEASE, RN_PRESENT_LEASE_P1 for the second head), which the kext flips to once the command buffer has completed and the lease is committed. A surface is leased for the head
// whose mode has its size; with two heads of one size, for the head the kext has seen show it. A surface the kext has seen on no head gets two frames leased so that a new ring is shown
// at once, then goes to its pages only (an intermediate surface of the same name is never shown).
// Once a frame has been shown this way the accelerator's display transaction no longer copies surface pages, so where a lease fails for a surface of a head, the frame is copied into
// that head's first display surface (it may tear; the alternative is a picture that stops). A frame spread over several command buffers keeps one lease: a later one takes it over from an
// earlier one that has not completed (surface.m), copies into the same display surface, and flips to it.
#import "rt.h"
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#include "rn_uapi.h"
#include <dlfcn.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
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

// A display surface of a head's mode as a buffer of the runtime's, or nil: mapped once for each pointer the bridge gives.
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

// ---- which surfaces, and where their frames go
BOOL rn_scanout_is(MTLTextureDescriptor *x, IOSurfaceRef io) {
    const MTLPixelFormat pf = x.pixelFormat;
    if ((pf != MTLPixelFormatBGRA8Unorm && pf != MTLPixelFormatBGRA8Unorm_sRGB && pf != MTLPixelFormatBGR10A2Unorm) || IOSurfaceGetPlaneCount(io)) return NO;
    NSString *name = CFBridgingRelease(IOSurfaceCopyValue(io, CFSTR("IOSurfaceName")));
    return [name isKindOfClass:[NSString class]] && [name isEqualToString:@"CoreDisplay Scanout"];
}
BOOL rn_scanout_presents(void) { return rn_display_usable(); }

static _Atomic BOOL rn_direct;      // a frame was shown through a lease: the accelerator copies no surface pages from then on
BOOL rn_scanout_direct(void) { return rn_direct; }

static int rn_known_head_locked(uint32_t id, BOOL first, BOOL second) {
    rn_name_surface(id);
    const int known = rn_scan_present(RN_PRESENT_QUERY_HEAD, 0);
    if (known == 0 && first) return 0;
    if (known == 1 && second) return 1;
    return -1;
}

int rn_display_head(IOSurfaceRef io, size_t w, size_t h) {
    if (!rn_display_usable() || !io) return -1;
    uint32_t w0 = 0, h0 = 0, p0 = 0, surfaces = 0, w1 = 0, h1 = 0, p1 = 0;
    void *cpu = NULL;
    size_t length = 0;
    const BOOL first = !rn_scan_info(&w0, &h0, &p0, &surfaces) && surfaces >= 3 && w0 == w && h0 == h;
    const BOOL second = !rn_scan_map(3, &w1, &h1, &p1, &cpu, &length) && cpu && w1 == w && h1 == h;
    if (!first && !second) return -1;
    pthread_mutex_lock(&rn_present_mutex);
    const int head = rn_known_head_locked(IOSurfaceGetID(io), first, second);
    pthread_mutex_unlock(&rn_present_mutex);
    return head;
}

RedNaviMTLBuffer *rn_display_target(id<MTLDevice> d, IOSurfaceRef io, size_t w, size_t h, uint32_t *pitch, RNFrame *frame) {
    if (!rn_display_usable() || !io) return nil;
    uint32_t w0 = 0, h0 = 0, p0 = 0, surfaces = 0, w1 = 0, h1 = 0, p1 = 0;
    void *cpu = NULL;
    size_t length = 0;
    const BOOL first = !rn_scan_info(&w0, &h0, &p0, &surfaces) && surfaces >= 3 && w0 == w && h0 == h;
    const BOOL second = !rn_scan_map(3, &w1, &h1, &p1, &cpu, &length) && cpu && w1 == w && h1 == h;
    if (!first && !second) return nil;
    const uint32_t id = IOSurfaceGetID(io);
    pthread_mutex_lock(&rn_present_mutex);
    const int head = rn_known_head_locked(id, first, second);
    int slot = -1;
    if (head == 0 || head == 1) slot = rn_scan_present(head ? RN_PRESENT_LEASE_P1 : RN_PRESENT_LEASE, 0);
    pthread_mutex_unlock(&rn_present_mutex);
    if ((head != 0 && head != 1) || slot < 0 || slot > 2) return nil;
    RedNaviMTLBuffer *b = rn_slot_buffer(d, (uint32_t)head * 3 + (uint32_t)slot, w, h, pitch);
    if (b) *frame = (RNFrame){id, (uint32_t)slot, (uint32_t)head, 0, YES};
    return b;
}
RedNaviMTLBuffer *rn_display_again(id<MTLDevice> d, const RNFrame *f, size_t w, size_t h, uint32_t *pitch) { return rn_slot_buffer(d, f->head * 3 + f->slot, w, h, pitch); }

// While /Users/Shared/rednavi-log exists, the line tools/bench_minimize.sh reads, in the old plug-in's words. rn_present_mutex held.
static void rn_count_frame(void) {
    static uint64_t since, last, longest;
    static unsigned frames, late;
    static BOOL on;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), gap = now - last;
    if (now - since > 5000000000ull) {
        if (on) rn_surface_counts((now - since) / 1e9);
        if (on && frames) rn_log("frames: %u reached the scanout in %.1f s, longest gap %.1f ms, %u gaps over 12 ms", frames, (now - since) / 1e9, longest / 1e6, late);
        on = access("/Users/Shared/rednavi-log", F_OK) == 0;
        since = now; longest = 0; frames = late = 0;
    }
    if (last && gap < 100000000) {      // a longer one is a still picture
        if (gap > longest) longest = gap;
        late += gap > 12000000;
    }
    frames++; last = now;
}

void rn_display_commit(const RNFrame *f) {
    pthread_mutex_lock(&rn_present_mutex);
    BOOL done = !f->lease;
    if (f->lease) {
        rn_name_surface(f->id);
        done = rn_scan_present((f->head ? RN_PRESENT_COMMIT_P1 : RN_PRESENT_COMMIT) | f->slot, 0) == 0;
    }
    if (done && rn_scan_present(RN_PRESENT_FRAME_DONE, 0) >= 0) rn_direct = YES;
    rn_count_frame();
    pthread_mutex_unlock(&rn_present_mutex);
}

// ---- the picture, for diagnosis
BOOL rn_picture_due(void) {      // by one thread at a time (the commit lock)
    static uint64_t last;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now - last < 2000000000ull) return NO;
    last = now;
    return access("/Users/Shared/rednavi-scandump", F_OK) == 0;
}
void rn_picture_write(RedNaviMTLBuffer *pixels, size_t w, size_t h) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        static _Atomic unsigned n;
        NSString *path = [NSString stringWithFormat:@"/private/var/tmp/rednavi-scan-%u.png", n++ % 8];
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef cg = CGBitmapContextCreate(pixels.contents, w, h, 8, w * 4, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
        CGImageRef image = cg ? CGBitmapContextCreateImage(cg) : NULL;
        CGImageDestinationRef to = image ? CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path], CFSTR("public.png"), 1, NULL) : NULL;
        if (to) {
            CGImageDestinationAddImage(to, image, NULL);
            if (!CGImageDestinationFinalize(to) || chmod(path.fileSystemRepresentation, 0600)) rn_log("picture: %s not written", path.UTF8String);
            CFRelease(to);
        }
        CGImageRelease(image);
        CGContextRelease(cg);
        CGColorSpaceRelease(cs);
    });
}
