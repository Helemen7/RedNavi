// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Metal 3 indirect command buffers, compute and render commands: -newIndirectCommandBufferWithDescriptor:maxCommandCount:options: of the device, MTLIndirectComputeCommand,
// MTLIndirectRenderCommand, and -executeCommandsInBuffer:withRange: of the compute and the render encoder. The design follows the ICB work of darrenintr's fork (credited in the README), written again for this plug-in's classes.
//
// How it works: the app (the CPU) fills the commands: each keeps the pipeline, the kernel buffers and the dispatch size it was given. Executing a range replays them on the encoder as the
// dispatches the app could have encoded itself: what a command does not set (the pipeline with inheritPipelineState, the buffers with inheritBuffers, textures and samplers always) is what
// the encoder holds at that moment, and the encoder's own state is the same after the call. A render command is a draw (plain or indexed) with its own pipeline and vertex and fragment
// buffers; replaying it is the same as the app encoding the draw, so it inherits the viewport, scissor, culling, depth state and so on of the encoder (as with inherited state in
// Metal). Commands written by the GPU (a kernel with the ICB in an argument buffer), patch draws (tessellation) and mesh draws are not supported. A render ICB is only made with the
// file /Users/Shared/rednavi-render-icb (new in 2026-12, not run on the card yet); without it the device answers nil, as before, and an app falls back to its own draws.
//
// Included from compute.m after rn_mtl3_argbuf.inc.

@interface RedNaviMTLIndirectComputeCommand : NSObject {
@public
    BOOL valid_;
    RedNaviMTLComputePipelineState *pso_;
    RedNaviMTLBuffer *bufs_[RN_MTL_SLOTS];
    uint64_t offs_[RN_MTL_SLOTS];
    uint32_t tgLen_[RN_TG_SLOTS];
    BOOL byThreads_;                     // concurrentDispatchThreads: the size is the grid, not the number of groups
    MTLSize size_, tpt_;
}
@end

@implementation RedNaviMTLIndirectComputeCommand
+ (void)load { Protocol *p = objc_getProtocol("MTLIndirectComputeCommand"); if (p) class_addProtocol(self, p); }
+ (void)initialize { if (self == [RedNaviMTLIndirectComputeCommand class]) rn_add_default_resolver(self); }
- (void)clear { pso_ = nil; memset(bufs_, 0, sizeof(bufs_)); memset(offs_, 0, sizeof(offs_)); memset(tgLen_, 0, sizeof(tgLen_)); valid_ = NO; byThreads_ = NO; size_ = tpt_ = MTLSizeMake(0, 0, 0); }
- (void)reset { [self clear]; }
- (void)setComputePipelineState:(id)state { pso_ = state; }
- (void)setKernelBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!rn_slot_ok(index, "buffer")) return;
    bufs_[index] = buffer; offs_[index] = offset;
}
- (void)setKernelBuffer:(id)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index { (void)stride; [self setKernelBuffer:buffer offset:offset atIndex:index]; }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { if (index < RN_TG_SLOTS) tgLen_[index] = (uint32_t)length; }
- (void)concurrentDispatchThreadgroups:(MTLSize)tg threadsPerThreadgroup:(MTLSize)tpt { size_ = tg; tpt_ = tpt; byThreads_ = NO; valid_ = YES; }
- (void)concurrentDispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tpt { size_ = threads; tpt_ = tpt; byThreads_ = YES; valid_ = YES; }
- (void)setBarrier {}
- (void)clearBarrier {}
@end

@interface RedNaviMTLIndirectRenderCommand : NSObject {
@public
    BOOL valid_;
    RedNaviMTLRenderPipelineState *pso_;
    RedNaviMTLBuffer *bufs_[2][RN_MTL_SLOTS];        // vertex (0) and fragment (1) buffers the command set itself
    uint64_t offs_[2][RN_MTL_SLOTS];
    MTLPrimitiveType prim_;
    NSUInteger start_, count_, instances_, baseInstance_;
    BOOL indexed_;
    MTLIndexType indexType_;
    RedNaviMTLBuffer *indexBuf_;
    NSUInteger indexOffset_;
    NSInteger baseVertex_;
}
@end

@implementation RedNaviMTLIndirectRenderCommand
+ (void)load { Protocol *p = objc_getProtocol("MTLIndirectRenderCommand"); if (p) class_addProtocol(self, p); }
+ (void)initialize { if (self == [RedNaviMTLIndirectRenderCommand class]) rn_add_default_resolver(self); }
- (void)clear { pso_ = nil; indexBuf_ = nil; memset(bufs_, 0, sizeof(bufs_)); memset(offs_, 0, sizeof(offs_)); valid_ = indexed_ = NO; prim_ = MTLPrimitiveTypeTriangle; start_ = count_ = instances_ = baseInstance_ = indexOffset_ = 0; baseVertex_ = 0; }
- (void)reset { [self clear]; }
- (void)setRenderPipelineState:(id)state { pso_ = state; }
- (void)bind:(id)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(int)st {
    if (!rn_slot_ok(index, "buffer")) return;
    bufs_[st][index] = buffer; offs_[st][index] = offset;
}
- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index { [self bind:buffer offset:offset index:index stage:0]; }
- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index { (void)stride; [self bind:buffer offset:offset index:index stage:0]; }
- (void)setFragmentBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index { [self bind:buffer offset:offset index:index stage:1]; }
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base {
    prim_ = type; start_ = start; count_ = count; instances_ = instances; baseInstance_ = base; indexed_ = NO; indexBuf_ = nil; valid_ = YES;
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType indexBuffer:(id)indexBuffer indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)base {
    prim_ = type; count_ = count; instances_ = instances; baseInstance_ = base; baseVertex_ = baseVertex; start_ = 0;
    indexed_ = YES; indexType_ = indexType; indexBuf_ = indexBuffer; indexOffset_ = offset; valid_ = indexBuffer != nil;
}
// Tessellation and mesh shading are not in the render path at all (no patch pipelines): the command stays empty and is skipped when the range runs.
- (void)drawPatches:(NSUInteger)n patchStart:(NSUInteger)ps patchCount:(NSUInteger)pc patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi
tessellationFactorBuffer:(id)tf tessellationFactorBufferOffset:(NSUInteger)tfo tessellationFactorBufferInstanceStride:(NSUInteger)tfs {
    static int said; if (!said++) rn_log("render ICB: drawPatches is not supported (no tessellation)");
}
- (void)drawIndexedPatches:(NSUInteger)n patchStart:(NSUInteger)ps patchCount:(NSUInteger)pc patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio controlPointIndexBuffer:(id)cib controlPointIndexBufferOffset:(NSUInteger)cio
instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi tessellationFactorBuffer:(id)tf tessellationFactorBufferOffset:(NSUInteger)tfo tessellationFactorBufferInstanceStride:(NSUInteger)tfs {
    static int said; if (!said++) rn_log("render ICB: drawIndexedPatches is not supported (no tessellation)");
}
- (void)drawMeshThreadgroups:(MTLSize)tg threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m { static int said; if (!said++) rn_log("render ICB: mesh draws are not supported"); }
- (void)drawMeshThreads:(MTLSize)t threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m { static int said; if (!said++) rn_log("render ICB: mesh draws are not supported"); }
- (void)setBarrier {}                                // the draws of a pass run in order
- (void)clearBarrier {}
@end

@interface RedNaviMTLIndirectCommandBuffer : NSObject {
@public
    id<MTLDevice> dev_;
    NSMutableArray<RedNaviMTLIndirectComputeCommand *> *cmds_;      // a compute ICB
    NSMutableArray<RedNaviMTLIndirectRenderCommand *> *rcmds_;      // a render ICB (one of the two arrays is empty)
    BOOL inheritPipeline_, inheritBuffers_;
    NSString *label_;
}
@end

@implementation RedNaviMTLIndirectCommandBuffer
+ (void)load { Protocol *p = objc_getProtocol("MTLIndirectCommandBuffer"); if (p) class_addProtocol(self, p); }
+ (void)initialize { if (self == [RedNaviMTLIndirectCommandBuffer class]) rn_add_default_resolver(self); }
- (NSUInteger)size { return cmds_.count + rcmds_.count; }
- (id)indirectComputeCommandAtIndex:(NSUInteger)index { return index < cmds_.count ? cmds_[index] : nil; }
- (id)indirectRenderCommandAtIndex:(NSUInteger)index { return index < rcmds_.count ? rcmds_[index] : nil; }
- (void)resetWithRange:(NSRange)range {
    for (NSUInteger i = range.location; i < range.location + range.length && i < cmds_.count; i++) [cmds_[i] clear];
    for (NSUInteger i = range.location; i < range.location + range.length && i < rcmds_.count; i++) [rcmds_[i] clear];
}
- (MTLResourceID)gpuResourceID { MTLResourceID r = {0}; return r; }
- (id<MTLDevice>)device { return dev_; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModePrivate; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return (cmds_.count + rcmds_.count) * 64; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { (void)token; return 0; }
@end

static BOOL rn_render_icb_enabled(void) {
    static int on = -1;
    if (on < 0) on = access("/Users/Shared/rednavi-render-icb", F_OK) == 0;
    return on;
}

static id rn_new_indirect_command_buffer(id<MTLDevice> dev, id descriptor, NSUInteger maxCount) {
    if (!maxCount || maxCount > 16384) return nil;
    MTLIndirectCommandBufferDescriptor *d = descriptor;
    const MTLIndirectCommandType compute = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
    const MTLIndirectCommandType draws = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
    const MTLIndirectCommandType other = (MTLIndirectCommandType)(MTLIndirectCommandTypeDrawPatches | MTLIndirectCommandTypeDrawIndexedPatches | (1u << 7) | (1u << 8));  // patches and mesh draws
    const BOOL isCompute = (d.commandTypes & compute) != 0, isRender = (d.commandTypes & (draws | other)) != 0;
    if (!d.commandTypes || (d.commandTypes & ~(compute | draws | other)) || isCompute == isRender) {
        rn_log("newIndirectCommandBufferWithDescriptor: command types 0x%lx are not supported (compute dispatches or draws, not both)", (unsigned long)d.commandTypes);
        return nil;
    }
    if (isRender && !(d.commandTypes & draws)) {
        rn_log("newIndirectCommandBufferWithDescriptor: a render ICB with only patch or mesh draws is not supported");
        return nil;
    }
    if (isRender && !rn_render_icb_enabled()) {
        static int said; if (!said++) rn_log("newIndirectCommandBufferWithDescriptor: render ICBs are off (create /Users/Shared/rednavi-render-icb)");
        return nil;
    }
    RedNaviMTLIndirectCommandBuffer *b = [RedNaviMTLIndirectCommandBuffer new];
    b->dev_ = dev;
    b->inheritPipeline_ = d.inheritPipelineState;
    b->inheritBuffers_ = d.inheritBuffers;
    b->cmds_ = [NSMutableArray arrayWithCapacity:isCompute ? maxCount : 0];
    b->rcmds_ = [NSMutableArray arrayWithCapacity:isRender ? maxCount : 0];
    for (NSUInteger i = 0; i < maxCount; i++) {
        if (isCompute) [b->cmds_ addObject:[RedNaviMTLIndirectComputeCommand new]];
        else [b->rcmds_ addObject:[RedNaviMTLIndirectRenderCommand new]];
    }
    return b;
}

@interface RedNaviMTLComputeCommandEncoder (RedNaviICB)
- (void)executeCommandsInBuffer:(id)icb withRange:(NSRange)range;
- (void)executeCommandsInBuffer:(id)icb indirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)offset;
@end

@implementation RedNaviMTLComputeCommandEncoder (RedNaviICB)
- (void)executeCommandsInBuffer:(id)icb withRange:(NSRange)range {
    if (![icb isKindOfClass:[RedNaviMTLIndirectCommandBuffer class]]) return;
    RedNaviMTLIndirectCommandBuffer *b = icb;
    // the encoder's state, put back at the end
    RedNaviMTLComputePipelineState *savedPso = pso;
    RedNaviMTLBuffer *savedBufs[RN_MTL_SLOTS]; uint64_t savedOffs[RN_MTL_SLOTS]; NSData *savedBytes[RN_MTL_SLOTS]; uint32_t savedTg[RN_TG_SLOTS];
    for (unsigned i = 0; i < RN_MTL_SLOTS; i++) { savedBufs[i] = bufs[i]; savedOffs[i] = offs[i]; savedBytes[i] = bytesAt[i]; }
    memcpy(savedTg, tgLen, sizeof(tgLen));
    for (NSUInteger i = range.location; i < range.location + range.length && i < b->cmds_.count; i++) {
        RedNaviMTLIndirectComputeCommand *c = b->cmds_[i];
        if (!c->valid_) continue;
        if (c->pso_) pso = c->pso_;                // a command without one runs with the encoder's (inheritPipelineState)
        for (unsigned s = 0; s < RN_MTL_SLOTS; s++) if (c->bufs_[s]) { bufs[s] = c->bufs_[s]; offs[s] = c->offs_[s]; bytesAt[s] = nil; }
        for (unsigned s = 0; s < RN_TG_SLOTS; s++) if (c->tgLen_[s]) tgLen[s] = c->tgLen_[s];
        if (c->byThreads_) [self dispatchThreads:c->size_ threadsPerThreadgroup:c->tpt_];
        else [self dispatchThreadgroups:c->size_ threadsPerThreadgroup:c->tpt_];
        pso = savedPso;
        for (unsigned s = 0; s < RN_MTL_SLOTS; s++) { bufs[s] = savedBufs[s]; offs[s] = savedOffs[s]; bytesAt[s] = savedBytes[s]; }
        memcpy(tgLen, savedTg, sizeof(tgLen));
    }
}
// The range is read from the buffer now, as the encoder is recorded: a buffer that an earlier pass of the same command buffer writes is not seen (the commands run when the command buffer commits).
- (void)executeCommandsInBuffer:(id)icb indirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)offset {
    RedNaviMTLBuffer *rb = buffer;
    if (![rb isKindOfClass:[RedNaviMTLBuffer class]] || offset + 8 > rb.length || !rb.contents) return;
    const uint32_t *r = (const uint32_t *)((const uint8_t *)rb.contents + offset);
    [self executeCommandsInBuffer:icb withRange:NSMakeRange(r[0], r[1])];
}
@end

@interface RedNaviMTLRenderCommandEncoder (RedNaviICB)
- (void)executeCommandsInBuffer:(id)icb withRange:(NSRange)range;
- (void)executeCommandsInBuffer:(id)icb indirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)offset;
@end

@implementation RedNaviMTLRenderCommandEncoder (RedNaviICB)
- (void)executeCommandsInBuffer:(id)icb withRange:(NSRange)range {
    if (![icb isKindOfClass:[RedNaviMTLIndirectCommandBuffer class]]) return;
    RedNaviMTLIndirectCommandBuffer *b = icb;
    RedNaviMTLRenderPipelineState *savedPso = pso;
    RedNaviMTLBuffer *savedBufs[2][RN_MTL_SLOTS]; uint64_t savedOffs[2][RN_MTL_SLOTS]; NSData *savedBytes[2][RN_MTL_SLOTS];
    for (unsigned st = 0; st < 2; st++) for (unsigned i = 0; i < RN_MTL_SLOTS; i++) { savedBufs[st][i] = bufs[st][i]; savedOffs[st][i] = offs[st][i]; savedBytes[st][i] = bytesAt[st][i]; }
    for (NSUInteger i = range.location; i < range.location + range.length && i < b->rcmds_.count; i++) {
        RedNaviMTLIndirectRenderCommand *c = b->rcmds_[i];
        if (!c->valid_) continue;
        if (c->pso_) pso = c->pso_;                // a command without one draws with the encoder's (inheritPipelineState)
        for (unsigned st = 0; st < 2; st++) for (unsigned s = 0; s < RN_MTL_SLOTS; s++) if (c->bufs_[st][s]) { bufs[st][s] = c->bufs_[st][s]; offs[st][s] = c->offs_[st][s]; bytesAt[st][s] = nil; }
        if (c->indexed_) [self drawIndexedPrimitives:c->prim_ indexCount:c->count_ indexType:c->indexType_ indexBuffer:(id<MTLBuffer>)c->indexBuf_ indexBufferOffset:c->indexOffset_
                                       instanceCount:c->instances_ baseVertex:c->baseVertex_ baseInstance:c->baseInstance_];
        else [self drawPrimitives:c->prim_ vertexStart:c->start_ vertexCount:c->count_ instanceCount:c->instances_ baseInstance:c->baseInstance_];
        pso = savedPso;
        for (unsigned st = 0; st < 2; st++) for (unsigned s = 0; s < RN_MTL_SLOTS; s++) { bufs[st][s] = savedBufs[st][s]; offs[st][s] = savedOffs[st][s]; bytesAt[st][s] = savedBytes[st][s]; }
    }
}
// As for the compute encoder: the range is read when the encoder is recorded.
- (void)executeCommandsInBuffer:(id)icb indirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)offset {
    RedNaviMTLBuffer *rb = buffer;
    if (![rb isKindOfClass:[RedNaviMTLBuffer class]] || offset + 8 > rb.length || !rb.contents) return;
    const uint32_t *r = (const uint32_t *)((const uint8_t *)rb.contents + offset);
    [self executeCommandsInBuffer:icb withRange:NSMakeRange(r[0], r[1])];
}
@end

// Blit encoder: reset, copy and optimise ranges of an ICB (the commands are CPU state here, so optimising is nothing to do).
@interface RedNaviMTLBlitCommandEncoder (RedNaviICB)
- (void)resetCommandsInBuffer:(id)icb withRange:(NSRange)range;
- (void)copyIndirectCommandBuffer:(id)src sourceRange:(NSRange)range destination:(id)dst destinationIndex:(NSUInteger)index;
- (void)optimizeIndirectCommandBuffer:(id)icb withRange:(NSRange)range;
@end

@implementation RedNaviMTLBlitCommandEncoder (RedNaviICB)
- (void)resetCommandsInBuffer:(id)icb withRange:(NSRange)range {
    if ([icb isKindOfClass:[RedNaviMTLIndirectCommandBuffer class]]) [(RedNaviMTLIndirectCommandBuffer *)icb resetWithRange:range];
}
- (void)copyIndirectCommandBuffer:(id)src sourceRange:(NSRange)range destination:(id)dst destinationIndex:(NSUInteger)index {
    if (![src isKindOfClass:[RedNaviMTLIndirectCommandBuffer class]] || ![dst isKindOfClass:[RedNaviMTLIndirectCommandBuffer class]]) return;
    RedNaviMTLIndirectCommandBuffer *a = src, *b = dst;
    for (NSUInteger i = 0; i < range.length; i++) {
        const NSUInteger from = range.location + i, to = index + i;
        if (from < a->cmds_.count && to < b->cmds_.count) {
            RedNaviMTLIndirectComputeCommand *x = a->cmds_[from], *y = b->cmds_[to];
            [y clear]; y->valid_ = x->valid_; y->pso_ = x->pso_; y->byThreads_ = x->byThreads_; y->size_ = x->size_; y->tpt_ = x->tpt_;
            memcpy((void *)y->bufs_, (const void *)x->bufs_, sizeof(x->bufs_)); memcpy(y->offs_, x->offs_, sizeof(x->offs_)); memcpy(y->tgLen_, x->tgLen_, sizeof(x->tgLen_));
        }
        if (from < a->rcmds_.count && to < b->rcmds_.count) {
            RedNaviMTLIndirectRenderCommand *x = a->rcmds_[from], *y = b->rcmds_[to];
            [y clear];
            y->valid_ = x->valid_; y->pso_ = x->pso_; y->prim_ = x->prim_; y->start_ = x->start_; y->count_ = x->count_; y->instances_ = x->instances_; y->baseInstance_ = x->baseInstance_;
            y->indexed_ = x->indexed_; y->indexType_ = x->indexType_; y->indexBuf_ = x->indexBuf_; y->indexOffset_ = x->indexOffset_; y->baseVertex_ = x->baseVertex_;
            memcpy((void *)y->bufs_, (const void *)x->bufs_, sizeof(x->bufs_)); memcpy(y->offs_, x->offs_, sizeof(x->offs_));
        }
    }
}
- (void)optimizeIndirectCommandBuffer:(id)icb withRange:(NSRange)range { (void)icb; (void)range; }
@end

static void rn_install_icb(Class k) {
    SEL s = sel_registerName("newIndirectCommandBufferWithDescriptor:maxCommandCount:options:");
    // a new... method returns an owned object: the block hands over a retained one, as the command queue methods do
    IMP imp = imp_implementationWithBlock(^uintptr_t(id self, id descriptor, NSUInteger maxCount, NSUInteger options) { (void)options; return (uintptr_t)CFBridgingRetain(rn_new_indirect_command_buffer((id<MTLDevice>)self, descriptor, maxCount)); });
    class_replaceMethod(k, s, imp, "@40@0:8@16Q24Q32");
}
