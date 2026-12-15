// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Metal 3 indirect command buffers, compute commands: -newIndirectCommandBufferWithDescriptor:maxCommandCount:options: of the device, MTLIndirectComputeCommand, and
// -executeCommandsInBuffer:withRange: of the compute encoder. The design follows the ICB work of darrenintr's fork (credited in the README), written again for this plug-in's classes.
//
// How it works: the app (the CPU) fills the commands: each keeps the pipeline, the kernel buffers and the dispatch size it was given. Executing a range replays them on the encoder as the
// dispatches the app could have encoded itself: what a command does not set (the pipeline with inheritPipelineState, the buffers with inheritBuffers, textures and samplers always) is what
// the encoder holds at that moment, and the encoder's own state is the same after the call. Commands written by the GPU (a kernel with the ICB in an argument buffer) and render commands
// are not supported: the commands of a render ICB are not made.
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

@interface RedNaviMTLIndirectCommandBuffer : NSObject {
@public
    id<MTLDevice> dev_;
    NSMutableArray<RedNaviMTLIndirectComputeCommand *> *cmds_;
    BOOL inheritPipeline_, inheritBuffers_;
    NSString *label_;
}
@end

@implementation RedNaviMTLIndirectCommandBuffer
+ (void)load { Protocol *p = objc_getProtocol("MTLIndirectCommandBuffer"); if (p) class_addProtocol(self, p); }
+ (void)initialize { if (self == [RedNaviMTLIndirectCommandBuffer class]) rn_add_default_resolver(self); }
- (NSUInteger)size { return cmds_.count; }
- (id)indirectComputeCommandAtIndex:(NSUInteger)index { return index < cmds_.count ? cmds_[index] : nil; }
- (id)indirectRenderCommandAtIndex:(NSUInteger)index { (void)index; static int said; if (!said++) rn_log("indirect command buffer: render commands are not supported"); return nil; }
- (void)resetWithRange:(NSRange)range {
    for (NSUInteger i = range.location; i < range.location + range.length && i < cmds_.count; i++) [cmds_[i] clear];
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
- (NSUInteger)allocatedSize { return cmds_.count * 64; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { (void)token; return 0; }
@end

static id rn_new_indirect_command_buffer(id<MTLDevice> dev, id descriptor, NSUInteger maxCount) {
    if (!maxCount || maxCount > 16384) return nil;
    MTLIndirectCommandBufferDescriptor *d = descriptor;
    if (d.commandTypes & ~(MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads)) {
        rn_log("newIndirectCommandBufferWithDescriptor: command types 0x%lx are not supported (compute dispatches only)", (unsigned long)d.commandTypes);
        return nil;
    }
    RedNaviMTLIndirectCommandBuffer *b = [RedNaviMTLIndirectCommandBuffer new];
    b->dev_ = dev;
    b->inheritPipeline_ = d.inheritPipelineState;
    b->inheritBuffers_ = d.inheritBuffers;
    b->cmds_ = [NSMutableArray arrayWithCapacity:maxCount];
    for (NSUInteger i = 0; i < maxCount; i++) [b->cmds_ addObject:[RedNaviMTLIndirectComputeCommand new]];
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

static void rn_install_icb(Class k) {
    SEL s = sel_registerName("newIndirectCommandBufferWithDescriptor:maxCommandCount:options:");
    // a new... method returns an owned object: the block hands over a retained one, as the command queue methods do
    IMP imp = imp_implementationWithBlock(^uintptr_t(id self, id descriptor, NSUInteger maxCount, NSUInteger options) { (void)options; return (uintptr_t)CFBridgingRetain(rn_new_indirect_command_buffer((id<MTLDevice>)self, descriptor, maxCount)); });
    class_replaceMethod(k, s, imp, "@40@0:8@16Q24Q32");
}
