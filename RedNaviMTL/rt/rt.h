// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// The plug-in's Metal objects over steelbrain's metal2vulkan-runtime, which does Metal's work on Vulkan: hazards, encoders, pipelines, the translation of AIR. Its C interface, rn_m2rt.h,
// is in the translator's repository (rn-m2rt/); the library is loaded from the bundle's vk folder. This folder replaces compute.m, rn_vk.c and rn_air.c: plugin.m is the same for both.
#pragma once
#pragma clang diagnostic ignored "-Wunguarded-availability-new"   // protocol methods newer than the deployment target are answered when Metal asks
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wincomplete-implementation"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#include "rn_m2rt.h"

extern void rn_log(const char *fmt, ...);
extern int rn_diag;

BOOL rn_gate(void);                       // whether this process gets the plug-in
rn_rt_device *rn_rt(void);                // the process's one runtime device, or null
void rn_caps_install(Class k, Class sup);
NSError *rn_rt_nserror(NSErrorDomain domain, NSInteger code, NSString *what);     // `what` and the reason of this thread's last failure
uint32_t rn_u32(NSUInteger v);            // saturates: the runtime then refuses the value, where a cut one would pass
void rn_refused(const char *what);
void rn_on_big_stack(void (NS_NOESCAPE ^work)(void));
BOOL rn_supports_restart_index(void);
BOOL rn_supports_sample_count(NSUInteger count);
extern _Atomic uint64_t rn_allocated;     // currentAllocatedSize: the bytes of the live buffers, textures and heaps that were made on the device (resource.m)        // an encoder call the runtime refused: Metal has no error to answer, so it is logged, once per place and reason
// Installs a method on the device class. Each block returns what its selector's "new" says, retained, as an integer: ARC would not give it away.
void rn_make(Class k, Class sup, const char *name, const char *enc, id block);
#define GIVE(object) ((uintptr_t)CFBridgingRetain(object))
void rn_texture_install(Class k, Class sup);
void rn_resolver_install(void);          // answers, and logs, the selectors no class implements (resolver.m)
const char *rn_driver_path(void);        // the Vulkan driver the runtime loaded, or null for the system's
void rn_sampler_install(Class k, Class sup);
void rn_heap_install(Class k, Class sup);
void rn_render_install(Class k, Class sup);
void rn_argument_install(Class k, Class sup);
void rn_stitch_install(Class k, Class sup);
void rn_indirect_install(Class k, Class sup);
void rn_residency_install(Class k, Class sup);
void rn_archive_install(Class k, Class sup);
// ---- binary archives (archive.m): the digest a pipeline is known by, and whether one that must come from an archive (MTLPipelineOptionFailOnBinaryArchiveMiss) is in none of `archives`.
NSData *rn_compute_key(const rn_rt_function *f, const rn_rt_compute_options *o);
NSData *rn_render_key(const rn_rt_render_desc *d);
BOOL rn_archive_missed(NSUInteger options, NSArray *archives, NSData *(^key)(void), NSError *__strong *error);
NSData *rn_gl_bitcode(NSData *request, NSData *state);      // gl.m
NSString *rn_gl_name(MTLFunctionType stage, MTLBindingType kind, NSUInteger index);      // gl.m: an argument of an OpenGL function
BOOL rn_stitching_signature(const rn_rt_library *l, uint32_t i, id __strong *result, NSArray *__strong *arguments);      // reflect.m: a [[stitchable]] function's private returnType and arguments
void rn_gl_committed(id<MTLCommandBuffer> c);
BOOL rn_gl_idle(void);                 // none of the command buffers committed since is still running
void rn_gl_wait(void);
void rn_gl_reads_surfaces(void);       // with every texture over a surface: once OpenGL is loaded, its own reads of a surface wait for the card
// What an encoder has bound, which executing an indirect command buffer leaves as it was. The command buffer keeps the buffers.
typedef struct { __unsafe_unretained id<MTLBuffer> buffer; NSUInteger offset; } RNBound;
#define RN_BOUND 31
static inline void rn_bind(RNBound *slots, NSUInteger i, id<MTLBuffer> b, NSUInteger o) { if (i < RN_BOUND) slots[i] = (RNBound){b, o}; }
static inline void rn_bind_offset(RNBound *slots, NSUInteger i, NSUInteger o) { if (i < RN_BOUND) slots[i].offset = o; }

// The calls of an indirect command buffer's commands, made on `encoder` (icb.m).
void rn_indirect_execute(id<MTLIndirectCommandBuffer> buffer, NSRange range, id encoder);
void rn_indirect_execute_range(id<MTLIndirectCommandBuffer> buffer, id<MTLBuffer> ranges, NSUInteger offset, id encoder);
void rn_indirect_copy(id<MTLIndirectCommandBuffer> from, NSRange range, id<MTLIndirectCommandBuffer> to, NSUInteger at);

@interface RedNaviMTLBuffer : NSObject <MTLBuffer> {
@public
    rn_rt_buffer *b;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(MTLResourceOptions)o bytes:(const void *)bytes;
- (instancetype)initWithDevice:(id<MTLDevice>)d noCopy:(void *)bytes length:(NSUInteger)l options:(MTLResourceOptions)o deallocator:(void (^)(void *, NSUInteger))dealloc;
- (instancetype)initWithHeap:(id<MTLHeap>)heap buffer:(rn_rt_buffer *)buffer length:(NSUInteger)l options:(MTLResourceOptions)o;     // takes the buffer over
@end

@class RNSurface, RNRecord;
// Memory of the caller's that the card cannot be given (WindowServer has its clients' images mapped for reading only): a buffer of ours, filled again for each command buffer.
@interface RNClientCopy : NSObject
- (void)refresh:(uint64_t)commandBuffer;     // at most once for a number
@end
@interface RedNaviMTLTexture : NSObject <MTLTexture> {
@public
    RNSurface *surf;               // of a texture over an IOSurface, and of its views (surface.m)
    RNClientCopy *client;          // of a texture over a copy of the caller's memory, and of its views (texture.m)
    BOOL shareable;                // made by newSharedTexture (shared.m)
    rn_rt_texture *t;
    rn_rt_texture_desc desc;      // what the runtime holds of it
    uint64_t counted;             // in rn_allocated
}
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)requested surface:(IOSurfaceRef)io plane:(NSUInteger)p;
// Takes the texture over; nil (and nothing to free) where it is null.
- (instancetype)initWithDevice:(id<MTLDevice>)d texture:(rn_rt_texture *)texture descriptor:(MTLTextureDescriptor *)requested;
- (instancetype)initWithHeap:(id<MTLHeap>)heap texture:(rn_rt_texture *)texture descriptor:(MTLTextureDescriptor *)requested;
@end
rn_rt_texture_desc rn_texture_desc(MTLTextureDescriptor *d);
// The runtime's buffer over a surface's pages, one a surface (texture.m).
RedNaviMTLBuffer *rn_surface_pages(id<MTLDevice> d, IOSurfaceRef io, void *base, size_t length);

// ---- textures over IOSurfaces: one private texture a surface and plane (surface.m)
// The cache's entry for the surface's plane, with `view` the runtime's texture to use; `view` null where the texture has to lie over the surface's pages.
RNSurface *rn_surface(id<MTLDevice> d, MTLTextureDescriptor *x, IOSurfaceRef io, NSUInteger plane, rn_rt_texture **view);
BOOL rn_surface_cached(RNSurface *s);
BOOL rn_surface_is_scanout(RNSurface *s);
void rn_surface_texture_added(RNSurface *s);
void rn_surface_texture_gone(RNSurface *s);
BOOL rn_surface_access(RNSurface *s, BOOL write, MTLRegion r, void *bytes, NSUInteger bytesPerRow);      // the CPU's, level 0
void rn_surface_wrote_by_cpu(RNSurface *s);
BOOL rn_surface_settle(IOSurfaceRef io, NSUInteger plane);      // waits until the surface's pages are as the card leaves them; NO: no such surface here

// What a command buffer does with surfaces, and everything that follows its completion.
@interface RNRecord : NSObject
- (void)use:(RNSurface *)s write:(BOOL)write;
- (void)after:(dispatch_block_t)block;        // after the surfaces' seeds have moved
- (void)present:(dispatch_block_t)block;
- (void)handler:(dispatch_block_t)block;      // the application's completion handlers
- (void)enqueueOn:(rn_rt_queue *)q;
- (void)storeIn:(rn_rt_command_buffer *)c;    // what was written so far goes to the pages here
- (int)commit:(rn_rt_command_buffer *)c queue:(rn_rt_queue *)q device:(id<MTLDevice>)d owner:(id)owner failForTest:(BOOL)fail;
- (void)waitSubmitted;                        // until the driver has the work of a committed one that stores surfaces, a second at most
- (BOOL)storesSurfaces;                       // once committed: whether it copies back into pages, which other processes read
- (void)finish;                               // does what follows completion, if the command buffer has completed
@end

// ---- the display (scanout.m)
#define RN_HEADS 2
typedef struct {
    uint32_t id, slot, head;
    unsigned handed;                         // times the lease went from a command buffer to a later one
    BOOL lease;                              // NO: copied into the head's first display surface, nothing to commit
} RNFrame;
BOOL rn_scanout_is(MTLTextureDescriptor *x, IOSurfaceRef io);      // one of CoreDisplay's scanout surfaces
BOOL rn_scanout_direct(void);                                      // whether frames go through leases, so that nothing reads the pages of a scanout surface any more
BOOL rn_scanout_presents(void);                                    // whether this process owns the display (WindowServer)
int rn_display_head(IOSurfaceRef io, size_t w, size_t h);          // 0 or 1 where the kext knows the surface on a matching head, else -1
// The display surface a frame of `io` goes into, with its pitch, or nil: into the surface's pages.
RedNaviMTLBuffer *rn_display_target(id<MTLDevice> d, IOSurfaceRef io, size_t w, size_t h, uint32_t *pitch, RNFrame *frame);
// The same display surface again, for a later command buffer that has taken `frame` over.
RedNaviMTLBuffer *rn_display_again(id<MTLDevice> d, const RNFrame *frame, size_t w, size_t h, uint32_t *pitch);
void rn_display_commit(const RNFrame *frame);
void rn_surface_counts(double seconds);                             // logs what the cache did since the last call (surface.m)
// Diagnosis: while /Users/Shared/rednavi-scandump exists, a frame every two seconds is also written to /private/var/tmp/rednavi-scan-<0 to 7>.png, readable by WindowServer's user and root.
BOOL rn_picture_due(void);
void rn_picture_write(RedNaviMTLBuffer *pixels, size_t w, size_t h);

// ---- shared events and textures (shared.m)
void rn_shared_install(Class k, Class sup);
MTLSharedTextureHandle *rn_shared_texture_handle(RedNaviMTLTexture *t);

@interface RedNaviMTLSamplerState : NSObject <MTLSamplerState> {
@public
    rn_rt_sampler *s;
}
@end

@interface RedNaviMTLHeap : NSObject <MTLHeap> {
@public
    rn_rt_heap *h;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLHeapDescriptor *)desc;
@end

@interface RedNaviMTLFence : NSObject <MTLFence> {
@public
    rn_rt_fence *f;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d;
@end

@interface RedNaviMTLLibrary : NSObject <MTLLibrary> {
@public
    rn_rt_library *l;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d data:(NSData *)data error:(NSError **)error;
@end

@interface RedNaviMTLFunction : NSObject <MTLFunction> {
@public
    RedNaviMTLLibrary *lib;
    NSString *symbol;                     // the name in the library; -name answers the specialized one where there is one
    NSArray<NSDictionary *> *constants;   // @"index" or @"name", @"type", @"data"
    BOOL gl;                              // made for the OpenGL renderer (gl.m)
}
@end

// A function as one of the plug-in's: `f` itself, or one made of the AIR of a function Metal compiled from source; nil for another's.
RedNaviMTLFunction *rn_own_function(id<MTLFunction> f, id<MTLDevice> d);
// The function as the runtime takes it; what it points at is put into `held`. rn_link adds a stage's MTLLinkedFunctions, NO for a function of another device.
rn_rt_function rn_describe_function(RedNaviMTLFunction *f, NSMutableArray *held);
BOOL rn_link(rn_rt_function *out, id linkedFunctions, id<MTLDevice> d, NSMutableArray *held);

@interface RedNaviMTLVisibleFunctionTable : NSObject <MTLVisibleFunctionTable> {
@public
    rn_rt_table *t;
}
@end

// The reflection objects of a pipeline, from the runtime's JSON (reflect.m); nil where `json` is null. The string is freed.
// `functions`: the function of each stage ("vertex", "fragment", "object", "mesh"), which its buffer bindings remember.
MTLRenderPipelineReflection *rn_render_reflection(char *json, NSDictionary<NSString *, RedNaviMTLFunction *> *functions);
MTLComputePipelineReflection *rn_compute_reflection(char *json, RedNaviMTLFunction *function);
// One function's own reflection, as JSON, with the functions linked to it; null where it has none, or where the runtime library is older than the call.
char *rn_function_json(const rn_rt_function *f);
// The function's buffer binding at `index` (both an MTLBufferBinding and an MTLArgument), or nil.
id rn_buffer_binding(RedNaviMTLFunction *f, NSUInteger index);
// The function a buffer binding of the plug-in's reflection belongs to; nil for a binding that is none, or no buffer.
RedNaviMTLFunction *rn_binding_function(id binding);

// The texture indices a pipeline's stage writes, from its reflection. A texture with ShaderWrite usage that a shader only reads is not written back to its surface.
typedef struct { uint64_t w[2]; } RNWrites;
RNWrites rn_texture_writes(NSArray *bindings);      // all of them for nil
@interface RedNaviMTLRenderPipelineState : NSObject <MTLRenderPipelineState> {
@public
    rn_rt_render_pipeline *p;
}
- (NSData *)archiveKey;
- (RNWrites)textureWrites:(int)stage;      // vertex, fragment, object, mesh
@end

@interface RedNaviMTLDepthStencilState : NSObject <MTLDepthStencilState> {
@public
    rn_rt_depth_stencil *s;
}
@end

@interface RedNaviMTLComputePipelineState : NSObject <MTLComputePipelineState> {
@public
    rn_rt_compute_pipeline *p;
}
+ (instancetype)pipelineWithDevice:(id<MTLDevice>)d descriptor:(MTLComputePipelineDescriptor *)desc options:(NSUInteger)options error:(NSError **)error;
- (NSData *)archiveKey;
- (RNWrites)textureWrites;
@end

@interface RedNaviMTLSharedEvent : NSObject <MTLSharedEvent> {
@public
    rn_rt_event *e;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d;
+ (RedNaviMTLSharedEvent *)eventWithDevice:(id<MTLDevice>)d handle:(id)handle;
- (void)mirror:(uint64_t)value;                              // a signal has happened: tell other processes
- (void)pump:(uint64_t)value seconds:(unsigned)seconds;      // a wait: listen to other processes
@end

@interface RedNaviMTLCommandQueue : NSObject <MTLCommandQueue> {
@public
    rn_rt_queue *q;
    __weak RNRecord *writer;      // of the last command buffer committed that stores surfaces
}
- (instancetype)initWithDevice:(id<MTLDevice>)d max:(NSUInteger)max;
@end

// The surface textures with ShaderWrite usage that an encoder has bound, by stage. It has one only when there is such a texture.
@interface RNSurfaceBinds : NSObject {
@public
    uint64_t mask[2];
    id<MTLTexture> t[128];
}
- (void)set:(id<MTLTexture>)x at:(NSUInteger)i;      // nil or a texture that nothing writes back clears the place
@end
@class RedNaviMTLCommandBuffer;
void rn_residency_use(RedNaviMTLCommandBuffer *cb);      // before its commit: the textures over surfaces that its residency sets name
void rn_surface_use(RNSurfaceBinds *b, RedNaviMTLCommandBuffer *cb, RNWrites writes);      // before a draw or a dispatch
// Whether the encoder has one bound. Only then is the pipeline asked for its writes: the first answer reads the shader again, which takes milliseconds in the thread that draws.
static inline BOOL rn_surface_writable(const RNSurfaceBinds *b) { return b && (b->mask[0] | b->mask[1]); }

@interface RedNaviMTLCommandBuffer : NSObject <MTLCommandBuffer> {
@public
    rn_rt_command_buffer *c;
}
- (instancetype)initWithQueue:(RedNaviMTLCommandQueue *)q;
- (void)use:(id<MTLTexture>)t write:(BOOL)write;       // a texture the command buffer reads or writes, for the surfaces; keeps it
- (void)keep:(id)x;                                    // until the command buffer has completed, as Metal does: an application may let go of what it has just bound
@end

@interface RedNaviMTLCommandEncoder : NSObject <MTLCommandEncoder> {
@public
    RedNaviMTLCommandBuffer *cb;
}
@end
// The encoder of a render pass (parallel: the one whose children make its draws), or nil.
id rn_render_encoder(RedNaviMTLCommandBuffer *cb, MTLRenderPassDescriptor *d, BOOL parallel);
