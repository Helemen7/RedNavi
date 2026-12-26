// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// MTLTexture: the device's, a buffer's, a heap's, a view, and one over an IOSurface's pages.
#import "rt.h"
#import <IOSurface/IOSurface.h>
#include <unistd.h>

rn_rt_texture_desc rn_texture_desc(MTLTextureDescriptor *d) {
    const MTLTextureSwizzleChannels w = d.swizzle;
    return (rn_rt_texture_desc){(uint32_t)d.textureType, rn_u32(d.pixelFormat), rn_u32(d.width), rn_u32(d.height), rn_u32(d.depth), rn_u32(d.mipmapLevelCount), rn_u32(d.sampleCount),
        rn_u32(d.arrayLength), rn_u32(d.usage), (uint32_t)d.storageMode, {w.red, w.green, w.blue, w.alpha}};
}

static uint32_t rn_slices(const rn_rt_texture_desc *d) {
    const BOOL cube = d->texture_type == MTLTextureTypeCube || d->texture_type == MTLTextureTypeCubeArray;
    return d->array_length * (cube ? 6 : 1);
}

// The runtime's buffer over a surface's pages, one for all the textures of the surface: it orders accesses by the memory it knows, and two imports of the same pages are two
// memories to it. The entry goes with the last texture (the buffer holds the surface until the runtime has let the pages go).
RedNaviMTLBuffer *rn_surface_pages(id<MTLDevice> d, IOSurfaceRef io, void *base, size_t length) {
    static NSMapTable<NSNumber *, RedNaviMTLBuffer *> *made;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ made = [NSMapTable strongToWeakObjectsMapTable]; });
    @synchronized (made) {
        NSNumber *key = @(IOSurfaceGetID(io));
        RedNaviMTLBuffer *pages = [made objectForKey:key];
        if (pages && pages.length == length && rn_rt_buffer_contents(pages->b) == base) return pages;
        // Over the pages as host memory the runtime copies the bytes in before each use and back after a write. Over the same pages as a dma-buf's import the texture lies in
        // place and the GPU reads system memory across PCIe, which on the RX 7800 XT is no faster (tools/rt_surface_bench.m): off unless asked for, to measure it.
        CFRetain(io);
        void (^release)(void) = ^{ CFRelease(io); };
        pages = getenv("RN_RT_SURFACE_IN_PLACE") ? [[RedNaviMTLBuffer alloc] initWithDevice:d pages:base length:length release:release] : nil;
        if (!pages) pages = [[RedNaviMTLBuffer alloc] initWithDevice:d noCopy:base length:length options:MTLResourceStorageModeShared deallocator:^(void *bytes, NSUInteger n) { release(); }];
        if (!pages) { CFRelease(io); return nil; }
        [made setObject:pages forKey:key];
        return pages;
    }
}

@implementation RedNaviMTLTexture {
    id<MTLDevice> dev;
    MTLStorageMode mode;                // as asked for
    MTLCPUCacheMode cache;
    MTLHazardTrackingMode tracking;
    BOOL optimized, aliasable;
    id<MTLHeap> owner;
    RedNaviMTLTexture *parent;          // of a view
    NSUInteger parentLevel, parentSlice;
    RedNaviMTLBuffer *over;             // the buffer the texture was made over
    NSUInteger overOffset, overRow;
    IOSurfaceRef surface;
    NSUInteger plane;
}
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d texture:(rn_rt_texture *)texture descriptor:(MTLTextureDescriptor *)x {
    if (!texture || !(self = [super init])) return nil;
    dev = d; t = texture;
    rn_rt_texture_descriptor(t, &desc);
    mode = x ? x.storageMode : (MTLStorageMode)desc.storage;
    cache = x.cpuCacheMode;
    tracking = x.hazardTrackingMode == MTLHazardTrackingModeDefault ? MTLHazardTrackingModeTracked : x.hazardTrackingMode;
    optimized = x ? x.allowGPUOptimizedContents : YES;
    return self;
}
- (instancetype)initWithHeap:(id<MTLHeap>)heap texture:(rn_rt_texture *)texture descriptor:(MTLTextureDescriptor *)x {
    if (!(self = [self initWithDevice:heap.device texture:texture descriptor:x])) return nil;
    owner = heap;
    if (x.hazardTrackingMode == MTLHazardTrackingModeDefault) tracking = heap.hazardTrackingMode;
    return self;
}
- (void)dealloc {
    rn_rt_texture_free(t);
    if (surface) CFRelease(surface);
}
- (id<MTLDevice>)device { return dev; }
- (MTLTextureType)textureType { return (MTLTextureType)desc.texture_type; }
- (MTLPixelFormat)pixelFormat { return (MTLPixelFormat)desc.pixel_format; }
- (NSUInteger)width { return desc.width; }
- (NSUInteger)height { return desc.height; }
- (NSUInteger)depth { return desc.depth; }
- (NSUInteger)mipmapLevelCount { return desc.mipmap_level_count; }
- (NSUInteger)sampleCount { return desc.sample_count; }
- (NSUInteger)arrayLength { return desc.array_length; }
- (MTLTextureUsage)usage { return desc.usage ? desc.usage : 0x17; }       // Unknown: Metal answers every use but atomics
- (MTLTextureSwizzleChannels)swizzle { return (MTLTextureSwizzleChannels){desc.swizzle[0], desc.swizzle[1], desc.swizzle[2], desc.swizzle[3]}; }
- (MTLStorageMode)storageMode { return mode; }
- (MTLCPUCacheMode)cpuCacheMode { return cache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return tracking; }
- (MTLResourceOptions)resourceOptions {
    return (MTLResourceOptions)mode << MTLResourceStorageModeShift | (MTLResourceOptions)cache << MTLResourceCPUCacheModeShift | (MTLResourceOptions)tracking << MTLResourceHazardTrackingModeShift;
}
- (BOOL)allowGPUOptimizedContents { return optimized; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (BOOL)isShareable { return NO; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)isSparse { return NO; }
- (MTLTextureSparseTier)sparseTextureTier { return MTLTextureSparseTierNone; }
- (NSUInteger)firstMipmapInTail { return 0; }
- (NSUInteger)tailSizeInBytes { return 0; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = rn_rt_texture_gpu_resource_id(t); return r; }

- (NSUInteger)allocatedSize {
    if (parent) return parent.allocatedSize;
    if (surface) return IOSurfaceGetAllocSize(surface);
    if (over) return over.allocatedSize;
    uint64_t size = 0, align = 0;
    return rn_rt_texture_size_and_align(rn_rt(), &desc, &size, &align) ? size : 0;
}
- (id<MTLHeap>)heap { return parent ? parent.heap : owner; }
- (NSUInteger)heapOffset { return parent ? parent.heapOffset : owner ? rn_rt_texture_heap_offset(t) : 0; }
- (BOOL)isAliasable { return parent ? parent.isAliasable : aliasable; }
- (void)makeAliasable { if (owner) { rn_rt_texture_make_aliasable(t); aliasable = YES; } }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { return KERN_SUCCESS; }

- (id<MTLTexture>)parentTexture { return parent; }
- (NSUInteger)parentRelativeLevel { return parentLevel; }
- (NSUInteger)parentRelativeSlice { return parentSlice; }
- (id<MTLBuffer>)buffer { return parent ? parent.buffer : surface ? nil : over; }       // over holds a surface's imported pages, which are not the application's buffer
- (NSUInteger)bufferOffset { return parent ? parent.bufferOffset : overOffset; }
- (NSUInteger)bufferBytesPerRow { return parent ? parent.bufferBytesPerRow : overRow; }
- (id<MTLResource>)rootResource { return parent ? (parent.rootResource ?: parent) : self.buffer; }
- (IOSurfaceRef)iosurface { return parent ? parent.iosurface : surface; }
- (NSUInteger)iosurfacePlane { return parent ? parent.iosurfacePlane : plane; }
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)d { rn_log("newRemoteTextureViewForDevice: not supported"); return nil; }
- (MTLSharedTextureHandle *)newSharedTextureHandle { rn_log("newSharedTextureHandle: not written yet"); return nil; }

// ---- views
- (id<MTLTexture>)view:(MTLPixelFormat)pf type:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices swizzle:(const MTLTextureSwizzleChannels *)w {
    const uint8_t channels[4] = {w ? w->red : 0, w ? w->green : 0, w ? w->blue : 0, w ? w->alpha : 0};
    rn_rt_texture *v = rn_rt_texture_new_view(t, rn_u32(pf), (uint32_t)type, rn_u32(levels.location), rn_u32(levels.length), rn_u32(slices.location), rn_u32(slices.length), w ? channels : NULL);
    if (!v) { rn_log("texture view, format %lu as %lu, type %lu: %s", (unsigned long)desc.pixel_format, (unsigned long)pf, (unsigned long)type, rn_rt_error()); return nil; }
    RedNaviMTLTexture *view = [[RedNaviMTLTexture alloc] initWithDevice:dev texture:v descriptor:nil];
    view->parent = self; view->parentLevel = levels.location; view->parentSlice = slices.location;
    view->mode = mode; view->cache = cache; view->tracking = tracking; view->optimized = optimized;
    return view;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf {
    return [self view:pf type:self.textureType levels:NSMakeRange(0, desc.mipmap_level_count) slices:NSMakeRange(0, rn_slices(&desc)) swizzle:NULL];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices {
    return [self view:pf type:type levels:levels slices:slices swizzle:NULL];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)w {
    return [self view:pf type:type levels:levels slices:slices swizzle:&w];
}

// ---- the CPU's access
#define ORIGIN_SIZE(r) (const uint32_t[3]){rn_u32((r).origin.x), rn_u32((r).origin.y), rn_u32((r).origin.z)}, (const uint32_t[3]){rn_u32((r).size.width), rn_u32((r).size.height), rn_u32((r).size.depth)}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    if (!rn_rt_texture_replace_region(t, ORIGIN_SIZE(r), rn_u32(level), rn_u32(slice), bytes, bpr, bpi)) rn_refused("replaceRegion");
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr {
    [self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bpr bytesPerImage:0];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    if (!rn_rt_texture_get_bytes(t, bytes, bpr, bpi, ORIGIN_SIZE(r), rn_u32(level), rn_u32(slice))) rn_refused("getBytes");
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level {
    [self getBytes:bytes bytesPerRow:bpr bytesPerImage:0 fromRegion:r mipmapLevel:level slice:0];
}

// ---- over a buffer
+ (RedNaviMTLTexture *)textureOver:(RedNaviMTLBuffer *)b descriptor:(MTLTextureDescriptor *)x storage:(MTLStorageMode)storage offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    rn_rt_texture_desc c = rn_texture_desc(x);
    c.storage = (uint32_t)storage;       // the texels are the buffer's, and so is where they lie
    rn_rt_texture *t = rn_rt_texture_new_buffer(rn_rt(), b->b, &c, offset, bpr);
    if (!t) { rn_log("texture %ux%u, format %u, over a buffer at %lu, %lu bytes a row: %s", c.width, c.height, c.pixel_format, (unsigned long)offset, (unsigned long)bpr, rn_rt_error()); return nil; }
    RedNaviMTLTexture *made = [[RedNaviMTLTexture alloc] initWithDevice:b.device texture:t descriptor:x];
    made->over = b; made->overOffset = offset; made->overRow = bpr;
    return made;
}

// ---- over an IOSurface: the surface's pages imported as a buffer, and a linear texture over it, so that the CPU and other processes read what the GPU wrote.
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)x surface:(IOSurfaceRef)io plane:(NSUInteger)p {
    RedNaviScanout *shown = p == 0 ? rn_scanout(d, x, io) : nil;
    if (shown) {
        rn_rt_texture *v = rn_rt_texture_new_view(shown.texture->t, rn_u32(x.pixelFormat), MTLTextureType2D, 0, 1, 0, 1, NULL);
        if (!v) rn_log("scanout surface as format %lu: %s", (unsigned long)x.pixelFormat, rn_rt_error());
        if (!(self = [self initWithDevice:d texture:v descriptor:x])) return nil;
        scan = shown; surface = (IOSurfaceRef)CFRetain(io);
        return self;
    }
    const size_t planes = IOSurfaceGetPlaneCount(io);
    if (p >= (planes ? planes : 1)) { rn_log("IOSurface texture: no plane %lu", (unsigned long)p); return nil; }
    uint8_t *base = IOSurfaceGetBaseAddress(io);
    const size_t offset = planes ? (uint8_t *)IOSurfaceGetBaseAddressOfPlane(io, p) - base : 0;
    const size_t bpr = planes ? IOSurfaceGetBytesPerRowOfPlane(io, p) : IOSurfaceGetBytesPerRow(io);
    const size_t page = getpagesize(), length = (IOSurfaceGetAllocSize(io) + page - 1) & ~(page - 1);
    RedNaviMTLBuffer *pages = rn_surface_pages(d, io, base, length);
    if (!pages) return nil;
    rn_rt_texture_desc c = rn_texture_desc(x);
    c.storage = RN_RT_SHARED;
    rn_rt_texture *made = rn_rt_texture_new_buffer(rn_rt(), pages->b, &c, offset, bpr);
    if (!made) { rn_log("IOSurface texture %ux%u, format %u, %zu bytes a row: %s", c.width, c.height, c.pixel_format, bpr, rn_rt_error()); return nil; }
    if (!(self = [self initWithDevice:d texture:made descriptor:x])) return nil;
    over = pages;
    surface = (IOSurfaceRef)CFRetain(io);
    plane = p;
    return self;
}
@end

#pragma clang diagnostic ignored "-Wobjc-protocol-method-implementation"   // the class adopts MTLBuffer, and this is its one method that makes a texture
@implementation RedNaviMTLBuffer (RedNaviTexture)
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)x offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    return [RedNaviMTLTexture textureOver:self descriptor:x storage:self.storageMode offset:offset bytesPerRow:bpr];
}
@end

void rn_texture_install(Class k, Class sup) {
    rn_make(k, sup, "newTextureWithDescriptor:", "@24@0:8@16", ^uintptr_t(id self, MTLTextureDescriptor *x) {
        const rn_rt_texture_desc c = rn_texture_desc(x);
        rn_rt_texture *t = rn_rt_texture_new(rn_rt(), &c);
        if (!t) rn_log("texture type %u, format %u, %ux%ux%u, %u levels, %u samples, usage 0x%x, storage %u: %s", c.texture_type, c.pixel_format, c.width, c.height, c.depth,
                       c.mipmap_level_count, c.sample_count, c.usage, c.storage, rn_rt_error());
        return GIVE([[RedNaviMTLTexture alloc] initWithDevice:self texture:t descriptor:x]);
    });
    rn_make(k, sup, "newTextureWithDescriptor:iosurface:plane:", "@40@0:8@16^{__IOSurface=}24Q32", ^uintptr_t(id self, MTLTextureDescriptor *x, IOSurfaceRef io, NSUInteger p) {
        return io ? GIVE([[RedNaviMTLTexture alloc] initWithDevice:self descriptor:x surface:io plane:p]) : 0;
    });
    rn_make(k, sup, "minimumLinearTextureAlignmentForPixelFormat:", "Q24@0:8Q16", ^NSUInteger(id self, NSUInteger f) { return rn_rt_linear_texture_alignment(rn_rt(), rn_u32(f)); });
    rn_make(k, sup, "minimumTextureBufferAlignmentForPixelFormat:", "Q24@0:8Q16", ^NSUInteger(id self, NSUInteger f) { return rn_rt_texture_buffer_alignment(rn_rt(), rn_u32(f)); });
    rn_make(k, sup, "supportsTextureSampleCount:", "B24@0:8Q16", ^BOOL(id self, NSUInteger n) { return n == 1 || n == 2 || n == 4 || n == 8; });
    rn_make(k, sup, "readWriteTextureSupport", "Q16@0:8", ^NSUInteger(id self) { return MTLReadWriteTextureTier2; });
    rn_make(k, sup, "argumentBuffersSupport", "Q16@0:8", ^NSUInteger(id self) { return MTLArgumentBuffersTier2; });
    rn_make(k, sup, "supportsBCTextureCompression", "B16@0:8", ^BOOL(id self) { return YES; });
    rn_make(k, sup, "isDepth24Stencil8PixelFormatSupported", "B16@0:8", ^BOOL(id self) { return NO; });
}
