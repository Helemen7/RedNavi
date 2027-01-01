// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// MTLHeap. The runtime leaves it to its consumer; where each resource lies is rn-m2rt's (heap.rs).
#import "rt.h"

@implementation RedNaviMTLHeap {
    id<MTLDevice> dev;
    NSUInteger size_;
    MTLStorageMode mode;
    MTLCPUCacheMode cache;
    MTLHazardTrackingMode tracking;
    MTLHeapType type_;
}
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLHeapDescriptor *)x {
    if (!(self = [super init])) return nil;
    dev = d; size_ = x.size; mode = x.storageMode; cache = x.cpuCacheMode; type_ = x.type;
    tracking = x.hazardTrackingMode == MTLHazardTrackingModeDefault ? MTLHazardTrackingModeUntracked : x.hazardTrackingMode;
    if (type_ != MTLHeapTypeAutomatic && type_ != MTLHeapTypePlacement) { rn_log("heap of type %ld: not supported", (long)type_); return nil; }
    h = rn_rt_heap_new(rn_rt(), size_, (uint32_t)mode, type_ == MTLHeapTypePlacement);
    if (!h) rn_log("heap of %lu bytes, storage mode %lu: %s", (unsigned long)size_, (unsigned long)mode, rn_rt_error());
    if (h) rn_allocated += size_;
    return h ? self : nil;
}
- (void)dealloc {
    if (h) rn_allocated -= size_;
    rn_rt_heap_free(h);
}
- (id<MTLDevice>)device { return dev; }
- (NSUInteger)size { return size_; }
- (NSUInteger)usedSize { return rn_rt_heap_used_size(h); }
- (NSUInteger)currentAllocatedSize { return size_; }
- (NSUInteger)allocatedSize { return size_; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment { return rn_rt_heap_max_available(h, alignment); }
- (MTLHeapType)type { return type_; }
- (MTLStorageMode)storageMode { return mode; }
- (MTLCPUCacheMode)cpuCacheMode { return cache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return tracking; }
- (MTLResourceOptions)resourceOptions {
    return (MTLResourceOptions)mode << MTLResourceStorageModeShift | (MTLResourceOptions)cache << MTLResourceCPUCacheModeShift | (MTLResourceOptions)tracking << MTLResourceHazardTrackingModeShift;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (NSUInteger)protectionOptions { return 0; }

// A resource's storage and cache modes are the heap's.
- (BOOL)accepts:(MTLStorageMode)m cache:(MTLCPUCacheMode)c {
    if (m == mode && c == cache) return YES;
    rn_log("a resource of storage mode %lu, cache mode %lu in a heap of %lu, %lu", (unsigned long)m, (unsigned long)c, (unsigned long)mode, (unsigned long)cache);
    return NO;
}
- (id<MTLBuffer>)buffer:(NSUInteger)length options:(MTLResourceOptions)o at:(uint64_t)offset {
    if (![self accepts:(MTLStorageMode)((o & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift) cache:(MTLCPUCacheMode)((o & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift)]) return nil;
    rn_rt_buffer *b = rn_rt_heap_buffer_new(h, length, offset);
    if (!b) { rn_log("heap buffer of %lu bytes: %s", (unsigned long)length, rn_rt_error()); return nil; }
    return [[RedNaviMTLBuffer alloc] initWithHeap:self buffer:b length:length options:o];
}
- (id<MTLTexture>)texture:(MTLTextureDescriptor *)x at:(uint64_t)offset {
    if (![self accepts:x.storageMode cache:x.cpuCacheMode]) return nil;
    const rn_rt_texture_desc c = rn_texture_desc(x);
    rn_rt_texture *t = rn_rt_heap_texture_new(h, &c, offset);
    if (!t) { rn_log("heap texture %ux%u, format %u: %s", c.width, c.height, c.pixel_format, rn_rt_error()); return nil; }
    return [[RedNaviMTLTexture alloc] initWithHeap:self texture:t descriptor:x];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)o { return [self buffer:length options:o at:UINT64_MAX]; }
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)o offset:(NSUInteger)offset { return [self buffer:length options:o at:offset]; }
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d { return [self texture:d at:UINT64_MAX]; }
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset { return [self texture:d at:offset]; }
@end

void rn_heap_install(Class k, Class sup) {
    rn_make(k, sup, "newHeapWithDescriptor:", "@24@0:8@16", ^uintptr_t(id self, MTLHeapDescriptor *d) { return GIVE([[RedNaviMTLHeap alloc] initWithDevice:self descriptor:d]); });
    rn_make(k, sup, "heapBufferSizeAndAlignWithLength:options:", "{?=QQ}32@0:8Q16Q24", ^MTLSizeAndAlign(id self, NSUInteger n, NSUInteger o) {
        uint64_t size = 0, align = 0;
        rn_rt_buffer_size_and_align(rn_rt(), n, &size, &align);
        return (MTLSizeAndAlign){size, align};
    });
    rn_make(k, sup, "heapTextureSizeAndAlignWithDescriptor:", "{?=QQ}24@0:8@16", ^MTLSizeAndAlign(id self, MTLTextureDescriptor *d) {
        const rn_rt_texture_desc c = rn_texture_desc(d);
        uint64_t size = 0, align = 0;
        if (!rn_rt_texture_size_and_align(rn_rt(), &c, &size, &align)) rn_refused("heapTextureSizeAndAlignWithDescriptor");
        return (MTLSizeAndAlign){size, align};
    });
}
