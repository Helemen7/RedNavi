// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#import "rt.h"
#include <mach/mach.h>

_Atomic uint64_t rn_allocated;

@implementation RedNaviMTLBuffer {
    BOOL counted;
    id<MTLDevice> dev;
    NSUInteger len;
    MTLResourceOptions options;
    id<MTLHeap> owner;       // the heap the buffer lies in, or nil
    BOOL aliasable;
}
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(MTLResourceOptions)o bytes:(const void *)bytes {
    if (!(self = [super init])) return nil;
    dev = d; len = l; options = o;
    const MTLStorageMode mode = self.storageMode;
    b = rn_rt_buffer_new(rn_rt(), l, mode == MTLStorageModePrivate ? RN_RT_PRIVATE : mode == MTLStorageModeManaged ? RN_RT_MANAGED : RN_RT_SHARED, bytes);
    if (!b) rn_log("buffer of %lu bytes, options 0x%lx: %s", (unsigned long)l, (unsigned long)o, rn_rt_error());
    if ((counted = b != NULL)) rn_allocated += len;
    return b ? self : nil;
}
- (instancetype)initWithHeap:(id<MTLHeap>)heap buffer:(rn_rt_buffer *)buffer length:(NSUInteger)l options:(MTLResourceOptions)o {
    if (!(self = [super init])) return nil;       // ARC then deallocs nothing: the buffer is freed below
    dev = heap.device; owner = heap; len = l; options = o; b = buffer;
    return b ? self : nil;
}
static void rn_release_pages(void *context) { ((void (^)(void))CFBridgingRelease(context))(); }
- (instancetype)initWithDevice:(id<MTLDevice>)d noCopy:(void *)bytes length:(NSUInteger)l options:(MTLResourceOptions)o deallocator:(void (^)(void *, NSUInteger))dealloc {
    if (!(self = [super init])) return nil;
    dev = d; len = l; options = o;
    void (^release)(void) = ^{ if (dealloc) dealloc(bytes, l); };
    void *context = (void *)CFBridgingRetain([release copy]);
    b = rn_rt_buffer_new_no_copy(rn_rt(), bytes, l, rn_release_pages, context);
    if (b) { counted = YES; rn_allocated += l; return self; }
    static _Atomic int told;       // the compositor meets read-only memory at every image of a client's
    if (told++ < 4) rn_log("buffer over %lu bytes of the caller at %p: %s", (unsigned long)l, bytes, rn_rt_error());
    CFRelease(context);
    return nil;
}
- (void)dealloc {
    if (counted) rn_allocated -= len;
    rn_rt_buffer_free(b);
}
- (id<MTLDevice>)device { return dev; }
- (NSUInteger)length { return len; }
- (void *)contents { return rn_rt_buffer_contents(b); }
- (uint64_t)gpuAddress { return rn_rt_buffer_gpu_address(b); }
- (void)didModifyRange:(NSRange)r { if (!rn_rt_buffer_did_modify(b, r.location, r.length)) rn_refused("didModifyRange"); }
- (MTLResourceOptions)resourceOptions { return options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode {
    const MTLHazardTrackingMode m = (MTLHazardTrackingMode)((options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift);
    if (m != MTLHazardTrackingModeDefault) return m;
    return owner ? owner.hazardTrackingMode : MTLHazardTrackingModeTracked;       // Metal's defaults; the runtime tracks every resource all the same
}
- (NSUInteger)allocatedSize { return len; }
- (id<MTLHeap>)heap { return owner; }
- (NSUInteger)heapOffset { return owner ? rn_rt_buffer_heap_offset(b) : 0; }
- (BOOL)isAliasable { return aliasable; }
- (void)makeAliasable { if (owner) { rn_rt_buffer_make_aliasable(b); aliasable = YES; } }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { return KERN_SUCCESS; }
- (id<MTLBuffer>)remoteStorageBuffer { return nil; }
- (id<MTLBuffer>)newRemoteBufferViewForDevice:(id<MTLDevice>)d { return nil; }
- (MTLBufferSparseTier)sparseBufferTier { return MTLBufferSparseTierNone; }
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range {}
- (void)removeAllDebugMarkers {}
// Private, for AppleMetalOpenGLRenderer, as a texture's.
- (BOOL)isComplete { return rn_gl_idle(); }
- (BOOL)isWriteComplete { return rn_gl_idle(); }
- (void)waitUntilComplete { rn_gl_wait(); }
@end
