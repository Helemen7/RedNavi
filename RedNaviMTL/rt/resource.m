// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#import "rt.h"
#include <mach/mach.h>

@implementation RedNaviMTLBuffer {
    id<MTLDevice> dev;
    NSUInteger len;
    MTLResourceOptions options;
}
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(MTLResourceOptions)o bytes:(const void *)bytes {
    if (!(self = [super init])) return nil;
    dev = d; len = l; options = o;
    const MTLStorageMode mode = self.storageMode;
    b = rn_rt_buffer_new(rn_rt(), l, mode == MTLStorageModePrivate ? RN_RT_PRIVATE : mode == MTLStorageModeManaged ? RN_RT_MANAGED : RN_RT_SHARED, bytes);
    if (!b) rn_log("buffer of %lu bytes, options 0x%lx: %s", (unsigned long)l, (unsigned long)o, rn_rt_error());
    return b ? self : nil;
}
static void rn_release_pages(void *context) { ((void (^)(void))CFBridgingRelease(context))(); }
- (instancetype)initWithDevice:(id<MTLDevice>)d noCopy:(void *)bytes length:(NSUInteger)l options:(MTLResourceOptions)o deallocator:(void (^)(void *, NSUInteger))dealloc {
    if (!(self = [super init])) return nil;
    dev = d; len = l; options = o;
    void (^release)(void) = ^{ if (dealloc) dealloc(bytes, l); };
    void *context = (void *)CFBridgingRetain([release copy]);
    b = rn_rt_buffer_new_no_copy(rn_rt(), bytes, l, rn_release_pages, context);
    if (b) return self;
    rn_log("buffer over %lu bytes of the caller at %p: %s", (unsigned long)l, bytes, rn_rt_error());
    CFRelease(context);
    return nil;
}
- (void)dealloc { rn_rt_buffer_free(b); }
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
    return m == MTLHazardTrackingModeDefault ? MTLHazardTrackingModeTracked : m;      // what the runtime does with a buffer outside a heap
}
- (NSUInteger)allocatedSize { return len; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { return KERN_SUCCESS; }
- (id<MTLBuffer>)remoteStorageBuffer { return nil; }
- (id<MTLBuffer>)newRemoteBufferViewForDevice:(id<MTLDevice>)d { return nil; }
- (MTLBufferSparseTier)sparseBufferTier { return MTLBufferSparseTierNone; }
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range {}
- (void)removeAllDebugMarkers {}
@end
