// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// MTLFunctionHandle and MTLVisibleFunctionTable: a handle is one of the functions a pipeline links, and a table of handles is memory of the runtime's that a shader reads.

#import "rt.h"

@interface RedNaviMTLFunctionHandle : NSObject <MTLFunctionHandle> {
@public
    rn_rt_handle *h;
    id<MTLDevice> dev;
    NSString *name;
}
@end
@implementation RedNaviMTLFunctionHandle
- (void)dealloc { rn_rt_handle_free(h); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)name { return name; }
- (MTLFunctionType)functionType { return MTLFunctionTypeVisible; }
@end

@implementation RedNaviMTLVisibleFunctionTable {
    id<MTLDevice> dev;
    NSUInteger count;
}
@synthesize label;
+ (instancetype)tableWithDevice:(id<MTLDevice>)d table:(rn_rt_table *)table count:(NSUInteger)n {
    if (!table) { rn_refused("newVisibleFunctionTableWithDescriptor:"); return nil; }
    RedNaviMTLVisibleFunctionTable *o = [self new];
    o->t = table; o->dev = d; o->count = n;
    return o;
}
- (void)dealloc { rn_rt_table_free(t); }
- (id<MTLDevice>)device { return dev; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = rn_rt_table_gpu_resource_id(t); return r; }
- (void)setFunctions:(const id<MTLFunctionHandle> __unsafe_unretained [])functions withRange:(NSRange)range {
    if (range.location > count || range.length > count - range.location) { rn_log("setFunctions:withRange: past the table's %lu entries", (unsigned long)count); return; }
    const rn_rt_handle **h = calloc(range.length ?: 1, sizeof *h);
    for (NSUInteger i = 0; i < range.length; i++) h[i] = functions[i] ? ((RedNaviMTLFunctionHandle *)functions[i])->h : NULL;
    if (!rn_rt_table_set(t, h, rn_u32(range.location), rn_u32(range.length))) rn_refused("setFunctions:withRange:");
    free(h);
}
- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index {
    const id<MTLFunctionHandle> __unsafe_unretained one[1] = {function};
    [self setFunctions:one withRange:NSMakeRange(index, 1)];
}
// MTLResource's: the table is the runtime's own memory, which its command buffer keeps.
- (MTLStorageMode)storageMode { return MTLStorageModeShared; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModeShared; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s { return MTLPurgeableStateNonVolatile; }
- (NSUInteger)allocatedSize { return 0; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
@end

// The handle of `function` in a pipeline, nil for a function it does not link.
static id<MTLFunctionHandle> rn_handle(id<MTLFunction> function, id<MTLDevice> d, rn_rt_handle *(^ask)(const rn_rt_function *)) {
    RedNaviMTLFunction *f = function ? rn_own_function(function, d) : nil;
    if (!f) return nil;
    NSMutableArray *held = [NSMutableArray new];
    const rn_rt_function described = rn_describe_function(f, held);
    rn_rt_handle *h = ask(&described);
    if (!h) return nil;
    RedNaviMTLFunctionHandle *o = [RedNaviMTLFunctionHandle new];
    o->h = h; o->dev = d; o->name = f.name;
    return o;
}

@implementation RedNaviMTLComputePipelineState (FunctionTable)
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function {
    return rn_handle(function, self.device, ^(const rn_rt_function *f) { return rn_rt_compute_function_handle(self->p, f); });
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)d {
    return [RedNaviMTLVisibleFunctionTable tableWithDevice:self.device table:rn_rt_compute_table_new(p, d.functionCount) count:d.functionCount];
}
@end

@implementation RedNaviMTLRenderPipelineState (FunctionTable)
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stages {
    if (stages != MTLRenderStageVertex && stages != MTLRenderStageFragment) return nil;
    const uint32_t stage = stages == MTLRenderStageVertex ? RN_RT_VERTEX : RN_RT_FRAGMENT;
    return rn_handle(function, self.device, ^(const rn_rt_function *f) { return rn_rt_render_function_handle(self->p, f, stage); });
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)d stage:(MTLRenderStages)stages {
    return [RedNaviMTLVisibleFunctionTable tableWithDevice:self.device table:rn_rt_render_table_new(p, d.functionCount) count:d.functionCount];
}
@end
