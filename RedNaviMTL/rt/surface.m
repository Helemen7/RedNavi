// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Textures over IOSurfaces. The runtime copies a texture that lies over host memory in at every use, so a surface's pixels are kept here in one private texture in device memory per
// surface and plane, and every MTLTexture over that surface and plane is a view of it: textures of one surface agree by construction. The surface's pages are a no-copy buffer, and the
// GPU copies between the two only when needed. CoreDisplay's scanout surfaces are served by the same cache, with a leased display surface as one more destination (scanout.m).
//
// Command buffers in flight. A surface has `agreed`, the IOSurface seed at which the private texture and the pages hold the same picture, as seen by the order of commits. Everything is
// decided at commit time, under one lock that serializes the commits of command buffers that use surfaces, because the runtime runs them in the order they were committed (one VkQueue):
//  - a used surface is loaded (pages to private, in a command buffer of its own committed just before, on the same queue) when it was never loaded, when its seed is not `agreed`, when a
//    load is still pending on another queue (that one may sit behind an event wait, and this one would overtake it), or when the command buffer was enqueued explicitly and the last load
//    was committed after that (its place in the order is before that load). The load sets `agreed` to the seed at commit;
//  - a second command buffer committed before the first has completed therefore finds `agreed` equal to the seed, loads nothing, and runs after the first on the private texture;
//  - a written surface is copied back to the pages at the end of the command buffer (and before an event it signals);
//  - at completion the seed is moved with an empty lock and unlock. `agreed` follows it only if the seed was still `agreed` before the move, that is, if nobody else wrote the surface
//    meanwhile; else the two differ and the next commit loads the pages again. A failed command buffer makes the surfaces it used never loaded (but not one whose pages are behind).
// A surface leased to the display is the one case where the pages fall behind (pagesStale): the private texture is then the only truth and is not loaded from the pages.
// Known limit: a texture with ShaderWrite usage bound to a shader counts as written even if that shader only reads it (the access in the pipeline's reflection is not looked at), so its
// old picture goes back to the pages and can overwrite what another process wrote there while the command buffer ran.
// The other process's and the program's own writes are seen by the seed, which only a lock moves: a write without a lock is not seen (compute.m has the same limit).
//
// A surface stays cached after its last MTLTexture has gone (QuartzCore makes one a frame): at most RN_PARKED of them and RN_PARKED_BYTES, the least recently used going first, and after
// RN_PARKED_SECONDS without use, so that a closed window's surface is let go. CoreDisplay's scanout surfaces have their own bound and do not expire.
#import "rt.h"
#import <IOSurface/IOSurface.h>
#include "rn_uapi.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

#define RN_PARKED 64
#define RN_PARKED_BYTES (384u << 20)
#define RN_PARKED_SECONDS 5
#define RN_SCANOUTS 16

static pthread_mutex_t rn_commit_mutex = PTHREAD_MUTEX_INITIALIZER;     // the order of commits; never taken by a completion
static pthread_mutex_t rn_state_mutex = PTHREAD_MUTEX_INITIALIZER;      // the fields below; held briefly

@interface RNSurface : NSObject {
@public
    IOSurfaceRef io;
    uint32_t sid;
    size_t plane, offset, row, w, h, texel;
    RedNaviMTLTexture *root;          // the private texture; nil: not cached, textures lie over the pages
    RedNaviMTLBuffer *pages;
    RedNaviMTLBuffer *staging;        // device memory between the pages and the texture, made at the first copy of a large surface
    rn_rt_texture *bgr10View;         // BGR10A2Unorm view of `root` for 10-bit scanout conversion, made lazily
    BOOL scanout, bgr10, valid, pagesStale;
    int head;                         // -1 until known on display head 0 or 1
    uint32_t agreed, loads;
    uint64_t loadedAt;                // rn_order at the last load
    rn_rt_queue *loadQueue;
    unsigned textures;                // the MTLTextures over it that are alive
    uint64_t used;                    // clock_gettime_nsec_np at the last texture made or command buffer committed
    RNRecord *last;                   // the last command buffer that used it, until it has completed
    RNRecord *holder;                 // the one that holds a display lease of it, until it has committed the lease
    id zcFrom;                        // RNVcnImport backing the last VCN->VRAM zero-copy load (under rn_state_mutex)
    uint32_t zcSeed;                  // IOSurface seed loaded from zcFrom
    uint8_t zcLag;                    // consecutive frames tolerated when host pages are marked stale
}
@end
@implementation RNSurface
- (void)dealloc {
    if (bgr10View) rn_rt_texture_free(bgr10View);
    if (io) CFRelease(io);
}
@end

static NSMutableDictionary<NSNumber *, RNSurface *> *rn_all;      // by surface ID and plane
static _Atomic uint64_t rn_order;                                  // counts loads: a command buffer enqueued explicitly takes the number as its place
static RNSurface *rn_newest[RN_HEADS];                             // per-head scanout surface written last: a new one of that head's ring starts from it

static uint64_t rn_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// ---- the cache
// The private texture's format by the bytes of an element of the surface; the textures over it are views in a format of the same class.
static MTLPixelFormat rn_root_format(size_t texel) {
    switch (texel) {
    case 1: return MTLPixelFormatR8Unorm;
    case 2: return MTLPixelFormatRG8Unorm;
    case 4: return MTLPixelFormatBGRA8Unorm;
    case 8: return MTLPixelFormatRGBA16Float;
    case 16: return MTLPixelFormatRGBA32Float;
    default: return MTLPixelFormatInvalid;
    }
}
// 0: a format this cache does not serve (packed 4:2:2 and compressed ones among them: they have no view of an uncompressed texture of the surface's elements).
static size_t rn_texel_bytes(MTLPixelFormat f) {
    const NSUInteger v = f;
    if (v == 1 || (v >= 10 && v <= 14)) return 1;                  // A8, R8
    if ((v >= 20 && v <= 25) || (v >= 30 && v <= 34)) return 2;    // R16, RG8
    if ((v >= 53 && v <= 55) || (v >= 60 && v <= 65) || (v >= 70 && v <= 74) || v == 80 || v == 81 || (v >= 90 && v <= 94) || v == 554 || v == 555) return 4;
    if ((v >= 103 && v <= 105) || (v >= 110 && v <= 115) || v == 552 || v == 553) return 8;
    if (v >= 123 && v <= 125) return 16;
    return 0;
}

// Takes entries over the bounds out of the table (rn_state_mutex held); the caller lets `gone` go after unlocking.
static void rn_trim(NSMutableArray *gone) {
    for (int scanouts = 0; scanouts < 2; scanouts++) {
        for (;;) {
            unsigned n = 0;
            size_t bytes = 0;
            NSNumber *oldest = nil;
            uint64_t when = UINT64_MAX;
            for (NSNumber *k in rn_all) {
                RNSurface *s = rn_all[k];
                if (s->scanout != scanouts || (!scanouts && s->textures)) continue;
                n++; bytes += s->h * s->row + (s->staging ? s->staging.length : 0);
                if (!s->textures && s->used < when) { when = s->used; oldest = k; }
            }
            const BOOL over = scanouts ? n > RN_SCANOUTS : n > RN_PARKED || bytes > RN_PARKED_BYTES || (oldest && rn_now() - when > RN_PARKED_SECONDS * 1000000000ull);
            if (!over || !oldest) break;
            RNSurface *evicted = rn_all[oldest];
            [gone addObject:evicted];
            for (int h = 0; h < RN_HEADS; h++) if (rn_newest[h] == evicted) rn_newest[h] = nil;
            [rn_all removeObjectForKey:oldest];
        }
    }
}
static void rn_expire(void);
static void rn_expire_later(void) {      // rn_state_mutex held
    static BOOL pending;
    if (pending) return;
    pending = YES;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, RN_PARKED_SECONDS * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        pthread_mutex_lock(&rn_state_mutex); pending = NO; pthread_mutex_unlock(&rn_state_mutex);
        rn_expire();
    });
}
static void rn_expire(void) {
    NSMutableArray *gone = [NSMutableArray new];
    pthread_mutex_lock(&rn_state_mutex);
    rn_trim(gone);
    for (RNSurface *s in rn_all.objectEnumerator) if (!s->scanout && !s->textures) { rn_expire_later(); break; }
    pthread_mutex_unlock(&rn_state_mutex);
}

void rn_surface_texture_gone(RNSurface *s) {
    if (!s->root) return;
    NSMutableArray *gone = [NSMutableArray new];
    pthread_mutex_lock(&rn_state_mutex);
    if (--s->textures == 0) {
        s->used = rn_now();
        rn_trim(gone);
        rn_expire_later();
    }
    pthread_mutex_unlock(&rn_state_mutex);
}
void rn_surface_texture_added(RNSurface *s) {
    if (!s->root) return;
    pthread_mutex_lock(&rn_state_mutex); s->textures++; pthread_mutex_unlock(&rn_state_mutex);
}

static void rn_plane(IOSurfaceRef io, size_t p, size_t *offset, size_t *row, size_t *w, size_t *h, size_t *texel) {
    const BOOL planar = IOSurfaceGetPlaneCount(io) != 0;
    *offset = planar ? (uint8_t *)IOSurfaceGetBaseAddressOfPlane(io, p) - (uint8_t *)IOSurfaceGetBaseAddress(io) : 0;
    *row = planar ? IOSurfaceGetBytesPerRowOfPlane(io, p) : IOSurfaceGetBytesPerRow(io);
    *w = planar ? IOSurfaceGetWidthOfPlane(io, p) : IOSurfaceGetWidth(io);
    *h = planar ? IOSurfaceGetHeightOfPlane(io, p) : IOSurfaceGetHeight(io);
    *texel = (planar ? IOSurfaceGetElementWidthOfPlane(io, p) : IOSurfaceGetElementWidth(io)) > 1 ? 0 : planar ? IOSurfaceGetBytesPerElementOfPlane(io, p) : IOSurfaceGetBytesPerElement(io);
}
static RedNaviMTLBuffer *rn_pages_of(id<MTLDevice> d, IOSurfaceRef io) {
    const size_t page = getpagesize(), length = (IOSurfaceGetAllocSize(io) + page - 1) & ~(page - 1);
    return rn_surface_pages(d, io, IOSurfaceGetBaseAddress(io), length);
}

// The view of `root` a texture described by `x` is, or null where the format has none.
static rn_rt_texture *rn_view_of(RedNaviMTLTexture *root, MTLTextureDescriptor *x) {
    const MTLTextureSwizzleChannels w = x.swizzle;
    const uint8_t channels[4] = {w.red, w.green, w.blue, w.alpha};
    const BOOL plain = w.red == MTLTextureSwizzleRed && w.green == MTLTextureSwizzleGreen && w.blue == MTLTextureSwizzleBlue && w.alpha == MTLTextureSwizzleAlpha;
    return rn_rt_texture_new_view(root->t, rn_u32(x.pixelFormat), MTLTextureType2D, 0, 1, 0, 1, plain ? NULL : channels);
}

RNSurface *rn_surface(id<MTLDevice> d, MTLTextureDescriptor *x, IOSurfaceRef io, NSUInteger p, rn_rt_texture **view) {
    *view = NULL;
    size_t offset, row, w, h, texel;
    rn_plane(io, p, &offset, &row, &w, &h, &texel);
    const BOOL served = x.textureType == MTLTextureType2D && x.sampleCount == 1 && x.mipmapLevelCount == 1 && x.arrayLength == 1 && x.width == w && x.height == h &&
                        texel && rn_texel_bytes(x.pixelFormat) == texel && !(x.usage & ~(MTLTextureUsage)(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
                        MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView));
    if (served) {
        NSNumber *key = @((uint64_t)IOSurfaceGetID(io) << 8 | p);
        NSMutableArray *gone = [NSMutableArray new];
        pthread_mutex_lock(&rn_state_mutex);
        if (!rn_all) rn_all = [NSMutableDictionary new];
        RNSurface *s = rn_all[key];
        const BOOL made = !s;
        if (s) {
            if (x.pixelFormat == MTLPixelFormatBGR10A2Unorm) s->bgr10 = YES;
            *view = rn_view_of(s->root, x);
        } else {
            MTLTextureDescriptor *own = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:rn_root_format(texel) width:w height:h mipmapped:NO];
            own.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
            own.storageMode = MTLStorageModePrivate;
            s = [RNSurface new];
            s->io = (IOSurfaceRef)CFRetain(io); s->sid = IOSurfaceGetID(io); s->plane = p;
            s->offset = offset; s->row = row; s->w = w; s->h = h; s->texel = texel;
            s->scanout = p == 0 && rn_scanout_is(x, io);
            s->bgr10 = x.pixelFormat == MTLPixelFormatBGR10A2Unorm || IOSurfaceGetPixelFormat(io) == 0x6c313072u; /* 'l10r' */
            s->head = -1;
            s->root = (RedNaviMTLTexture *)[d newTextureWithDescriptor:own];
            s->pages = rn_pages_of(d, io);
            if (s->root && s->pages) *view = rn_view_of(s->root, x);
        }
        if (*view) {
            s->textures++; s->used = rn_now();
            if (made) { rn_all[key] = s; rn_trim(gone); }
        }
        pthread_mutex_unlock(&rn_state_mutex);
        if (*view) return s;
        rn_log("IOSurface texture %zux%zu, format %lu: no view (%s), so it lies over the pages", w, h, (unsigned long)x.pixelFormat, rn_rt_error());
    }
    // Not cached: what writes it still has to move the seed.
    RNSurface *s = [RNSurface new];
    s->io = (IOSurfaceRef)CFRetain(io); s->sid = IOSurfaceGetID(io); s->plane = p;
    s->head = -1;
    return s;
}

// ---- copies. One encoder for a run of them: the runtime orders only those that touch the same memory, the others run side by side.
// Between the pages (host memory) and the texture a copy goes through a buffer in device memory: RADV copies between an image and host memory at half the speed of
// these two copies (2560x1440 write back on the RX 7800 XT: 2.06 ms straight, 1.15 ms through the buffer; tools/rt_surface_bench.m). One buffer a surface, so that the runtime
// orders only the copies that share one.
#define RN_STAGED_BYTES (1u << 20)
static BOOL rn_copy(rn_rt_blit_encoder *e, RNSurface *s, BOOL load, const RedNaviMTLBuffer *to, size_t offset, size_t row) {
    const rn_rt_texture_place place = {0, 0, {0, 0, 0}};
    const uint32_t size[3] = {(uint32_t)s->w, (uint32_t)s->h, 1};
    const size_t length = row * s->h;
    const rn_rt_buffer_layout layout = {offset, row, length};
    RedNaviMTLBuffer *through = nil;
    // A write back with padding between the rows goes straight: the padding belongs to the surface's other users, and the whole buffer would overwrite it.
    if (to == s->pages && length >= RN_STAGED_BYTES && (load || row == s->w * s->texel)) {
        @synchronized (s) {
            if (!s->staging) s->staging = [[RedNaviMTLBuffer alloc] initWithDevice:s->root.device length:length options:MTLResourceStorageModePrivate bytes:NULL];
            through = s->staging;
        }
    }
    const rn_rt_buffer_layout inside = {0, row, length};
    int ok;
    if (load) ok = through ? rn_rt_blit_copy_buffer(e, to->b, offset, through->b, 0, length) && rn_rt_blit_copy_buffer_to_texture(e, through->b, &inside, size, s->root->t, &place, 0)
                           : rn_rt_blit_copy_buffer_to_texture(e, to->b, &layout, size, s->root->t, &place, 0);
    else ok = through ? rn_rt_blit_copy_texture_to_buffer(e, s->root->t, &place, size, through->b, &inside, 0) && rn_rt_blit_copy_buffer(e, through->b, 0, to->b, offset, length)
                      : rn_rt_blit_copy_texture_to_buffer(e, s->root->t, &place, size, to->b, &layout, 0);
    if (!ok) rn_log("surface %u %s: %s", s->sid, load ? "load" : "write back", rn_rt_error());
    return ok;
}

// DCN 3.2.1 scans out fixed XRGB8888 (BGRA8Unorm). Convert 10-bit BGR10A2Unorm ('l10r') scanout surfaces
// to 8-bit BGRA8 words directly into the leased display buffer (`pitch` bytes per row).
static BOOL rn_copy_bgr10_to_bgra8(rn_rt_command_buffer *buffer, id<MTLDevice> d, RNSurface *s, RedNaviMTLBuffer *display, uint32_t pitch) {
    if (!buffer || !d || !s || !s->root || !display || (pitch & 3u) != 0) return NO;
    static RedNaviMTLComputePipelineState *pso;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct RNScanConv { uint w; uint h; uint stride; };\n"
             "kernel void rn_bgr10_to_bgra8(texture2d<float, access::read> src [[texture(0)]],\n"
             "                              device uint *dst [[buffer(0)]],\n"
             "                              constant RNScanConv &a [[buffer(1)]],\n"
             "                              uint2 gid [[thread_position_in_grid]]) {\n"
             "    if (gid.x >= a.w || gid.y >= a.h) return;\n"
             "    float4 c = saturate(src.read(gid));\n"
             "    uint b = uint(c.b * 255.0f + 0.5f);\n"
             "    uint g = uint(c.g * 255.0f + 0.5f);\n"
             "    uint r = uint(c.r * 255.0f + 0.5f);\n"
             "    dst[gid.y * a.stride + gid.x] = b | (g << 8) | (r << 16) | 0xFF000000u;\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [d newLibraryWithSource:msl options:nil error:&err];
        id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"rn_bgr10_to_bgra8"] : nil;
        if (fn) {
            MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
            cd.computeFunction = fn;
            pso = [RedNaviMTLComputePipelineState pipelineWithDevice:d descriptor:cd error:&err];
        }
        if (!pso) rn_log("BGR10A2 scanout kernel failed: %s", err ? err.localizedDescription.UTF8String : "-");
    });
    if (!pso) return NO;
    @synchronized (s) {
        if (!s->bgr10View) s->bgr10View = rn_rt_texture_new_view(s->root->t, (uint32_t)MTLPixelFormatBGR10A2Unorm, MTLTextureType2D, 0, 1, 0, 1, NULL);
    }
    if (!s->bgr10View) return NO;
    rn_rt_compute_encoder *ce = rn_rt_compute_begin(buffer, 0);
    if (!ce) return NO;
    const uint32_t args[3] = {(uint32_t)s->w, (uint32_t)s->h, pitch >> 2};
    const uint32_t groups[3] = {((uint32_t)s->w + 15u) / 16u, ((uint32_t)s->h + 15u) / 16u, 1u};
    const uint32_t threads[3] = {16u, 16u, 1u};
    const BOOL ok = rn_rt_compute_set_pipeline(ce, pso->p) &&
                    rn_rt_compute_set_texture(ce, s->bgr10View, 0) &&
                    rn_rt_compute_set_buffer(ce, display->b, 0, 0) &&
                    rn_rt_compute_set_bytes(ce, args, sizeof args, 1) &&
                    rn_rt_compute_dispatch_threadgroups(ce, groups, threads);
    rn_rt_compute_end(ce);
    return ok;
}
static void rn_record_completed(void *context);

// For the diagnosis of a slow desktop: how much the command buffers with surfaces cost the card, and what the copies above move.
static struct { _Atomic uint64_t buffers, card, loads, loaded, stores, stored, shown, handed, waits, waited, first, seed, order, other, kept, zc, zcMiss, zcLayout, zcLag, zcImports, zcImportNs; } rn_n;
void rn_surface_counts(double seconds) {
#define TAKE(f) ((double)atomic_exchange(&rn_n.f, 0))
    const double buffers = TAKE(buffers), card = TAKE(card);
    rn_log("surfaces: in %.1f s %.0f command buffers, %.2f ms of the card each; %.0f loads of %.0f MB (%.0f first, %.0f by the seed, %.0f enqueued before a load, %.0f pending on another queue), %.0f write backs of %.0f MB (%.0f kept on the card), %.0f copies to the display (%.0f leases handed on), %.0f waits of %.0f ms; vcn-zc: %.0f hits, %.0f miss, %.0f layout, %.0f lag, %.0f imports (%.2f ms)", seconds,
           buffers, buffers ? card / buffers / 1e6 : 0, TAKE(loads), TAKE(loaded) / 1e6, TAKE(first), TAKE(seed), TAKE(order), TAKE(other), TAKE(stores), TAKE(stored) / 1e6, TAKE(kept), TAKE(shown), TAKE(handed), TAKE(waits), TAKE(waited) / 1e6,
           TAKE(zc), TAKE(zcMiss), TAKE(zcLayout), TAKE(zcLag), TAKE(zcImports), TAKE(zcImportNs) / 1e6);
#undef TAKE
}
static BOOL rn_use_count_on(void) {
    static _Atomic uint64_t nextCheck;
    static _Atomic int cached = 1;
    const uint64_t now = rn_now();
    if (now >= atomic_load_explicit(&nextCheck, memory_order_relaxed)) {
        atomic_store_explicit(&cached, access("/Users/Shared/rednavi-nousecount", F_OK) != 0 ? 1 : 0, memory_order_relaxed);
        atomic_store_explicit(&nextCheck, now + 1000000000ull, memory_order_relaxed);
    }
    return atomic_load_explicit(&cached, memory_order_relaxed) != 0;
}
static void rn_bump(IOSurfaceRef io) {
    if (IOSurfaceLock(io, 0, NULL) == kIOReturnSuccess) IOSurfaceUnlock(io, 0, NULL);
}


// ---- VCN->VRAM zero-copy consumer (Phase A: VRAM->VRAM blit into s->root, no ABI bump)
#define RN_VCN_IMPORTS_CAP 32u
#define RN_VCN_IMPORTS_BYTES (896ull << 20)
#define RN_VCN_FAIL_LATCH 8u
#define RN_VCN_DMA_BUF_DEVICE_LOCAL 1u

@interface RNVcnImport : NSObject {
@public
    uint32_t sid;
    uint64_t tokenHi, tokenLo;
    uint64_t size;
    rn_rt_buffer *b;
    uint64_t used;
}
@end
@implementation RNVcnImport
- (void)dealloc { if (b) rn_rt_buffer_free(b); }
@end

static struct {
    int (*lookup)(uint32_t, struct rn_uc_share_lookup_result *);
    int (*token_fd)(uint64_t, uint64_t, uint64_t);
    rn_rt_buffer *(*import_dma)(rn_rt_device *, int, uint64_t, uint32_t);
    BOOL ready;
} rn_vcn;

static NSMutableArray<RNVcnImport *> *rn_vcn_imports;   // guarded by rn_commit_mutex
static _Atomic uint32_t rn_vcn_fail_streak;             // consecutive import/blit/GPU failures
static _Atomic BOOL rn_vcn_latched;                     // tripped at RN_VCN_FAIL_LATCH
static BOOL rn_vcn_was_on;
static void rn_vcn_sweep(uint64_t needBytes);

static void rn_vcn_resolve(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *dp = rn_driver_path();
        void *driver = dp ? dlopen(dp, RTLD_NOLOAD | RTLD_NOW) : NULL;
        if (driver) {
            rn_vcn.lookup = dlsym(driver, "rn_bridge_share_lookup");
            rn_vcn.token_fd = dlsym(driver, "rn_bridge_bo_token_fd");
        }
        Dl_info info;
        if (dladdr((const void *)rn_rt_abi, &info) && info.dli_fname) {
            void *rtlib = dlopen(info.dli_fname, RTLD_NOLOAD | RTLD_NOW);
            if (rtlib) rn_vcn.import_dma = dlsym(rtlib, "rn_rt_buffer_new_dma_buf");
        }
        rn_vcn.ready = rn_vcn.lookup && rn_vcn.token_fd && rn_vcn.import_dma;
        if (!rn_vcn.ready) rn_log("vcn-zc: disabled (missing bridge or runtime dma-buf symbols)");
    });
}

static void rn_vcn_flush(void) {        // rn_commit_mutex held
    [rn_vcn_imports removeAllObjects];
    NSMutableArray *gone = [NSMutableArray new];
    pthread_mutex_lock(&rn_state_mutex);
    for (RNSurface *s in rn_all.objectEnumerator) {
        if (s->zcFrom) {
            s->pagesStale = NO;
            [gone addObject:s->zcFrom];
            s->zcFrom = nil;
            s->zcSeed = 0;
        }
        s->zcLag = 0;
    }
    pthread_mutex_unlock(&rn_state_mutex);
    gone = nil;   // release RNVcnImport/rn_rt_buffer outside rn_state_mutex
}

static BOOL rn_vcn_on(void) {           // rn_commit_mutex held
    rn_vcn_resolve();
    static uint64_t nextCheck;
    static BOOL fileOn = YES;
    const uint64_t now = rn_now();
    if (now >= nextCheck) {
        const char *env = getenv("RN_NO_VCN_ZC");
        const BOOL envOff = env && env[0] != '\0' && strcmp(env, "0") != 0;
        fileOn = !envOff && access("/Users/Shared/rednavi-novcnzc", F_OK) != 0;
        if (rn_vcn_imports) rn_vcn_sweep(0);
        nextCheck = now + 1000000000ull;
    }
    if (atomic_load(&rn_vcn_fail_streak) >= RN_VCN_FAIL_LATCH && !atomic_exchange(&rn_vcn_latched, YES)) {
        rn_log("vcn-zc: latched off after %u consecutive failures (gpu)", atomic_load(&rn_vcn_fail_streak));
    }
    const BOOL on = rn_vcn.ready && fileOn && !atomic_load(&rn_vcn_latched);
    if (rn_vcn_was_on && !on) rn_vcn_flush();
    rn_vcn_was_on = on;
    return on;
}

static void rn_vcn_fail(const char *why) {   // rn_commit_mutex held
    const uint32_t n = atomic_fetch_add(&rn_vcn_fail_streak, 1) + 1;
    if (n >= RN_VCN_FAIL_LATCH && !atomic_exchange(&rn_vcn_latched, YES)) {
        rn_log("vcn-zc: latched off after %u consecutive failures (%s)", n, why);
        rn_vcn_flush();
    }
}

static uint64_t rn_vcn_total_bytes(void) {
    uint64_t total = 0;
    for (RNVcnImport *imp in rn_vcn_imports) total += imp->size;
    return total;
}

static void rn_vcn_sweep(uint64_t needBytes) {   // rn_commit_mutex held
    if (!rn_vcn_imports) return;
    const uint64_t now = rn_now();
    const uint64_t ttl = (uint64_t)RN_PARKED_SECONDS * 1000000000ull;
    for (NSInteger i = (NSInteger)rn_vcn_imports.count - 1; i >= 0; i--) {
        RNVcnImport *imp = rn_vcn_imports[(NSUInteger)i];
        if (now > imp->used && now - imp->used > ttl) [rn_vcn_imports removeObjectAtIndex:(NSUInteger)i];
    }
    while (rn_vcn_imports.count && (rn_vcn_imports.count >= RN_VCN_IMPORTS_CAP || rn_vcn_total_bytes() + needBytes > RN_VCN_IMPORTS_BYTES)) {
        NSUInteger oldestIdx = 0;
        uint64_t oldestAt = UINT64_MAX;
        for (NSUInteger i = 0; i < rn_vcn_imports.count; i++) {
            if (rn_vcn_imports[i]->used < oldestAt) { oldestAt = rn_vcn_imports[i]->used; oldestIdx = i; }
        }
        [rn_vcn_imports removeObjectAtIndex:oldestIdx];
    }
}

static size_t rn_vcn_texel(uint32_t pf) {
    switch (pf) {
    case 10: return 1;
    case 20: case 30: return 2;
    case 60: return 4;
    default: return 0;
    }
}

static RNVcnImport *rn_vcn_find(RNSurface *s, struct rn_uc_share_lookup_result *lk) {   // rn_commit_mutex held
    if (!rn_vcn_on() || s->scanout || s->plane >= 2 || IOSurfaceGetPlaneCount(s->io) != 2 ||
        (s->texel != 1 && s->texel != 2 && s->texel != 4)) return nil;
    memset(lk, 0, sizeof(*lk));
    if (rn_vcn.lookup(s->sid, lk) != 0) { rn_n.zcMiss++; return nil; }
    const size_t pl = s->plane;
    const uint64_t off = lk->layout.offset[pl];
    const uint64_t bpr = lk->layout.bpr[pl];
    const BOOL layoutOk =
        lk->layout.planes == 2 &&
        lk->layout.fourcc == IOSurfaceGetPixelFormat(s->io) &&
        rn_vcn_texel(lk->layout.mtl_pf[pl]) == s->texel &&
        lk->layout.width == IOSurfaceGetWidth(s->io) &&
        lk->layout.height == IOSurfaceGetHeight(s->io) &&
        bpr >= (uint64_t)s->w * s->texel &&
        (bpr % s->texel) == 0 &&
        (off % s->texel) == 0 &&
        off <= lk->size &&
        bpr * s->h <= lk->size - off;
    if (!layoutOk) { rn_n.zcLayout++; return nil; }
    if (!rn_vcn_imports) rn_vcn_imports = [NSMutableArray new];
    for (RNVcnImport *imp in rn_vcn_imports) {
        if (imp->sid == s->sid && imp->tokenHi == lk->token_hi && imp->tokenLo == lk->token_lo && imp->size == lk->size) {
            imp->used = rn_now();
            return imp;
        }
    }
    rn_vcn_sweep(lk->size);
    const uint64_t t0 = rn_now();
    const int fd = rn_vcn.token_fd(lk->token_hi, lk->token_lo, lk->size);
    if (fd < 0) { rn_vcn_fail("token_fd"); return nil; }
    rn_rt_buffer *buf = rn_vcn.import_dma(rn_rt(), fd, lk->size, RN_VCN_DMA_BUF_DEVICE_LOCAL);   // consumes fd on Ok & Err
    if (!buf) { rn_vcn_fail("buffer_new_dma_buf"); return nil; }
    RNVcnImport *imp = [RNVcnImport new];
    imp->sid = s->sid;
    imp->tokenHi = lk->token_hi;
    imp->tokenLo = lk->token_lo;
    imp->size = lk->size;
    imp->b = buf;
    imp->used = rn_now();
    [rn_vcn_imports addObject:imp];
    rn_n.zcImports++;
    rn_n.zcImportNs += imp->used - t0;
    return imp;
}

// ---- a command buffer's surfaces, and what follows its completion
@implementation RNRecord {
@public
    NSMutableSet<RNSurface *> *used, *written;      // written: not copied back yet
    NSMutableSet<RNSurface *> *stored;              // copied back into the pages: their seed moves at completion
    NSMutableArray<dispatch_block_t> *after, *presents, *handlers;
    RNFrame frames[4];
    unsigned nframes;
    rn_rt_command_buffer *preamble, *c;
    rn_rt_queue *queue;
    id keep;                                        // the command buffer, from its commit to its completion
    NSMutableArray<RNSurface *> *loads;             // loaded by the preamble
    NSArray<RNSurface *> *counted;                  // IOSurfaceIncrementUseCount held until finish or failed commit
    NSMutableArray<RNVcnImport *> *zcHeld;          // imported VRAM twin buffers referenced by preamble blits
    RedNaviMTLBuffer *picture;                      // a copy of a shown frame, for diagnosis
    size_t pictureW, pictureH;
    uint64_t place;                                 // rn_order at an explicit enqueue
    BOOL enqueued, committed, finished, failed;
}
- (instancetype)init {
    if (!(self = [super init])) return nil;
    used = [NSMutableSet new]; written = [NSMutableSet new]; stored = [NSMutableSet new];
    after = [NSMutableArray new]; presents = [NSMutableArray new]; handlers = [NSMutableArray new];
    return self;
}
- (void)dealloc {
    for (RNSurface *s in counted) IOSurfaceDecrementUseCount(s->io);
    if (preamble) rn_rt_command_buffer_free(preamble);
}
- (void)use:(RNSurface *)s write:(BOOL)w {
    @synchronized (self) { [used addObject:s]; if (w) [written addObject:s]; }
}
- (void)after:(dispatch_block_t)block { @synchronized (self) { [after addObject:[block copy]]; } }
- (void)present:(dispatch_block_t)block { @synchronized (self) { [presents addObject:[block copy]]; } }
- (void)handler:(dispatch_block_t)block { @synchronized (self) { [handlers addObject:[block copy]]; } }
// Before the command buffer's own enqueue: the loads have to run ahead of it.
- (void)enqueueOn:(rn_rt_queue *)q {
    if (preamble || enqueued) return;
    enqueued = YES; place = rn_order;
    preamble = rn_rt_command_buffer_new(q);
    if (preamble) rn_rt_command_buffer_enqueue(preamble);
}
// What was written so far goes to the pages at this place of the command buffer (before an event it signals).
- (void)storeIn:(rn_rt_command_buffer *)buffer {
    @synchronized (self) {
        rn_rt_blit_encoder *e = NULL;
        for (RNSurface *s in written) {
            if (s->root && ((!e && !(e = rn_rt_blit_begin(buffer))) || !rn_copy(e, s, NO, s->pages, s->offset, s->row))) continue;
            [stored addObject:s];
        }
        if (e) rn_rt_blit_end(e);
        [written removeAllObjects];
    }
}

// Takes over the lease an earlier command buffer still holds of the surface: a new lease would give the same display surface, and its picture would be shown unfinished. One handed on
// twice is waited for, so that a surface written without a pause is shown all the same. (rn_commit_mutex held)
- (BOOL)take:(RNFrame *)f of:(RNSurface *)s {
    pthread_mutex_lock(&rn_state_mutex); RNRecord *h = s->holder; pthread_mutex_unlock(&rn_state_mutex);
    if (!h || h == self) return NO;
    BOOL wait = NO;
    @synchronized (h) {
        for (unsigned i = 0; i < h->nframes && !h->finished; i++) {
            if (h->frames[i].id != s->sid || !h->frames[i].lease) continue;
            if (h->frames[i].handed >= 2) { wait = YES; break; }
            *f = h->frames[i];
            f->handed++;
            h->frames[i] = h->frames[--h->nframes];
            rn_n.handed++;
            return YES;
        }
    }
    if (wait) {
        const uint64_t from = rn_now();
        [h waitFor:100];
        rn_n.waits++; rn_n.waited += rn_now() - from;
    }
    return NO;
}

// Loads and write backs, decided in the order of commits (rn_commit_mutex held).
- (void)prepare:(rn_rt_command_buffer *)buffer device:(id<MTLDevice>)d {
    rn_rt_blit_encoder *e = NULL;
    for (RNSurface *s in used) {
        if (!s->root) continue;
        int knownHead = -1;
        if (s->scanout) {
            pthread_mutex_lock(&rn_state_mutex); knownHead = s->head; pthread_mutex_unlock(&rn_state_mutex);
            if (knownHead < 0) knownHead = rn_scanout_presents() ? rn_display_head(s->io, s->w, s->h) : 0;
        }
        struct rn_uc_share_lookup_result lk;
        RNVcnImport *zc = rn_vcn_find(s, &lk);
        pthread_mutex_lock(&rn_state_mutex);
        if (knownHead >= 0 && knownHead < RN_HEADS) s->head = knownHead;
        const uint32_t seed = IOSurfaceGetSeed(s->io);
        const BOOL hit = zc && lk.seed == seed;
        const BOOL order = (enqueued && s->loadedAt > place) || (s->loads && s->loadQueue != queue);
        const BOOL lag = zc && !hit && zc == s->zcFrom && s->valid && !order && (lk.flags & RN_SHARE_HOST_STALE) && s->zcLag < 8;
        const BOOL newer = s->zcFrom && seed != s->zcSeed && !hit && !lag;
        BOOL need;
        if (hit) need = !s->valid || s->zcFrom != zc || s->zcSeed != seed || order;
        else if (lag) { need = NO; s->zcLag++; rn_n.zcLag++; }
        else need = (!s->pagesStale || newer) && (order || !s->valid || seed != s->agreed || newer);
        if (need && !hit) { if (!s->valid) rn_n.first++; else if (seed != s->agreed || newer) rn_n.seed++; else if (enqueued && s->loadedAt > place) rn_n.order++; else rn_n.other++; }
        RNSurface *from = nil;      // CoreDisplay draws only what changed: a new surface of the ring starts from the newest frame
        if (need && !hit && !s->valid && s->scanout && s->head >= 0 && s->head < RN_HEADS) {
            RNSurface *cand = rn_newest[s->head];
            if (cand && cand != s && cand->valid && cand->w == s->w && cand->h == s->h && cand->bgr10 == s->bgr10) from = cand;
        }
        pthread_mutex_unlock(&rn_state_mutex);
        if (need) {
            if (!preamble) preamble = rn_rt_command_buffer_new(queue);
            if (preamble && !e) e = rn_rt_blit_begin(preamble);
            BOOL copied = NO;
            if (e) {
                if (hit) {
                    const size_t pl = s->plane;
                    const rn_rt_buffer_layout l = {lk.layout.offset[pl], lk.layout.bpr[pl], (uint64_t)lk.layout.bpr[pl] * s->h};
                    const uint32_t sz[3] = {(uint32_t)s->w, (uint32_t)s->h, 1};
                    const rn_rt_texture_place place0 = {0, 0, {0, 0, 0}};
                    copied = rn_rt_blit_copy_buffer_to_texture(e, zc->b, &l, sz, s->root->t, &place0, 0) != 0;
                    if (copied) {
                        if (!zcHeld) zcHeld = [NSMutableArray new];
                        [zcHeld addObject:zc];
                        zc->used = rn_now();
                        atomic_store(&rn_vcn_fail_streak, 0);
                    } else {
                        rn_vcn_fail("blit_copy_buffer_to_texture");
                    }
                } else {
                    copied = from ? rn_rt_blit_copy_texture_whole(e, from->root->t, s->root->t) : rn_copy(e, s, YES, s->pages, s->offset, s->row);
                }
            }
            if (copied) {
                id oldZc = nil;
                pthread_mutex_lock(&rn_state_mutex);
                s->valid = YES; s->agreed = seed; s->loads++; s->loadQueue = queue; s->loadedAt = ++rn_order; s->zcLag = 0;
                if (hit) { oldZc = s->zcFrom; s->zcFrom = zc; s->zcSeed = seed; s->pagesStale = (lk.flags & RN_SHARE_HOST_STALE) != 0; rn_n.zc++; }
                else { oldZc = s->zcFrom; s->zcFrom = nil; s->zcSeed = 0; s->pagesStale = from != nil; }
                pthread_mutex_unlock(&rn_state_mutex);
                oldZc = nil;
                if (!loads) loads = [NSMutableArray new];
                [loads addObject:s];
                rn_n.loads++; rn_n.loaded += s->h * s->row;
            }
        }
    }
    if (e) rn_rt_blit_end(e);
    e = NULL;
    for (RNSurface *s in written) {
        RedNaviMTLBuffer *to = s->pages;
        size_t offset = s->offset, row = s->row;
        BOOL shown = NO;
        if (s->scanout && nframes < sizeof(frames) / sizeof(frames[0])) {
            uint32_t pitch = 0;
            RNFrame f;
            RedNaviMTLBuffer *display = [self take:&f of:s] ? rn_display_again(d, &f, s->w, s->h, &pitch) : rn_display_target(d, s->io, s->w, s->h, &pitch, &f);
            if (display) {
                to = display; offset = 0; row = pitch; shown = YES;
                frames[nframes++] = f;
                pthread_mutex_lock(&rn_state_mutex);
                if (f.lease) s->holder = self;
                if (f.head < RN_HEADS) { s->head = (int)f.head; rn_newest[f.head] = s; }
                pthread_mutex_unlock(&rn_state_mutex);
            }
        }
        if (s->scanout && !rn_scanout_presents()) {
            pthread_mutex_lock(&rn_state_mutex); s->head = 0; rn_newest[0] = s; pthread_mutex_unlock(&rn_state_mutex);
        }
        // CoreDisplay composes in surfaces of the same name that it never shows: once the frames go through leases, nobody reads their pages.
        const BOOL kept = s->root && s->scanout && !shown && rn_scanout_direct();
        if (s->root && !kept) {
            if (shown && s->bgr10) {
                if (e) { rn_rt_blit_end(e); e = NULL; }
                if (!rn_copy_bgr10_to_bgra8(buffer, d, s, to, (uint32_t)row)) continue;
            } else if ((!e && !(e = rn_rt_blit_begin(buffer))) || !rn_copy(e, s, NO, to, offset, row)) {
                continue;
            }
        }
        if (kept) rn_n.kept++;
        else if (shown) rn_n.shown++;
        else if (s->root) { rn_n.stores++; rn_n.stored += s->h * s->row; }
        if (shown && s->root && !picture && rn_picture_due()) {
            RedNaviMTLBuffer *b = [[RedNaviMTLBuffer alloc] initWithDevice:d length:s->w * s->h * 4 options:MTLResourceStorageModeShared bytes:NULL];
            const BOOL dumped = b && (s->bgr10 ? rn_copy_bgr10_to_bgra8(buffer, d, s, b, (uint32_t)(s->w * 4))
                                               : ((e || (e = rn_rt_blit_begin(buffer))) && rn_copy(e, s, NO, b, 0, s->w * 4)));
            if (dumped) { picture = b; pictureW = s->w; pictureH = s->h; }
        }
        pthread_mutex_lock(&rn_state_mutex);
        if (s->root) s->pagesStale = shown || kept;
        pthread_mutex_unlock(&rn_state_mutex);
        if (!shown && !kept) [stored addObject:s];
    }
    if (e) rn_rt_blit_end(e);
    [written removeAllObjects];
}

- (int)commit:(rn_rt_command_buffer *)buffer queue:(rn_rt_queue *)q device:(id<MTLDevice>)d owner:(id)owner failForTest:(BOOL)fail {
    c = buffer; queue = q; keep = owner; failed = fail;
    const BOOL surfaces = used.count != 0 || preamble != NULL;
    if (surfaces) pthread_mutex_lock(&rn_commit_mutex);
    if (surfaces && rn_use_count_on()) {
        counted = used.allObjects;
        for (RNSurface *s in counted) IOSurfaceIncrementUseCount(s->io);
    }
    if (surfaces) [self prepare:buffer device:d];
    void *context = (void *)CFBridgingRetain(self);
    int ok = rn_rt_command_buffer_on_completed(buffer, rn_record_completed, context);
    if (!ok) CFRelease(context);
    if (preamble) rn_rt_command_buffer_commit(preamble);
    @synchronized (self) { committed = YES; }      // before commit: a fast GPU completion can run rn_record_completed before this thread continues
    ok = rn_rt_command_buffer_commit(buffer) && ok;
    if (!ok) {
        NSArray<RNSurface *> *undo = nil;
        @synchronized (self) { committed = NO; undo = counted; counted = nil; zcHeld = nil; }
        for (RNSurface *s in undo) IOSurfaceDecrementUseCount(s->io);
    }
    NSMutableArray *goneZc = ok ? nil : [NSMutableArray new];
    pthread_mutex_lock(&rn_state_mutex);
    for (RNSurface *s in used) { s->used = rn_now(); if (ok) s->last = self; }
    if (!ok) for (RNSurface *s in used) {
        s->valid = NO;
        if (s->holder == self) s->holder = nil;
        if (s->zcFrom) { [goneZc addObject:s->zcFrom]; s->zcFrom = nil; s->zcSeed = 0; s->pagesStale = NO; }
    }
    pthread_mutex_unlock(&rn_state_mutex);
    goneZc = nil;
    if (surfaces) pthread_mutex_unlock(&rn_commit_mutex);
    if (!ok) keep = nil;
    return ok;
}
// A lost device stays lost for the process. WindowServer would go on without a picture for ever, so it ends here and launchd starts it again (loader.c counts these starts).
static void rn_failed(rn_rt_command_buffer *c) {
    if (!rn_rt_command_buffer_error(c)) return;
    static _Atomic unsigned said;
    if (said++ < 20) rn_log("command buffer failed: %s", rn_rt_error());
    if (!rn_rt_device_lost(rn_rt()) || strcmp(getprogname(), "WindowServer") != 0) return;
    rn_log("the device is lost: WindowServer starts again");
    abort();
}
static void rn_record_completed(void *context) {
    RNRecord *r = CFBridgingRelease(context);
    rn_failed(r->c);
    if (r->preamble) rn_failed(r->preamble);
    uint64_t t[4];
    rn_rt_command_buffer_times(r->c, &t[0], &t[1], &t[2], &t[3]);
    rn_n.buffers++; rn_n.card += t[3] - t[2];
    [r finish];
    NSArray<dispatch_block_t> *told;
    @synchronized (r) { r->finished = YES; told = r->handlers; r->handlers = [NSMutableArray new]; }      // the command buffer may be gone once `keep` is
    for (dispatch_block_t h in told) h();
    r->keep = nil;
}

// Waits, at most `ms`, for the command buffer to complete, and does what follows that: from any thread, and more than once.
- (void)waitFor:(unsigned)ms {
    const uint64_t deadline = rn_now() + ms * 1000000ull;
    for (;;) {
        @synchronized (self) {
            if (finished) return;
            if (committed && rn_rt_command_buffer_status(c) >= MTLCommandBufferStatusCompleted) break;
        }
        if (rn_now() >= deadline) return;
        usleep(100);
    }
    [self finish];
}
- (void)finish {
    NSArray<dispatch_block_t> *mine, *shows;
    @synchronized (self) {
        if (finished || !committed || rn_rt_command_buffer_status(c) < MTLCommandBufferStatusCompleted) return;
        finished = YES;
        const BOOL bad = failed || rn_rt_command_buffer_status(c) == MTLCommandBufferStatusError ||
                         (preamble && rn_rt_command_buffer_status(preamble) == MTLCommandBufferStatusError);
        if (bad && zcHeld.count > 0) atomic_fetch_add(&rn_vcn_fail_streak, 1);
        NSMutableArray *goneZc = bad ? [NSMutableArray new] : nil;
        pthread_mutex_lock(&rn_state_mutex);
        for (RNSurface *s in loads) s->loads--;
        if (bad) {
            for (RNSurface *s in used) {
                if (s->zcFrom) { [goneZc addObject:s->zcFrom]; s->zcFrom = nil; s->zcSeed = 0; s->valid = NO; s->pagesStale = NO; }
                else if (!s->pagesStale) s->valid = NO;
            }
        }      // a shown surface keeps its private picture: the pages are older still
        else for (RNSurface *s in stored) {
            const uint32_t before = IOSurfaceGetSeed(s->io);
            rn_bump(s->io);
            if (before == s->agreed && IOSurfaceGetSeed(s->io) == before + 1) s->agreed = before + 1;
        }
        pthread_mutex_unlock(&rn_state_mutex);
        goneZc = nil;
        // Release IOSurface use-counts AFTER the written-surface seed bump so producers never recycle before bump completes.
        for (RNSurface *s in counted) IOSurfaceDecrementUseCount(s->io);
        counted = nil;
        zcHeld = nil;
        // A lease of a failed command buffer is not committed: the kext gives the same display surface at the next lease of this surface, or takes it back for another.
        if (!bad) for (unsigned i = 0; i < nframes; i++) rn_display_commit(&frames[i]);
        if (picture) { rn_picture_write(picture, pictureW, pictureH); picture = nil; }
        pthread_mutex_lock(&rn_state_mutex);
        for (RNSurface *s in used) { if (s->holder == self) s->holder = nil; if (s->last == self) s->last = nil; }
        pthread_mutex_unlock(&rn_state_mutex);
        mine = after; shows = presents;
        after = presents = nil;
    }
    // Outside the record's lock: a present takes QuartzCore's locks, and a thread holding those may be waiting for this command buffer.
    for (dispatch_block_t b in mine) b();
    for (dispatch_block_t b in shows) b();
}
@end

// ---- the CPU's access: to the surface's memory, which the textures then load because the lock moves the seed
static BOOL rn_fetch(RNSurface *s) {      // a surface shown by the display has its picture in the private texture only
    pthread_mutex_lock(&rn_commit_mutex);
    static rn_rt_queue *q;
    if (!q) q = rn_rt_queue_new(rn_rt(), 4);
    rn_rt_command_buffer *c = q ? rn_rt_command_buffer_new(q) : NULL;
    rn_rt_blit_encoder *e = c ? rn_rt_blit_begin(c) : NULL;
    BOOL ok = e && rn_copy(e, s, NO, s->pages, s->offset, s->row);
    if (e) rn_rt_blit_end(e);
    ok = ok && rn_rt_command_buffer_commit(c) && rn_rt_command_buffer_wait_completed(c);
    if (ok) { pthread_mutex_lock(&rn_state_mutex); s->pagesStale = NO; pthread_mutex_unlock(&rn_state_mutex); }
    if (c) rn_rt_command_buffer_free(c);
    pthread_mutex_unlock(&rn_commit_mutex);
    return ok;
}
BOOL rn_surface_cached(RNSurface *s) { return s->root != nil; }
BOOL rn_surface_is_scanout(RNSurface *s) { return s && s->scanout; }
BOOL rn_surface_access(RNSurface *s, BOOL write, MTLRegion r, void *bytes, NSUInteger bpr) {
    if (r.origin.z || r.size.depth != 1 || r.origin.x > s->w || r.size.width > s->w - r.origin.x || r.origin.y > s->h || r.size.height > s->h - r.origin.y ||
        !bytes || (r.size.height > 1 && bpr < r.size.width * s->texel)) return NO;
    pthread_mutex_lock(&rn_state_mutex); RNRecord *last = s->last; pthread_mutex_unlock(&rn_state_mutex);
    [last waitFor:2000];      // a committed command buffer sees the texture as it was at its commit, and a read sees what it wrote
    pthread_mutex_lock(&rn_state_mutex); const BOOL stale = s->pagesStale; pthread_mutex_unlock(&rn_state_mutex);
    if (stale && !rn_fetch(s)) return NO;
    const uint32_t lock = write ? 0 : kIOSurfaceLockReadOnly;
    if (IOSurfaceLock(s->io, lock, NULL) != kIOReturnSuccess) return NO;
    uint8_t *at = (uint8_t *)IOSurfaceGetBaseAddress(s->io) + s->offset + r.origin.y * s->row + r.origin.x * s->texel;
    for (NSUInteger y = 0; y < r.size.height; y++, at += s->row) {
        uint8_t *mine = (uint8_t *)bytes + y * bpr;
        if (write) memcpy(at, mine, r.size.width * s->texel);
        else memcpy(mine, at, r.size.width * s->texel);
    }
    IOSurfaceUnlock(s->io, lock, NULL);
    return YES;
}
void rn_surface_wrote_by_cpu(RNSurface *s) { rn_bump(s->io); }
