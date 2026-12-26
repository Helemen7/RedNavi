// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// MTLIndirectCommandBuffer, encoded by the CPU: each command keeps its calls, and executeCommandsInBuffer: makes them on the encoder. The runtime's own command buffers hold draws
// only, and these hold dispatches too. Not covered: commands that a shader encodes (the buffer has no gpuResourceID), a range that the GPU writes in the same command buffer, and a change to a command after
// the encoder that executes it has been given it (Metal reads the command when the GPU runs it, this reads it when it is executed).

#import "rt.h"

#define CALL(...) [calls addObject:^(id encoder) { __VA_ARGS__; }]
#define COMPUTE ((id<MTLComputeCommandEncoder>)encoder)
#define RENDER ((id<MTLRenderCommandEncoder>)encoder)

@protocol RNIndirectBarrier
- (void)memoryBarrierForIndirectCommands;
@end

@interface RNIndirectCommand : NSObject <MTLIndirectComputeCommand, MTLIndirectRenderCommand> {
@public
    NSMutableArray<void (^)(id)> *calls;
}
@end
@implementation RNIndirectCommand
- (instancetype)init {
    if ((self = [super init])) calls = [NSMutableArray new];
    return self;
}
- (void)reset { [calls removeAllObjects]; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){0}; }

// Both kinds.
- (void)setBarrier { CALL([(id<RNIndirectBarrier>)encoder memoryBarrierForIndirectCommands]); }
- (void)clearBarrier {}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i { CALL([RENDER setObjectThreadgroupMemoryLength:n atIndex:i]); }

// Compute.
- (void)setComputePipelineState:(id<MTLComputePipelineState>)s { CALL([COMPUTE setComputePipelineState:s]); }
- (void)setKernelBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { CALL([COMPUTE setBuffer:b offset:o atIndex:i]); }
- (void)setKernelBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i { [self setKernelBuffer:b offset:o atIndex:i]; }
- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i { CALL([COMPUTE setThreadgroupMemoryLength:n atIndex:i]); }
- (void)setStageInRegion:(MTLRegion)r { CALL([COMPUTE setStageInRegion:r]); }
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h { CALL([COMPUTE setImageblockWidth:w height:h]); }
- (void)concurrentDispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)t { CALL([COMPUTE dispatchThreadgroups:g threadsPerThreadgroup:t]); }
- (void)concurrentDispatchThreads:(MTLSize)g threadsPerThreadgroup:(MTLSize)t { CALL([COMPUTE dispatchThreads:g threadsPerThreadgroup:t]); }

// Render.
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)s { CALL([RENDER setRenderPipelineState:s]); }
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { CALL([RENDER setVertexBuffer:b offset:o atIndex:i]); }
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i { CALL([RENDER setVertexBuffer:b offset:o attributeStride:stride atIndex:i]); }
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { CALL([RENDER setFragmentBuffer:b offset:o atIndex:i]); }
- (void)setObjectBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { CALL([RENDER setObjectBuffer:b offset:o atIndex:i]); }
- (void)setMeshBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { CALL([RENDER setMeshBuffer:b offset:o atIndex:i]); }
- (void)setCullMode:(MTLCullMode)m { CALL([RENDER setCullMode:m]); }
- (void)setFrontFacingWinding:(MTLWinding)w { CALL([RENDER setFrontFacingWinding:w]); }
- (void)setTriangleFillMode:(MTLTriangleFillMode)m { CALL([RENDER setTriangleFillMode:m]); }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)s { CALL([RENDER setDepthStencilState:s]); }
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp { CALL([RENDER setDepthBias:bias slopeScale:slope clamp:clamp]); }
- (void)setDepthClipMode:(MTLDepthClipMode)m { CALL([RENDER setDepthClipMode:m]); }
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
    CALL([RENDER drawPrimitives:p vertexStart:s vertexCount:n instanceCount:i baseInstance:b]);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(id<MTLBuffer>)x indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)i
                   baseVertex:(NSInteger)v baseInstance:(NSUInteger)b {
    CALL([RENDER drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:x indexBufferOffset:o instanceCount:i baseVertex:v baseInstance:b]);
}
// The patch draws carry their factor buffer, which an encoder takes as state.
- (void)drawPatches:(NSUInteger)cp patchStart:(NSUInteger)s patchCount:(NSUInteger)n patchIndexBuffer:(id<MTLBuffer>)pi patchIndexBufferOffset:(NSUInteger)po instanceCount:(NSUInteger)i
       baseInstance:(NSUInteger)b tessellationFactorBuffer:(id<MTLBuffer>)f tessellationFactorBufferOffset:(NSUInteger)fo tessellationFactorBufferInstanceStride:(NSUInteger)fs {
    CALL([RENDER setTessellationFactorBuffer:f offset:fo instanceStride:fs];
         [RENDER drawPatches:cp patchStart:s patchCount:n patchIndexBuffer:pi patchIndexBufferOffset:po instanceCount:i baseInstance:b]);
}
- (void)drawIndexedPatches:(NSUInteger)cp patchStart:(NSUInteger)s patchCount:(NSUInteger)n patchIndexBuffer:(id<MTLBuffer>)pi patchIndexBufferOffset:(NSUInteger)po
    controlPointIndexBuffer:(id<MTLBuffer>)ci controlPointIndexBufferOffset:(NSUInteger)co instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b
   tessellationFactorBuffer:(id<MTLBuffer>)f tessellationFactorBufferOffset:(NSUInteger)fo tessellationFactorBufferInstanceStride:(NSUInteger)fs {
    CALL([RENDER setTessellationFactorBuffer:f offset:fo instanceStride:fs];
         [RENDER drawIndexedPatches:cp patchStart:s patchCount:n patchIndexBuffer:pi patchIndexBufferOffset:po controlPointIndexBuffer:ci controlPointIndexBufferOffset:co instanceCount:i baseInstance:b]);
}
@end

@interface RedNaviMTLIndirectCommandBuffer : NSObject <MTLIndirectCommandBuffer> {
@public
    id<MTLDevice> dev;
    NSMutableArray<RNIndirectCommand *> *commands;
}
@end
@implementation RedNaviMTLIndirectCommandBuffer
@synthesize label;
- (id<MTLDevice>)device { return dev; }
- (NSUInteger)size { return commands.count; }
- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)i { return i < commands.count ? commands[i] : nil; }
- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)i { return i < commands.count ? commands[i] : nil; }
- (void)resetWithRange:(NSRange)r {
    for (NSUInteger i = r.location; i < NSMaxRange(r) && i < commands.count; i++) [commands[i] reset];
}
- (MTLResourceID)gpuResourceID {
    rn_log("indirect command buffer: a shader cannot encode one here");
    return (MTLResourceID){0};
}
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

void rn_indirect_execute(id<MTLIndirectCommandBuffer> buffer, NSRange range, id encoder) {
    NSArray<RNIndirectCommand *> *commands = ((RedNaviMTLIndirectCommandBuffer *)buffer)->commands;
    if (range.location > commands.count || range.length > commands.count - range.location) { rn_log("executeCommandsInBuffer: past the buffer's %lu commands", (unsigned long)commands.count); return; }
    for (NSUInteger i = range.location; i < NSMaxRange(range); i++)
        for (void (^call)(id) in commands[i]->calls) call(encoder);
}

// The range is read from the buffer now, as the encoder is recorded: one that the GPU writes earlier in the same command buffer is not seen.
void rn_indirect_execute_range(id<MTLIndirectCommandBuffer> buffer, id<MTLBuffer> ranges, NSUInteger offset, id encoder) {
    const uint8_t *p = ranges.contents;
    MTLIndirectCommandBufferExecutionRange r;
    if (!p || offset > ranges.length || ranges.length - offset < sizeof r) { rn_log("executeCommandsInBuffer: a range that the CPU cannot read"); return; }
    memcpy(&r, p + offset, sizeof r);
    rn_indirect_execute(buffer, NSMakeRange(r.location, r.length), encoder);
}

// A blit's copy, made at once, as a command buffer has no way to change one later.
void rn_indirect_copy(id<MTLIndirectCommandBuffer> from, NSRange range, id<MTLIndirectCommandBuffer> to, NSUInteger at) {
    NSArray<RNIndirectCommand *> *a = ((RedNaviMTLIndirectCommandBuffer *)from)->commands, *b = ((RedNaviMTLIndirectCommandBuffer *)to)->commands;
    for (NSUInteger i = 0; i < range.length && range.location + i < a.count && at + i < b.count; i++) [b[at + i]->calls setArray:a[range.location + i]->calls];
}

void rn_indirect_install(Class k, Class sup) {
    id (^make)(id, NSUInteger) = ^id(id self, NSUInteger n) {
        RedNaviMTLIndirectCommandBuffer *b = [RedNaviMTLIndirectCommandBuffer new];
        b->dev = self;
        b->commands = [NSMutableArray arrayWithCapacity:n];
        for (NSUInteger i = 0; i < n; i++) [b->commands addObject:[RNIndirectCommand new]];
        return b;
    };
    for (NSString *s in @[@"newIndirectCommandBufferWithDescriptor:maxCommandCount:options:", @"newIndirectCommandBufferWithDescriptor:maxCount:options:"])
        rn_make(k, sup, s.UTF8String, "@40@0:8@16Q24Q32", ^uintptr_t(id self, id descriptor, NSUInteger n, NSUInteger options) { return GIVE(make(self, n)); });
}
