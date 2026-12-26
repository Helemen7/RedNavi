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
void rn_refused(const char *what);        // an encoder call the runtime refused: Metal has no error to answer, so it is logged, once per place and reason
// Installs a method on the device class. Each block returns what its selector's "new" says, retained, as an integer: ARC would not give it away.
void rn_make(Class k, Class sup, const char *name, const char *enc, id block);
#define GIVE(object) ((uintptr_t)CFBridgingRetain(object))
void rn_texture_install(Class k, Class sup);
void rn_resolver_install(void);          // answers, and logs, the selectors no class implements (resolver.m)
const char *rn_driver_path(void);        // the Vulkan driver the runtime loaded, or null for the system's
void rn_sampler_install(Class k, Class sup);
void rn_heap_install(Class k, Class sup);
void rn_render_install(Class k, Class sup);

@interface RedNaviMTLBuffer : NSObject <MTLBuffer> {
@public
    rn_rt_buffer *b;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(MTLResourceOptions)o bytes:(const void *)bytes;
- (instancetype)initWithDevice:(id<MTLDevice>)d noCopy:(void *)bytes length:(NSUInteger)l options:(MTLResourceOptions)o deallocator:(void (^)(void *, NSUInteger))dealloc;
// Shared pages of the caller (page-aligned) that textures lie in place over; nil where the runtime or the driver refuses them.
- (instancetype)initWithDevice:(id<MTLDevice>)d pages:(void *)bytes length:(NSUInteger)l release:(void (^)(void))release;
- (instancetype)initWithHeap:(id<MTLHeap>)heap buffer:(rn_rt_buffer *)buffer length:(NSUInteger)l options:(MTLResourceOptions)o;     // takes the buffer over
@end

@class RedNaviScanout;
@interface RedNaviMTLTexture : NSObject <MTLTexture> {
@public
    RedNaviScanout *scan;          // of a view over one of CoreDisplay's scanout surfaces (scanout.m)
    rn_rt_texture *t;
    rn_rt_texture_desc desc;      // what the runtime holds of it
}
// Takes the texture over; nil (and nothing to free) where it is null.
- (instancetype)initWithDevice:(id<MTLDevice>)d texture:(rn_rt_texture *)texture descriptor:(MTLTextureDescriptor *)requested;
- (instancetype)initWithHeap:(id<MTLHeap>)heap texture:(rn_rt_texture *)texture descriptor:(MTLTextureDescriptor *)requested;
@end
rn_rt_texture_desc rn_texture_desc(MTLTextureDescriptor *d);
// The runtime's buffer over a surface's pages, one a surface (texture.m).
RedNaviMTLBuffer *rn_surface_pages(id<MTLDevice> d, IOSurfaceRef io, void *base, size_t length);

// ---- CoreDisplay's scanout surfaces (scanout.m)
@interface RedNaviScanout : NSObject
- (RedNaviMTLTexture *)texture;         // the surface's pixels
@end
RedNaviScanout *rn_scanout(id<MTLDevice> d, MTLTextureDescriptor *x, IOSurfaceRef io);      // nil: not such a surface
@interface RedNaviStage : NSObject      // what a command buffer has to commit to the display, and the drawables to present, once it has completed
- (void)present:(dispatch_block_t)block;
- (void)completed;
@end
BOOL rn_scanout_presents(void);         // whether this process owns the display (WindowServer)
void rn_scanout_encode(id<MTLCommandBuffer> c, NSSet<RedNaviScanout *> *written, RedNaviStage *stage);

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
}
@end

// A function as one of the plug-in's: `f` itself, or one made of the AIR of a function Metal compiled from source; nil for another's.
RedNaviMTLFunction *rn_own_function(id<MTLFunction> f, id<MTLDevice> d);
// The function's constant values as the runtime takes them, in `store`; answers their number.
uint32_t rn_constants(RedNaviMTLFunction *f, NSMutableData *store);

// The reflection objects of a pipeline, from the runtime's JSON (reflect.m); nil where `json` is null. The string is freed.
MTLRenderPipelineReflection *rn_render_reflection(char *json);
MTLComputePipelineReflection *rn_compute_reflection(char *json);

@interface RedNaviMTLRenderPipelineState : NSObject <MTLRenderPipelineState> {
@public
    rn_rt_render_pipeline *p;
}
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
+ (instancetype)pipelineWithDevice:(id<MTLDevice>)d descriptor:(MTLComputePipelineDescriptor *)desc error:(NSError **)error;
@end

@interface RedNaviMTLSharedEvent : NSObject <MTLSharedEvent> {
@public
    rn_rt_event *e;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d;
@end

@interface RedNaviMTLCommandQueue : NSObject <MTLCommandQueue> {
@public
    rn_rt_queue *q;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d max:(NSUInteger)max;
@end

@interface RedNaviMTLCommandBuffer : NSObject <MTLCommandBuffer> {
@public
    rn_rt_command_buffer *c;
}
- (instancetype)initWithQueue:(RedNaviMTLCommandQueue *)q;
- (void)wrote:(id<MTLTexture>)t;       // a texture the command buffer may write, for the scanout surfaces
@end

@interface RedNaviMTLCommandEncoder : NSObject <MTLCommandEncoder> {
@public
    RedNaviMTLCommandBuffer *cb;
}
@end
// The encoder of a render pass (parallel: the one whose children make its draws), or nil.
id rn_render_encoder(RedNaviMTLCommandBuffer *cb, MTLRenderPassDescriptor *d, BOOL parallel);
