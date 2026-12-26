// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#import "rt.h"

#define REFUSE(call) do { if (!(call)) rn_refused(sel_getName(_cmd)); } while (0)
#define SIZE3(s) ((const uint32_t[3]){rn_u32((s).width), rn_u32((s).height), rn_u32((s).depth)})

// ---------------------------------------------------------------------------------------------------------------------------------------------------------- events
@implementation RedNaviMTLSharedEvent { id<MTLDevice> dev; }
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d {
    if (!(self = [super init])) return nil;
    dev = d;
    e = rn_rt_event_new(rn_rt());
    if (!e) rn_log("shared event: %s", rn_rt_error());
    return e ? self : nil;
}
- (void)dealloc { rn_rt_event_free(e); }
- (id<MTLDevice>)device { return dev; }
- (uint64_t)signaledValue { return rn_rt_event_value(e); }
- (void)setSignaledValue:(uint64_t)v { rn_rt_event_set(e, v); }
- (BOOL)waitUntilSignaledValue:(uint64_t)v timeoutMS:(uint64_t)ms { return rn_rt_event_wait(e, v, ms) == 1; }
static void rn_notified(void *context, uint64_t value) { ((void (^)(uint64_t))CFBridgingRelease(context))(value); }
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
    // The block has the event, and so keeps it: a listener stays registered however its owner drops the event.
    void (^told)(uint64_t) = ^(uint64_t v) { dispatch_async(listener.dispatchQueue, ^{ block(self, v); }); };
    void *context = (void *)CFBridgingRetain([told copy]);
    if (!rn_rt_event_notify(e, value, rn_notified, context)) { CFRelease(context); rn_refused("notifyListener"); }
}
- (MTLSharedEventHandle *)newSharedEventHandle { rn_log("newSharedEventHandle: not written yet"); return nil; }
@end

// -------------------------------------------------------------------------------------------------------------------------------------------------------- encoders
@interface RedNaviMTLCommandEncoder : NSObject <MTLCommandEncoder> {
@public
    RedNaviMTLCommandBuffer *cb;
}
@end
@implementation RedNaviMTLCommandEncoder
@synthesize label;
- (id<MTLDevice>)device { return cb.device; }
- (void)endEncoding {}
- (void)insertDebugSignpost:(NSString *)s {}
- (void)pushDebugGroup:(NSString *)s {}
- (void)popDebugGroup {}
@end

@interface RedNaviMTLComputeCommandEncoder : RedNaviMTLCommandEncoder <MTLComputeCommandEncoder> {
@public
    rn_rt_compute_encoder *e;
    MTLDispatchType kind;
}
@end
@implementation RedNaviMTLComputeCommandEncoder
- (void)endEncoding { if (e) rn_rt_compute_end(e); e = NULL; }
- (void)dealloc { [self endEncoding]; }
- (MTLDispatchType)dispatchType { return kind; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)s { REFUSE(rn_rt_compute_set_pipeline(e, ((RedNaviMTLComputePipelineState *)s)->p)); }
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { REFUSE(rn_rt_compute_set_buffer(e, b ? ((RedNaviMTLBuffer *)b)->b : NULL, b ? o : 0, rn_u32(i))); }
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { REFUSE(rn_rt_compute_set_buffer_offset(e, o, rn_u32(i))); }
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setBuffer:b[i] offset:o[i] atIndex:r.location + i];
}
- (void)setBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i { REFUSE(rn_rt_compute_set_bytes(e, p, n, rn_u32(i))); }
- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i { REFUSE(rn_rt_compute_set_threadgroup_memory(e, rn_u32(n), rn_u32(i))); }
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {
    if ([r isKindOfClass:[RedNaviMTLBuffer class]]) REFUSE(rn_rt_compute_use_buffer(e, ((RedNaviMTLBuffer *)r)->b, (uint32_t)u));
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n usage:(MTLResourceUsage)u { for (NSUInteger i = 0; i < n; i++) [self useResource:r[i] usage:u]; }
- (void)dispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)t { REFUSE(rn_rt_compute_dispatch_threadgroups(e, SIZE3(g), SIZE3(t))); }
- (void)dispatchThreads:(MTLSize)g threadsPerThreadgroup:(MTLSize)t { REFUSE(rn_rt_compute_dispatch_threads(e, SIZE3(g), SIZE3(t))); }
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o threadsPerThreadgroup:(MTLSize)t {
    REFUSE(rn_rt_compute_dispatch_indirect(e, ((RedNaviMTLBuffer *)b)->b, o, SIZE3(t)));
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { rn_rt_compute_barrier(e); }
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n { rn_rt_compute_barrier(e); }
@end

@interface RedNaviMTLBlitCommandEncoder : RedNaviMTLCommandEncoder <MTLBlitCommandEncoder> {
@public
    rn_rt_blit_encoder *e;
}
@end
@implementation RedNaviMTLBlitCommandEncoder
- (void)endEncoding { if (e) rn_rt_blit_end(e); e = NULL; }
- (void)dealloc { [self endEncoding]; }
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)o size:(NSUInteger)n {
    REFUSE(rn_rt_blit_copy_buffer(e, ((RedNaviMTLBuffer *)s)->b, so, ((RedNaviMTLBuffer *)d)->b, o, n));
}
- (void)fillBuffer:(id<MTLBuffer>)b range:(NSRange)r value:(uint8_t)v { REFUSE(rn_rt_blit_fill_buffer(e, ((RedNaviMTLBuffer *)b)->b, r.location, r.length, v)); }
- (void)synchronizeResource:(id<MTLResource>)r { if ([r isKindOfClass:[RedNaviMTLBuffer class]]) REFUSE(rn_rt_blit_synchronize_buffer(e, ((RedNaviMTLBuffer *)r)->b)); }
@end

// ------------------------------------------------------------------------------------------------------------------------------------------ command buffer and queue
@implementation RedNaviMTLCommandBuffer {
    RedNaviMTLCommandQueue *queue;
    NSError *error;
    BOOL retained;
    NSMutableDictionary *user;
}
@synthesize label;
- (instancetype)initWithQueue:(RedNaviMTLCommandQueue *)q {
    if (!(self = [super init])) return nil;
    queue = q; retained = YES;
    c = rn_rt_command_buffer_new(q->q);
    if (!c) rn_log("command buffer: %s", rn_rt_error());
    return c ? self : nil;
}
- (void)dealloc { rn_rt_command_buffer_free(c); }
- (id<MTLDevice>)device { return queue.device; }
- (id<MTLCommandQueue>)commandQueue { return queue; }
- (BOOL)retainedReferences { return retained; }
- (NSMutableDictionary *)userDictionary { @synchronized (self) { return user ?: (user = [NSMutableDictionary new]); } }
- (id)rootCommandBuffer { return self; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (MTLCommandBufferStatus)status { return (MTLCommandBufferStatus)rn_rt_command_buffer_status(c); }
- (NSError *)error {
    @synchronized (self) {
        if (!error && rn_rt_command_buffer_error(c)) error = rn_rt_nserror(MTLCommandBufferErrorDomain, MTLCommandBufferErrorInternal, @"the command buffer failed");
        return error;
    }
}
- (MTLCommandBufferErrorOption)errorOptions { return MTLCommandBufferErrorOptionNone; }
- (id<MTLLogContainer>)logs { return nil; }
- (void)times:(uint64_t [4])t { rn_rt_command_buffer_times(c, &t[0], &t[1], &t[2], &t[3]); }
- (CFTimeInterval)kernelStartTime { uint64_t t[4]; [self times:t]; return t[0] * 1e-9; }
- (CFTimeInterval)kernelEndTime { uint64_t t[4]; [self times:t]; return t[1] * 1e-9; }
- (CFTimeInterval)GPUStartTime { uint64_t t[4]; [self times:t]; return t[2] * 1e-9; }
- (CFTimeInterval)GPUEndTime { uint64_t t[4]; [self times:t]; return t[3] * 1e-9; }
- (void)enqueue { REFUSE(rn_rt_command_buffer_enqueue(c)); }
- (void)commit { REFUSE(rn_rt_command_buffer_commit(c)); }
- (void)waitUntilScheduled { REFUSE(rn_rt_command_buffer_wait_scheduled(c)); }
- (void)waitUntilCompleted { REFUSE(rn_rt_command_buffer_wait_completed(c)); }
// The block has the command buffer, which keeps it alive until its last handler has run, as Metal's own does.
static void rn_handle(void *context) { ((void (^)(void))CFBridgingRelease(context))(); }
- (void)addHandler:(MTLCommandBufferHandler)block to:(int (*)(rn_rt_command_buffer *, rn_rt_handler, void *))add {
    void (^told)(void) = ^{ @autoreleasepool { block(self); } };
    void *context = (void *)CFBridgingRetain([told copy]);
    if (!add(c, rn_handle, context)) { CFRelease(context); rn_refused("adding a handler"); }
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)block { [self addHandler:block to:rn_rt_command_buffer_on_scheduled]; }
- (void)addCompletedHandler:(MTLCommandBufferHandler)block { [self addHandler:block to:rn_rt_command_buffer_on_completed]; }
- (void)encodeSignalEvent:(id<MTLEvent>)ev value:(uint64_t)v { REFUSE(rn_rt_command_buffer_signal(c, ((RedNaviMTLSharedEvent *)ev)->e, v)); }
- (void)encodeWaitForEvent:(id<MTLEvent>)ev value:(uint64_t)v { REFUSE(rn_rt_command_buffer_wait_event(c, ((RedNaviMTLSharedEvent *)ev)->e, v)); }
- (void)pushDebugGroup:(NSString *)s {}
- (void)popDebugGroup {}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)t {
    RedNaviMTLComputeCommandEncoder *x = [RedNaviMTLComputeCommandEncoder new];
    x->cb = self; x->kind = t;
    x->e = rn_rt_compute_begin(c, t == MTLDispatchTypeConcurrent);
    if (!x->e) { rn_refused("computeCommandEncoder"); return nil; }
    return x;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder { return [self computeCommandEncoderWithDispatchType:MTLDispatchTypeSerial]; }
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)d { return [self computeCommandEncoderWithDispatchType:d.dispatchType]; }
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    RedNaviMTLBlitCommandEncoder *x = [RedNaviMTLBlitCommandEncoder new];
    x->cb = self;
    x->e = rn_rt_blit_begin(c);
    if (!x->e) { rn_refused("blitCommandEncoder"); return nil; }
    return x;
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)d { return [self blitCommandEncoder]; }
@end

@implementation RedNaviMTLCommandQueue { id<MTLDevice> dev; }
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d max:(NSUInteger)max {
    if (!(self = [super init])) return nil;
    dev = d;
    q = rn_rt_queue_new(rn_rt(), rn_u32(max));
    if (!q) rn_log("command queue: %s", rn_rt_error());
    return q ? self : nil;
}
- (void)dealloc { rn_rt_queue_free(q); }
- (id<MTLDevice>)device { return dev; }
- (id<MTLCommandBuffer>)commandBuffer { return [[RedNaviMTLCommandBuffer alloc] initWithQueue:self]; }
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }      // references are kept all the same: safe, and what the runtime does
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)d { return [self commandBuffer]; }
- (void)insertDebugCaptureBoundary {}
@end
