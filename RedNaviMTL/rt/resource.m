// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#import "rt.h"
#include "rn_pages.h"
#include <mach/mach.h>
#include <limits.h>
#include <unistd.h>

// The descriptor our Vulkan driver imports as a dma-buf of these pages (mesa-bridge/include/rn_pages.h), or -1. The runtime closes it.
static int rn_pages_fd(const void *bytes, size_t length) {
    char path[PATH_MAX];
    const size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path));      // the process's own, inside a sandbox too
    if (!n || n + 16 > sizeof(path) || strlcat(path, "rn-pages.XXXXXX", sizeof(path)) >= sizeof(path)) return -1;
    const int fd = mkstemp(path);
    if (fd < 0) return -1;
    unlink(path);
    const struct rn_pages_file f = {RN_PAGES_MAGIC, (uint64_t)(uintptr_t)bytes, length};
    if (write(fd, &f, sizeof(f)) == sizeof(f)) return fd;
    close(fd);
    return -1;
}

@implementation RedNaviMTLBuffer {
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
    return b ? self : nil;
}
- (instancetype)initWithHeap:(id<MTLHeap>)heap buffer:(rn_rt_buffer *)buffer length:(NSUInteger)l options:(MTLResourceOptions)o {
    if (!(self = [super init])) return nil;       // ARC then deallocs nothing: the buffer is freed below
    dev = heap.device; owner = heap; len = l; options = o; b = buffer;
    return b ? self : nil;
}
static void rn_release_pages(void *context) { ((void (^)(void))CFBridgingRelease(context))(); }
- (instancetype)initWithDevice:(id<MTLDevice>)d pages:(void *)bytes length:(NSUInteger)l release:(void (^)(void))release {
    if (!(self = [super init])) return nil;
    dev = d; len = l; options = MTLResourceStorageModeShared;
    const int fd = rn_pages_fd(bytes, l);
    if (fd < 0) { rn_log("no descriptor for %lu bytes of pages: errno %d", (unsigned long)l, errno); return nil; }
    void *context = (void *)CFBridgingRetain([release copy]);
    b = rn_rt_buffer_new_dma_buf(rn_rt(), fd, bytes, l, rn_release_pages, context);
    if (b) return self;
    rn_log("%lu bytes of pages at %p as a dma-buf: %s", (unsigned long)l, bytes, rn_rt_error());
    CFRelease(context);
    return nil;
}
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
@end
