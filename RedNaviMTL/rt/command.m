// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#import "rt.h"
#include <stdatomic.h>
#import <os/lock.h>

#define REFUSE(call) do { if (!(call)) rn_refused(sel_getName(_cmd)); } while (0)
#define SIZE3(s) ((const uint32_t[3]){rn_u32((s).width), rn_u32((s).height), rn_u32((s).depth)})

@implementation RedNaviMTLFence { id<MTLDevice> dev; }
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d {
    if (!(self = [super init])) return nil;
    dev = d;
    f = rn_rt_fence_new(rn_rt());
    if (!f) rn_log("fence: %s", rn_rt_error());
    return f ? self : nil;
}
- (void)dealloc { rn_rt_fence_free(f); }
- (id<MTLDevice>)device { return dev; }
@end

#define TEX(x) ((x) ? ((RedNaviMTLTexture *)(x))->t : NULL)
#define SMP(x) ((x) ? ((RedNaviMTLSamplerState *)(x))->s : NULL)
#define BUF(x) (((RedNaviMTLBuffer *)(x))->b)

// -------------------------------------------------------------------------------------------------------------------------------------------------------- encoders
@implementation RedNaviMTLCommandEncoder
@synthesize label;
- (id<MTLDevice>)device { return cb.device; }
- (void)endEncoding {}
- (void)insertDebugSignpost:(NSString *)s {}
- (void)pushDebugGroup:(NSString *)s {}
- (void)popDebugGroup {}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
@end

@implementation RNSurfaceBinds
- (void)set:(id<MTLTexture>)x at:(NSUInteger)i {
    if (i >= 128) return;
    const BOOL written = x && ((RedNaviMTLTexture *)x)->surf && (x.usage & MTLTextureUsageShaderWrite);
    t[i] = written ? x : nil;
    mask[i / 64] = (mask[i / 64] & ~(1ull << (i % 64))) | (uint64_t)written << (i % 64);
}
@end
void rn_surface_use(RNSurfaceBinds *b, RedNaviMTLCommandBuffer *cb, RNWrites writes) {
    for (int w = 0; w < 2; w++) for (uint64_t m = b->mask[w] & writes.w[w]; m; m &= m - 1) [cb use:b->t[w * 64 + __builtin_ctzll(m)] write:YES];
}

@interface RedNaviMTLComputeCommandEncoder : RedNaviMTLCommandEncoder <MTLComputeCommandEncoder> {
@public
    rn_rt_compute_encoder *e;
    MTLDispatchType kind;
    __unsafe_unretained id<MTLComputePipelineState> pipeline;
    RNBound bound[RN_BOUND];
    RNSurfaceBinds *surfaces;
}
@end
@implementation RedNaviMTLComputeCommandEncoder
#define SURFACES if (rn_surface_writable(surfaces)) rn_surface_use(surfaces, cb, [(RedNaviMTLComputePipelineState *)pipeline textureWrites])
- (void)endEncoding { if (e) rn_rt_compute_end(e); e = NULL; }
- (void)dealloc { [self endEncoding]; }
- (MTLDispatchType)dispatchType { return kind; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)s { pipeline = s; [cb keep:s]; REFUSE(rn_rt_compute_set_pipeline(e, ((RedNaviMTLComputePipelineState *)s)->p)); }
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [cb keep:b]; rn_bind(bound, i, b, o); REFUSE(rn_rt_compute_set_buffer(e, b ? ((RedNaviMTLBuffer *)b)->b : NULL, b ? o : 0, rn_u32(i))); }
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { rn_bind_offset(bound, i, o); REFUSE(rn_rt_compute_set_buffer_offset(e, o, rn_u32(i))); }
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setBuffer:b[i] offset:o[i] atIndex:r.location + i];
}
- (void)setBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i { rn_bind(bound, i, nil, 0); REFUSE(rn_rt_compute_set_bytes(e, p, n, rn_u32(i))); }
- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i { REFUSE(rn_rt_compute_set_threadgroup_memory(e, rn_u32(n), rn_u32(i))); }
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {
    if ([r isKindOfClass:[RedNaviMTLTexture class]]) [cb use:(id<MTLTexture>)r write:(u & MTLResourceUsageWrite) != 0];
    else [cb keep:r];
    if ([r isKindOfClass:[RedNaviMTLBuffer class]]) REFUSE(rn_rt_compute_use_buffer(e, BUF(r), (uint32_t)u));
    else if ([r isKindOfClass:[RedNaviMTLTexture class]]) REFUSE(rn_rt_compute_use_texture(e, TEX(r), (uint32_t)u));
}
- (void)useHeap:(id<MTLHeap>)h { [cb keep:h]; REFUSE(rn_rt_compute_use_heap(e, ((RedNaviMTLHeap *)h)->h)); }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])h count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self useHeap:h[i]]; }
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i { [cb keep:t]; REFUSE(rn_rt_compute_set_table(e, t ? ((RedNaviMTLVisibleFunctionTable *)t)->t : NULL, rn_u32(i))); }
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])t withBufferRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setVisibleFunctionTable:t[i] atBufferIndex:r.location + i]; }
- (void)setTexture:(id<MTLTexture>)x atIndex:(NSUInteger)i {
    [cb use:x write:NO];
    if (!surfaces && x && ((RedNaviMTLTexture *)x)->surf) surfaces = [RNSurfaceBinds new];
    [surfaces set:x at:i];
    REFUSE(rn_rt_compute_set_texture(e, TEX(x), rn_u32(i)));
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])x withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setTexture:x[i] atIndex:r.location + i]; }
- (void)setSamplerState:(id<MTLSamplerState>)x atIndex:(NSUInteger)i { [cb keep:x]; REFUSE(rn_rt_compute_set_sampler(e, SMP(x), rn_u32(i))); }
- (void)setSamplerState:(id<MTLSamplerState>)x lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i { [cb keep:x]; REFUSE(rn_rt_compute_set_sampler_lod(e, SMP(x), lo, hi, rn_u32(i))); }
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])x withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setSamplerState:x[i] atIndex:r.location + i]; }
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])x lodMinClamps:(const float [])lo lodMaxClamps:(const float [])hi withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setSamplerState:x[i] lodMinClamp:lo[i] lodMaxClamp:hi[i] atIndex:r.location + i];
}
// The commands' pipelines and buffers are theirs: what the encoder had is bound again. (A slot that held setBytes: is not.)
- (void)restoreAfter:(void (NS_NOESCAPE ^)(void))execute {
    id<MTLComputePipelineState> was = pipeline;
    RNBound saved[RN_BOUND];
    memcpy(saved, bound, sizeof saved);
    execute();
    if (was) [self setComputePipelineState:was];
    for (NSUInteger i = 0; i < RN_BOUND; i++) if (saved[i].buffer) [self setBuffer:saved[i].buffer offset:saved[i].offset atIndex:i];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)b withRange:(NSRange)r { [self restoreAfter:^{ rn_indirect_execute(b, r, self); }]; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)b indirectBuffer:(id<MTLBuffer>)range indirectBufferOffset:(NSUInteger)o { [self restoreAfter:^{ rn_indirect_execute_range(b, range, o, self); }]; }
- (void)memoryBarrierForIndirectCommands { rn_rt_compute_barrier(e); }
- (void)updateFence:(id<MTLFence>)f { [cb keep:f]; REFUSE(rn_rt_compute_update_fence(e, ((RedNaviMTLFence *)f)->f)); }
- (void)waitForFence:(id<MTLFence>)f { [cb keep:f]; REFUSE(rn_rt_compute_wait_fence(e, ((RedNaviMTLFence *)f)->f)); }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n usage:(MTLResourceUsage)u { for (NSUInteger i = 0; i < n; i++) [self useResource:r[i] usage:u]; }
- (void)dispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)t { SURFACES; REFUSE(rn_rt_compute_dispatch_threadgroups(e, SIZE3(g), SIZE3(t))); }
- (void)dispatchThreads:(MTLSize)g threadsPerThreadgroup:(MTLSize)t { SURFACES; REFUSE(rn_rt_compute_dispatch_threads(e, SIZE3(g), SIZE3(t))); }
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o threadsPerThreadgroup:(MTLSize)t {
    SURFACES; [cb keep:b]; REFUSE(rn_rt_compute_dispatch_indirect(e, ((RedNaviMTLBuffer *)b)->b, o, SIZE3(t)));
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
    [cb keep:s]; [cb keep:d];
    REFUSE(rn_rt_blit_copy_buffer(e, ((RedNaviMTLBuffer *)s)->b, so, ((RedNaviMTLBuffer *)d)->b, o, n));
}
- (void)fillBuffer:(id<MTLBuffer>)b range:(NSRange)r value:(uint8_t)v { [cb keep:b]; REFUSE(rn_rt_blit_fill_buffer(e, ((RedNaviMTLBuffer *)b)->b, r.location, r.length, v)); }
- (void)synchronizeResource:(id<MTLResource>)r {
    [cb keep:r];
    if ([r isKindOfClass:[RedNaviMTLBuffer class]]) REFUSE(rn_rt_blit_synchronize_buffer(e, BUF(r)));
    else if ([r isKindOfClass:[RedNaviMTLTexture class]]) REFUSE(rn_rt_blit_synchronize_texture(e, TEX(r)));
}
- (void)synchronizeTexture:(id<MTLTexture>)x slice:(NSUInteger)slice level:(NSUInteger)level { [cb keep:x]; REFUSE(rn_rt_blit_synchronize_texture_level(e, TEX(x), rn_u32(slice), rn_u32(level))); }
#define PLACE(slice, level, o) (&(rn_rt_texture_place){rn_u32(slice), rn_u32(level), {rn_u32((o).x), rn_u32((o).y), rn_u32((o).z)}})
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)n toTexture:(id<MTLTexture>)d
        destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)o {
    [cb use:s write:NO]; [cb use:d write:YES];
    REFUSE(rn_rt_blit_copy_texture(e, TEX(s), PLACE(ss, sl, so), SIZE3(n), TEX(d), PLACE(ds, dl, o)));
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)ds
        destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)slices levelCount:(NSUInteger)levels {
    [cb use:s write:NO]; [cb use:d write:YES];
    REFUSE(rn_rt_blit_copy_texture_levels(e, TEX(s), rn_u32(ss), rn_u32(sl), TEX(d), rn_u32(ds), rn_u32(dl), rn_u32(slices), rn_u32(levels)));
}
- (void)copyFromTexture:(id<MTLTexture>)s toTexture:(id<MTLTexture>)d { [cb use:s write:NO]; [cb use:d write:YES]; REFUSE(rn_rt_blit_copy_texture_whole(e, TEX(s), TEX(d))); }
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)n
        toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)o options:(MTLBlitOption)options {
    [cb keep:s]; [cb use:d write:YES];
    REFUSE(rn_rt_blit_copy_buffer_to_texture(e, BUF(s), &(rn_rt_buffer_layout){so, bpr, bpi}, SIZE3(n), TEX(d), PLACE(ds, dl, o), rn_u32(options)));
}
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)n
        toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)o {
    [self copyFromBuffer:s sourceOffset:so sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:n toTexture:d destinationSlice:ds destinationLevel:dl destinationOrigin:o options:MTLBlitOptionNone];
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)n toBuffer:(id<MTLBuffer>)d
        destinationOffset:(NSUInteger)o destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi options:(MTLBlitOption)options {
    [cb use:s write:NO]; [cb keep:d];
    REFUSE(rn_rt_blit_copy_texture_to_buffer(e, TEX(s), PLACE(ss, sl, so), SIZE3(n), BUF(d), &(rn_rt_buffer_layout){o, bpr, bpi}, rn_u32(options)));
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)n toBuffer:(id<MTLBuffer>)d
        destinationOffset:(NSUInteger)o destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    [self copyFromTexture:s sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:n toBuffer:d destinationOffset:o destinationBytesPerRow:bpr destinationBytesPerImage:bpi options:MTLBlitOptionNone];
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)x { [cb keep:x]; REFUSE(rn_rt_blit_generate_mipmaps(e, TEX(x))); }
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)b withRange:(NSRange)r { [b resetWithRange:r]; }
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)from sourceRange:(NSRange)r destination:(id<MTLIndirectCommandBuffer>)to destinationIndex:(NSUInteger)i { rn_indirect_copy(from, r, to, i); }
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)b withRange:(NSRange)r {}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)x { [cb keep:x]; REFUSE(rn_rt_blit_optimize_contents(e, TEX(x), 0)); }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)x slice:(NSUInteger)s level:(NSUInteger)l { [cb keep:x]; REFUSE(rn_rt_blit_optimize_contents_level(e, TEX(x), 0, rn_u32(s), rn_u32(l))); }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)x { [cb keep:x]; REFUSE(rn_rt_blit_optimize_contents(e, TEX(x), 1)); }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)x slice:(NSUInteger)s level:(NSUInteger)l { [cb keep:x]; REFUSE(rn_rt_blit_optimize_contents_level(e, TEX(x), 1, rn_u32(s), rn_u32(l))); }
- (void)updateFence:(id<MTLFence>)f { [cb keep:f]; REFUSE(rn_rt_blit_update_fence(e, ((RedNaviMTLFence *)f)->f)); }
- (void)waitForFence:(id<MTLFence>)f { [cb keep:f]; REFUSE(rn_rt_blit_wait_fence(e, ((RedNaviMTLFence *)f)->f)); }
@end

// ------------------------------------------------------------------------------------------------------------------------------------------ command buffer and queue
typedef struct { size_t count, room; CFTypeRef objects[]; } RNKept;
static void rn_let_go(void *context) {
    RNKept *k = context;
    @autoreleasepool { for (size_t i = 0; k && i < k->count; i++) CFRelease(k->objects[i]); }
    free(k);
}
@implementation RedNaviMTLCommandBuffer {
    RedNaviMTLCommandQueue *queue;
    NSError *error;
    BOOL retained;
    NSMutableDictionary *user;
    uint64_t number;
    RNRecord *record;      // surfaces, handlers, presents and signals; made at the first of them
    __weak RNRecord *writer;      // of the last command buffer that stores surfaces, up to this one, on its queue
    RNKept *kept;          // what its encoders were given; the completion's once it is committed
    const void *seen[64];  // the last object kept in each place, by address: most calls name one that is kept already
    os_unfair_lock keeping;      // the encoders of a parallel pass are on their own threads
}
@synthesize label;
- (instancetype)initWithQueue:(RedNaviMTLCommandQueue *)q {
    if (!(self = [super init])) return nil;
    static _Atomic uint64_t numbers;
    queue = q; retained = YES; number = ++numbers;
    c = rn_rt_command_buffer_new(q->q);
    if (!c) rn_log("command buffer: %s", rn_rt_error());
    return c ? self : nil;
}
- (void)dealloc { rn_rt_command_buffer_free(c); rn_let_go(kept); }
- (void)keep:(id)x {
    if (!x || !retained) return;
    const void *key = (__bridge const void *)x;
    const size_t at = ((uintptr_t)key >> 4 ^ (uintptr_t)key >> 10) % 64;
    os_unfair_lock_lock(&keeping);
    if (seen[at] != key) {
        if (!kept || kept->count == kept->room) {
            const size_t room = kept ? kept->room * 2 : 32;
            RNKept *grown = realloc(kept, sizeof *kept + room * sizeof(CFTypeRef));
            if (!grown) abort();
            if (!kept) grown->count = 0;
            grown->room = room;
            kept = grown;
        }
        kept->objects[kept->count++] = CFBridgingRetain(x);
        seen[at] = key;
    }
    os_unfair_lock_unlock(&keeping);
}
// The runtime lets go of them once the work is done, whether or not anyone still has the command buffer.
- (void)handOver {
    if (kept && rn_rt_command_buffer_on_completed(c, rn_let_go, kept)) kept = NULL;
}
- (RNRecord *)record { @synchronized (self) { return record ?: (record = [RNRecord new]); } }
// A drawable is presented when the work is done, not when it is scheduled: nothing but the plug-in orders the window server's reading of its surface after the card's writing.
- (void)present:(id<MTLDrawable>)drawable with:(void (^)(id<MTLDrawable>))how {
    if (drawable) [[self record] present:^{ how(drawable); }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable { [self present:drawable with:^(id<MTLDrawable> d) { [d present]; }]; }
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time { [self present:drawable with:^(id<MTLDrawable> d) { [d presentAtTime:time]; }]; }
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    [self present:drawable with:^(id<MTLDrawable> d) { [d presentAfterMinimumDuration:duration]; }];
}
- (void)use:(id<MTLTexture>)t write:(BOOL)write {
    RNSurface *s = t ? ((RedNaviMTLTexture *)t)->surf : nil;
    [self keep:t];
    if (s) [[self record] use:s write:write];
    if (t) [((RedNaviMTLTexture *)t)->client refresh:number];
}
- (id<MTLDevice>)device { return queue.device; }
- (id<MTLCommandQueue>)commandQueue { return queue; }
- (BOOL)retainedReferences { return retained; }
- (void)unretained { retained = NO; }
- (NSMutableDictionary *)userDictionary { @synchronized (self) { return user ?: (user = [NSMutableDictionary new]); } }
- (id)rootCommandBuffer { return self; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (NSUInteger)protectionOptions { return 0; }
- (MTLCommandBufferStatus)status { return (MTLCommandBufferStatus)rn_rt_command_buffer_status(c); }
- (NSError *)error {
    @synchronized (self) {
        const int why = error ? 0 : rn_rt_command_buffer_error(c);
        // 2: the GPU hung and the kext dropped the work after rednavi_hang_ms, which is Metal's timeout.
        if (why) error = rn_rt_nserror(MTLCommandBufferErrorDomain, why == 2 ? MTLCommandBufferErrorTimeout : MTLCommandBufferErrorInternal, @"the command buffer failed");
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
- (void)enqueue {
    [[self record] enqueueOn:queue->q];
    REFUSE(rn_rt_command_buffer_enqueue(c));
}
// Private: AppleMetalOpenGLRenderer commits with it.
- (void)commitAndHold { [self commit]; }
- (void)commit {
    rn_gl_committed(self);
    rn_residency_use(self);
    [self handOver];
    if (!record) { REFUSE(rn_rt_command_buffer_commit(c)); @synchronized (queue) { writer = queue->writer; } return; }
    // RN_RT_TEST_FAIL (tools/rt_surface_test.m): a command buffer so labelled is treated as failed once it has run, which nothing but a broken card does otherwise.
    static int test = -1;
    if (test < 0) test = getenv("RN_RT_TEST_FAIL") != NULL;
    REFUSE([record commit:c queue:queue->q device:queue.device owner:self failForTest:test && [label isEqualToString:@"rn-test-fail"]]);
    @synchronized (queue) {
        if (record.storesSurfaces) queue->writer = record;
        writer = queue->writer;
    }
}
// "Scheduled" is when a program hands what the command buffer writes to others: Chromium gives the IOSurface to Core Animation then. The runtime can say it before the driver has the work,
// and WindowServer's reading would overtake the writing. So it is also waited for the submission of the last command buffer up to this one that stores surfaces.
- (void)waitUntilScheduled {
    REFUSE(rn_rt_command_buffer_wait_scheduled(c));
    [writer waitSubmitted];
}
- (void)waitUntilCompleted {
    REFUSE(rn_rt_command_buffer_wait_completed(c));
    [record finish];
}
// Private, and the compositor's: an answer of zero from the resolver would leave the buffer uncommitted.
- (void)commitAndWaitUntilSubmitted { [self commit]; [self waitUntilScheduled]; }
- (void)commitAndWaitUntilScheduled { [self commit]; [self waitUntilScheduled]; }
- (void)commitAndWaitUntilCompleted { [self commit]; [self waitUntilCompleted]; }
// The block has the command buffer, which keeps it alive until its last handler has run, as Metal's own does.
static void rn_handle(void *context) { ((void (^)(void))CFBridgingRelease(context))(); }
- (void)addHandler:(MTLCommandBufferHandler)block to:(int (*)(rn_rt_command_buffer *, rn_rt_handler, void *))add {
    void (^told)(void) = ^{ @autoreleasepool { block(self); } };
    void *context = (void *)CFBridgingRetain([told copy]);
    if (!add(c, rn_handle, context)) { CFRelease(context); rn_refused("adding a handler"); }
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    [self addHandler:^(id<MTLCommandBuffer> x) { [((RedNaviMTLCommandBuffer *)x)->record waitSubmitted]; block(x); } to:rn_rt_command_buffer_on_scheduled];
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block { [[self record] handler:^{ @autoreleasepool { block(self); } }]; }
- (void)encodeSignalEvent:(id<MTLEvent>)ev value:(uint64_t)v {
    RedNaviMTLSharedEvent *x = (RedNaviMTLSharedEvent *)ev;
    [self keep:x];
    [record storeIn:c];      // whoever waits for the event may read the surfaces
    REFUSE(rn_rt_command_buffer_signal(c, x->e, v));
    [[self record] after:^{ [x mirror:v]; }];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)ev value:(uint64_t)v {
    RedNaviMTLSharedEvent *x = (RedNaviMTLSharedEvent *)ev;
    [self keep:x];
    REFUSE(rn_rt_command_buffer_wait_event(c, x->e, v));
    [x pump:v seconds:10];
}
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
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d { return rn_render_encoder(self, d, NO); }
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d { return rn_render_encoder(self, d, YES); }
@end

@implementation RedNaviMTLCommandQueue {
    id<MTLDevice> dev;
    _Atomic NSUInteger gpuPriority;
    _Atomic NSUInteger bgPriority;
}
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d max:(NSUInteger)max {
    if (!(self = [super init])) return nil;
    dev = d;
    atomic_store_explicit(&gpuPriority, 2, memory_order_relaxed);
    atomic_store_explicit(&bgPriority, 2, memory_order_relaxed);
    // Room for the command buffers that load surfaces ahead of the application's own (surface.m), so that they never wait for one another.
    q = rn_rt_queue_new(rn_rt(), rn_u32((max ? max : 64) * 2 + 8));
    if (!q) rn_log("command queue: %s", rn_rt_error());
    return q ? self : nil;
}
- (void)dealloc { rn_rt_queue_free(q); }
- (id<MTLDevice>)device { return dev; }
- (id<MTLCommandBuffer>)commandBuffer { return [[RedNaviMTLCommandBuffer alloc] initWithQueue:self]; }
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {      // the runtime keeps its own objects all the same
    RedNaviMTLCommandBuffer *b = (RedNaviMTLCommandBuffer *)[self commandBuffer];
    [b unretained];
    return b;
}
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)d { return [self commandBuffer]; }
- (void)insertDebugCaptureBoundary {}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (NSUInteger)getGPUPriority { return atomic_load_explicit(&gpuPriority, memory_order_relaxed); }
- (BOOL)setGPUPriority:(NSUInteger)p { atomic_store_explicit(&gpuPriority, p, memory_order_relaxed); return YES; }
- (BOOL)setGPUPriority:(NSUInteger)p offset:(uint16_t)offset { (void)offset; return [self setGPUPriority:p]; }
- (NSUInteger)getBackgroundGPUPriority { return atomic_load_explicit(&bgPriority, memory_order_relaxed); }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p { atomic_store_explicit(&bgPriority, p, memory_order_relaxed); return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p offset:(uint16_t)offset { (void)offset; return [self setBackgroundGPUPriority:p]; }
@end
