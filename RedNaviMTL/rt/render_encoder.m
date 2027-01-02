// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// The render command encoder, the parallel one, and the pass they are made from.
#import "rt.h"
#import <objc/message.h>

#define REFUSE(call) do { if (!(call)) rn_refused(sel_getName(_cmd)); } while (0)
#define UNSUPPORTED(why) do { rn_log("-[MTLRenderCommandEncoder %s]: %s", sel_getName(_cmd), why); } while (0)
#define TEX(x) ((x) ? ((RedNaviMTLTexture *)(x))->t : NULL)
#define SMP(x) ((x) ? ((RedNaviMTLSamplerState *)(x))->s : NULL)
#define BUF(x) ((x) ? ((RedNaviMTLBuffer *)(x))->b : NULL)
#define SIZE3(s) ((const uint32_t[3]){rn_u32((s).width), rn_u32((s).height), rn_u32((s).depth)})

static void rn_attachment(rn_rt_attachment *a, MTLRenderPassAttachmentDescriptor *x) {
    if (!x.texture) return;
    a->texture = TEX(x.texture); a->resolve = TEX(x.resolveTexture);
    a->level = rn_u32(x.level); a->slice = rn_u32(x.slice); a->depth_plane = rn_u32(x.depthPlane);
    a->resolve_level = rn_u32(x.resolveLevel); a->resolve_slice = rn_u32(x.resolveSlice); a->resolve_depth_plane = rn_u32(x.resolveDepthPlane);
    a->load_action = rn_u32(x.loadAction); a->store_action = rn_u32(x.storeAction);
}

// A private property of a pass descriptor; 0 where this macOS has none. The getter itself, as key-value coding looks it up by name and boxes the answer: WindowServer begins dozens
// of passes for one frame of an animation.
static NSUInteger rn_pass_flag(MTLRenderPassDescriptor *d, SEL getter) {
    return [d respondsToSelector:getter] ? ((BOOL (*)(id, SEL))objc_msgSend)(d, getter) : 0;
}
static NSUInteger rn_pass_value(MTLRenderPassDescriptor *d, SEL getter) {
    return [d respondsToSelector:getter] ? ((NSUInteger (*)(id, SEL))objc_msgSend)(d, getter) : 0;
}

// A color attachment, nil where the descriptor has none yet: its subscript would make one, seven for a pass with a single target. Metal's own accessor, the subscript where it is absent.
static MTLRenderPassColorAttachmentDescriptor *rn_pass_color(MTLRenderPassColorAttachmentDescriptorArray *colors, NSUInteger i) {
    static SEL held;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ held = sel_registerName("_descriptorAtIndex:"); });
    return [colors respondsToSelector:held] ? ((id (*)(id, SEL, NSUInteger))objc_msgSend)(colors, held, i) : colors[i];
}

// The runtime's encoder for a pass. size: the render target's, which a viewport and a scissor start as. used: a bit for each color attachment with a texture.
static rn_rt_render_encoder *rn_begin(rn_rt_command_buffer *c, MTLRenderPassDescriptor *d, NSUInteger size[2], BOOL *openGL, uint32_t *used) {
    rn_rt_pass pass = {0};
    static SEL openGLMode, visibilityType;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ openGLMode = sel_registerName("openGLModeEnabled"); visibilityType = sel_registerName("visibilityResultType"); });
    pass.open_gl = rn_pass_flag(d, openGLMode) != 0;
    id<MTLTexture> any = nil;
    NSUInteger level = 0;
    MTLRenderPassColorAttachmentDescriptorArray *colors = d.colorAttachments;
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *x = rn_pass_color(colors, i);
        if (!x.texture) continue;
        *used |= 1u << i;
        rn_attachment(&pass.color[i], x);
        const MTLClearColor k = x.clearColor;
        pass.color[i].clear[0] = k.red; pass.color[i].clear[1] = k.green; pass.color[i].clear[2] = k.blue; pass.color[i].clear[3] = k.alpha;
        if (!any) { any = x.texture; level = x.level; }
    }
    if (d.depthAttachment.texture) {
        rn_attachment(&pass.depth, d.depthAttachment);
        pass.depth.clear[0] = d.depthAttachment.clearDepth; pass.depth.resolve_filter = rn_u32(d.depthAttachment.depthResolveFilter);
        if (!any) { any = d.depthAttachment.texture; level = d.depthAttachment.level; }
    }
    if (d.stencilAttachment.texture) {
        rn_attachment(&pass.stencil, d.stencilAttachment);
        pass.stencil.clear[0] = d.stencilAttachment.clearStencil; pass.stencil.resolve_filter = rn_u32(d.stencilAttachment.stencilResolveFilter);
        if (!any) { any = d.stencilAttachment.texture; level = d.stencilAttachment.level; }
    }
    pass.width = rn_u32(d.renderTargetWidth); pass.height = rn_u32(d.renderTargetHeight);
    pass.sample_count = rn_u32(d.defaultRasterSampleCount); pass.array_length = rn_u32(d.renderTargetArrayLength);
    pass.visibility = BUF(d.visibilityResultBuffer);
    pass.visibility_type = rn_u32(rn_pass_value(d, visibilityType));
    MTLSamplePosition positions[64];
    const NSUInteger n = [d getSamplePositions:NULL count:0];
    float held[64][2];
    if (n && n <= 64) {
        [d getSamplePositions:positions count:n];
        for (NSUInteger i = 0; i < n; i++) { held[i][0] = positions[i].x; held[i][1] = positions[i].y; }
        pass.sample_positions = held; pass.nsample_positions = (uint32_t)n;
    }
    size[0] = d.renderTargetWidth ?: MAX(any.width >> level, 1u);
    size[1] = d.renderTargetHeight ?: MAX(any.height >> level, 1u);
    *openGL = pass.open_gl != 0;
    return rn_rt_render_begin(c, &pass);
}

// Attachments of the pass, kept so deferred MSAA resolves (AppleMetalOpenGLRenderer's set...ResolveTexture:...)
// and draw-gated IOSurface write tracking know the targets after MTLRenderPassDescriptor returns.
typedef struct {
    __unsafe_unretained id<MTLTexture> tex;
    __unsafe_unretained id<MTLTexture> initialResolve;
    uint32_t level, slice, depthPlane, filter, initialStore;
    BOOL cleared;
} RNPassSlot;

typedef struct {
    id<MTLTexture> tex;
    uint32_t level, slice, depthPlane, store;
    BOOL hasStore, yInvert;
} RNLateResolve;

static void rn_clamp_scissor(uint64_t out[4], MTLScissorRect r, const NSUInteger size[2]) {
    const uint64_t w = size[0], h = size[1];
    const uint64_t x = r.x > w ? w : r.x;
    const uint64_t y = r.y > h ? h : r.y;
    out[0] = x;
    out[1] = y;
    out[2] = r.width > w - x ? w - x : r.width;
    out[3] = r.height > h - y ? h - y : r.height;
}

static void rn_flip_y(RedNaviMTLCommandBuffer *cb, id<MTLTexture> src, id<MTLTexture> dst,
                      uint32_t dstLevel, uint32_t dstSlice, uint32_t w, uint32_t h) {
    rn_rt_blit_encoder *be = rn_rt_blit_begin(cb->c);
    if (!be) return;
    const uint32_t rowSize[3] = {w, 1, 1};
    for (uint32_t y = 0; y < h; y++) {
        const rn_rt_texture_place from = {0, 0, {0, y, 0}};
        const rn_rt_texture_place to = {dstSlice, dstLevel, {0, h - 1u - y, 0}};
        if (!rn_rt_blit_copy_texture(be, TEX(src), &from, rowSize, TEX(dst), &to)) break;
    }
    rn_rt_blit_end(be);
}

// Runs a 0-draw Load + MultisampleResolve pass on cb->c for any attachment whose resolveTexture was attached mid-pass.
static void rn_run_late_resolves(RedNaviMTLCommandBuffer *cb, const RNPassSlot slots[10], RNLateResolve late[10], const NSUInteger size[2]) {
    BOOL any = NO;
    for (int i = 0; i < 10; i++) {
        if (!late[i].tex || !slots[i].tex || slots[i].initialResolve) continue;
        const uint32_t st = late[i].hasStore ? late[i].store : (uint32_t)MTLStoreActionStoreAndMultisampleResolve;
        if (st == MTLStoreActionMultisampleResolve || st == MTLStoreActionStoreAndMultisampleResolve) { any = YES; break; }
    }
    if (!any) return;

    id<MTLTexture> yFlipTmp[10] = {nil};
    rn_rt_pass rpass = {0};
    rpass.width = rn_u32(size[0]);
    rpass.height = rn_u32(size[1]);
    for (int i = 0; i < 10; i++) {
        if (!late[i].tex || !slots[i].tex || slots[i].initialResolve) continue;
        const uint32_t st = late[i].hasStore ? late[i].store : (uint32_t)MTLStoreActionStoreAndMultisampleResolve;
        if (st != MTLStoreActionMultisampleResolve && st != MTLStoreActionStoreAndMultisampleResolve) continue;

        id<MTLTexture> resolveTarget = late[i].tex;
        uint32_t rLevel = late[i].level, rSlice = late[i].slice, rPlane = late[i].depthPlane;
        if (late[i].yInvert) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:resolveTarget.pixelFormat
                                                                                          width:size[0] height:size[1] mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            id<MTLTexture> tmp = [cb.device newTextureWithDescriptor:td];
            if (tmp) {
                [cb keep:tmp];
                yFlipTmp[i] = tmp;
                resolveTarget = tmp;
                rLevel = rSlice = rPlane = 0;
            }
        }
        [cb use:late[i].tex write:YES];
        rn_rt_attachment *a = i < 8 ? &rpass.color[i] : (i == 8 ? &rpass.depth : &rpass.stencil);
        a->texture = TEX(slots[i].tex);
        a->level = slots[i].level;
        a->slice = slots[i].slice;
        a->depth_plane = slots[i].depthPlane;
        a->resolve = TEX(resolveTarget);
        a->resolve_level = rLevel;
        a->resolve_slice = rSlice;
        a->resolve_depth_plane = rPlane;
        a->resolve_filter = slots[i].filter;
        a->load_action = MTLLoadActionLoad;
        a->store_action = st;
    }
    rn_rt_render_encoder *re = rn_rt_render_begin(cb->c, &rpass);
    if (re) rn_rt_render_end(re);
    else rn_refused("deferred MSAA resolve");

    for (int i = 0; i < 10; i++) {
        if (yFlipTmp[i]) rn_flip_y(cb, yFlipTmp[i], late[i].tex, late[i].level, late[i].slice, rn_u32(size[0]), rn_u32(size[1]));
    }
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------- the encoder
@class RedNaviMTLParallelRenderCommandEncoder;
@interface RedNaviMTLRenderCommandEncoder : RedNaviMTLCommandEncoder <MTLRenderCommandEncoder> {
@public
    rn_rt_render_encoder *e;
    BOOL child;                 // of a parallel encoder: its calls are recorded, and made when the parent ends
    __unsafe_unretained RedNaviMTLParallelRenderCommandEncoder *parentEnc;
    NSUInteger size[2];
    RNPassSlot slots[10];       // 0..7 color, 8 depth, 9 stencil
    RNLateResolve late[10];
    BOOL markedPassWrites;
    __unsafe_unretained id<MTLRenderPipelineState> pipeline;
    RNSurfaceBinds *surfaces[4];        // vertex, fragment, object, mesh
    BOOL anySurfaces, openGL;
    RNBound VertexBound[RN_BOUND], FragmentBound[RN_BOUND], ObjectBound[RN_BOUND], MeshBound[RN_BOUND];
}
- (void)markPassWrites;
@end
@implementation RedNaviMTLRenderCommandEncoder
// A child's calls are made when its parent ends: its end marks it done alone.
- (void)endEncoding {
    if (e && !child) {
        rn_rt_render_end(e);
        e = NULL;
        rn_run_late_resolves(cb, slots, late, size);
    }
}
- (void)dealloc {
    [self endEncoding];
    if (e) rn_rt_render_end(e);
}
- (NSUInteger)tileWidth { return 0; }
- (NSUInteger)tileHeight { return 0; }
- (void)keep:(id)x { [cb keep:x]; }

- (void)markPassWrites {
    if (markedPassWrites) return;
    markedPassWrites = YES;
    for (int i = 0; i < 8; i++) {
        if (slots[i].tex && slots[i].initialStore != MTLStoreActionDontCare) [cb use:slots[i].tex write:YES];
        if (slots[i].initialResolve) [cb use:slots[i].initialResolve write:YES];
        if (late[i].tex) [cb use:late[i].tex write:YES];
    }
}

- (void)bindSurface:(id<MTLTexture>)x at:(NSUInteger)i in:(uint32_t)stage {
    const int n = stage == RN_RT_VERTEX ? 0 : stage == RN_RT_FRAGMENT ? 1 : stage == RN_RT_OBJECT ? 2 : 3;
    if (!surfaces[n] && x && ((RedNaviMTLTexture *)x)->surf) { surfaces[n] = [RNSurfaceBinds new]; anySurfaces = YES; }
    [surfaces[n] set:x at:i];
}
- (void)useSurfaces {
    for (int n = 0; n < 4; n++) if (rn_surface_writable(surfaces[n])) rn_surface_use(surfaces[n], cb, [(RedNaviMTLRenderPipelineState *)pipeline textureWrites:n]);
}
#define SURFACES do { [self markPassWrites]; if (anySurfaces) [self useSurfaces]; } while (0)
// Private, for AppleMetalOpenGLRenderer (and setProvokingVertexMode: from anyone on Metal's SPI).
- (void)setAlphaTestReferenceValue:(float)v { REFUSE(rn_rt_render_set_alpha_test_reference(e, v)); }
- (void)setProvokingVertexMode:(NSUInteger)m { REFUSE(rn_rt_render_set_provoking_vertex(e, m != 0)); }
// OpenGL restarts the lists too, and Metal does that in a GL pass.
- (void)setPrimitiveRestartEnabled:(BOOL)on { REFUSE(rn_rt_render_set_restart(e, on ? RN_RT_RESTART_ALL_ONES : RN_RT_RESTART_NEVER, 0, openGL)); }
- (void)setPrimitiveRestartEnabled:(BOOL)on index:(NSUInteger)i { REFUSE(rn_rt_render_set_restart(e, on ? RN_RT_RESTART_INDEX : RN_RT_RESTART_NEVER, (uint32_t)i, openGL)); }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)s { pipeline = s; [self keep:s]; REFUSE(rn_rt_render_set_pipeline(e, ((RedNaviMTLRenderPipelineState *)s)->p)); }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)s { [self keep:s]; REFUSE(rn_rt_render_set_depth_stencil(e, s ? ((RedNaviMTLDepthStencilState *)s)->s : NULL)); }

#define STAGE_CALLS(Name, stage) \
- (void)set##Name##Buffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self keep:b]; rn_bind(Name##Bound, i, b, o); REFUSE(rn_rt_render_set_buffer(e, stage, BUF(b), b ? o : 0, rn_u32(i))); } \
- (void)set##Name##BufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { rn_bind_offset(Name##Bound, i, o); REFUSE(rn_rt_render_set_buffer_offset(e, stage, o, rn_u32(i))); } \
- (void)set##Name##Buffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r { \
    for (NSUInteger i = 0; i < r.length; i++) [self set##Name##Buffer:b[i] offset:o[i] atIndex:r.location + i]; } \
- (void)set##Name##Bytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i { rn_bind(Name##Bound, i, nil, 0); REFUSE(rn_rt_render_set_bytes(e, stage, p, n, rn_u32(i))); } \
- (void)set##Name##Texture:(id<MTLTexture>)x atIndex:(NSUInteger)i { [self keep:x]; [cb use:x write:NO]; [self bindSurface:x at:i in:stage]; REFUSE(rn_rt_render_set_texture(e, stage, TEX(x), rn_u32(i))); } \
- (void)set##Name##Textures:(const id<MTLTexture> __unsafe_unretained [])x withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self set##Name##Texture:x[i] atIndex:r.location + i]; } \
- (void)set##Name##SamplerState:(id<MTLSamplerState>)x atIndex:(NSUInteger)i { [self keep:x]; REFUSE(rn_rt_render_set_sampler(e, stage, SMP(x), rn_u32(i))); } \
- (void)set##Name##SamplerState:(id<MTLSamplerState>)x lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i { \
    [self keep:x]; REFUSE(rn_rt_render_set_sampler_lod(e, stage, SMP(x), lo, hi, rn_u32(i))); } \
- (void)set##Name##SamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])x withRange:(NSRange)r { \
    for (NSUInteger i = 0; i < r.length; i++) [self set##Name##SamplerState:x[i] atIndex:r.location + i]; } \
- (void)set##Name##SamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])x lodMinClamps:(const float [])lo lodMaxClamps:(const float [])hi withRange:(NSRange)r { \
    for (NSUInteger i = 0; i < r.length; i++) [self set##Name##SamplerState:x[i] lodMinClamp:lo[i] lodMaxClamp:hi[i] atIndex:r.location + i]; }
STAGE_CALLS(Vertex, RN_RT_VERTEX)
STAGE_CALLS(Fragment, RN_RT_FRAGMENT)
#define TABLE(x) ((x) ? ((RedNaviMTLVisibleFunctionTable *)(x))->t : NULL)
#define TABLE_CALLS(Name, stage) \
- (void)set##Name##VisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i { [self keep:t]; REFUSE(rn_rt_render_set_table(e, stage, TABLE(t), rn_u32(i))); } \
- (void)set##Name##VisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])t withBufferRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self set##Name##VisibleFunctionTable:t[i] atBufferIndex:r.location + i]; }
TABLE_CALLS(Vertex, RN_RT_VERTEX)
TABLE_CALLS(Fragment, RN_RT_FRAGMENT)
STAGE_CALLS(Object, RN_RT_OBJECT)
STAGE_CALLS(Mesh, RN_RT_MESH)
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i { REFUSE(rn_rt_render_set_object_threadgroup_memory(e, rn_u32(n), rn_u32(i))); }

- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    [self keep:b];
    REFUSE(rn_rt_render_set_vertex_buffer_stride(e, BUF(b), b ? o : 0, stride, rn_u32(i)));
}
- (void)setVertexBuffers:(id<MTLBuffer> const __unsafe_unretained [])b offsets:(const NSUInteger [])o attributeStrides:(const NSUInteger [])strides withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setVertexBuffer:b[i] offset:o[i] attributeStride:strides[i] atIndex:r.location + i];
}
- (void)setVertexBufferOffset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i { REFUSE(rn_rt_render_set_vertex_buffer_offset_stride(e, o, stride, rn_u32(i))); }
- (void)setVertexBytes:(const void *)p length:(NSUInteger)n attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i { REFUSE(rn_rt_render_set_vertex_bytes_stride(e, p, n, stride, rn_u32(i))); }

// In a GL pass Apple's renderer hands over glDepthRange and means what the Intel and AMD drivers do: -w <= z <= w onto [znear, zfar]. The runtime maps as an
// Apple GPU does (depth = znear + z / w * (zfar - znear)), so it is given the middle of the range for znear.
- (void)setViewport:(MTLViewport)v { [self setViewports:&v count:1]; }
- (void)setViewports:(const MTLViewport [])v count:(NSUInteger)n {
    MTLViewport g[16];
    if (openGL && n <= 16) {
        for (NSUInteger i = 0; i < n; i++) { g[i] = v[i]; g[i].znear = (v[i].znear + v[i].zfar) / 2; }
        v = g;
    }
    REFUSE(rn_rt_render_set_viewports(e, (const double (*)[6])v, rn_u32(n)));
}
- (void)setScissorRect:(MTLScissorRect)r { [self setScissorRects:&r count:1]; }
- (void)setScissorRects:(const MTLScissorRect [])r count:(NSUInteger)n {
    if (!r || !n) return;
    uint64_t clamped[16][4];
    const NSUInteger c = MIN(n, (NSUInteger)16);
    for (NSUInteger i = 0; i < c; i++) rn_clamp_scissor(clamped[i], r[i], size);
    REFUSE(rn_rt_render_set_scissors(e, clamped, rn_u32(c)));
}
- (void)setFrontFacingWinding:(MTLWinding)w { REFUSE(rn_rt_render_set_winding(e, rn_u32(w))); }
- (void)setCullMode:(MTLCullMode)m { REFUSE(rn_rt_render_set_cull_mode(e, rn_u32(m))); }
- (void)setTriangleFillMode:(MTLTriangleFillMode)m { REFUSE(rn_rt_render_set_fill_mode(e, rn_u32(m))); }
- (void)setDepthClipMode:(MTLDepthClipMode)m { REFUSE(rn_rt_render_set_depth_clip(e, rn_u32(m))); }
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp { REFUSE(rn_rt_render_set_depth_bias(e, bias, slope, clamp)); }
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a { REFUSE(rn_rt_render_set_blend_color(e, r, g, b, a)); }
- (void)setStencilReferenceValue:(uint32_t)v { REFUSE(rn_rt_render_set_stencil_reference(e, v, v)); }
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back { REFUSE(rn_rt_render_set_stencil_reference(e, front, back)); }
- (void)setLineWidth:(float)w { REFUSE(rn_rt_render_set_line_width(e, w)); }
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)m offset:(NSUInteger)o { REFUSE(rn_rt_render_set_visibility(e, rn_u32(m), o)); }

- (void)applyStoreAction:(MTLStoreAction)a slot:(uint32_t)slot {
    late[slot].store = rn_u32(a);
    late[slot].hasStore = YES;
    if (slot < 8 && a != MTLStoreActionDontCare && markedPassWrites && slots[slot].tex) [cb use:slots[slot].tex write:YES];
    if (a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve) {
        if (slots[slot].initialResolve) [cb use:slots[slot].initialResolve write:YES];
        if (late[slot].tex) [cb use:late[slot].tex write:YES];
    }
    // When a resolve texture was attached mid-pass (slots[slot].initialResolve == nil), keep the MSAA samples in the main pass
    // and execute the hardware resolve in -endEncoding so the runtime does not refuse with Refusal::ResolveTexture.
    uint32_t rtAction = rn_u32(a);
    if (!slots[slot].initialResolve && (a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve))
        rtAction = MTLStoreActionStore;
    REFUSE(rn_rt_render_set_store_action(e, slot, rtAction));
}
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i { if (i < 8) [self applyStoreAction:a slot:(uint32_t)i]; }
- (void)setDepthStoreAction:(MTLStoreAction)a { [self applyStoreAction:a slot:8]; }
- (void)setStencilStoreAction:(MTLStoreAction)a { [self applyStoreAction:a slot:9]; }

- (void)recordLateResolve:(id<MTLTexture>)t slice:(NSUInteger)sl depthPlane:(NSUInteger)dp level:(NSUInteger)lv yInvert:(BOOL)yInv slot:(uint32_t)slot {
    if (t && slots[slot].initialResolve) {
        rn_log("render_encoder: ignoring mid-pass resolve texture for slot %u (pass descriptor already set resolveTexture)", slot);
        return;
    }
    late[slot].tex = t;
    late[slot].slice = rn_u32(sl);
    late[slot].depthPlane = rn_u32(dp);
    late[slot].level = rn_u32(lv);
    late[slot].yInvert = yInv;
    if (t) {
        [self keep:t];
        [cb use:t write:YES];
    }
}
- (void)setColorResolveTexture:(id<MTLTexture>)t slice:(NSUInteger)sl depthPlane:(NSUInteger)dp level:(NSUInteger)lv yInvert:(BOOL)yInv atIndex:(NSUInteger)i {
    if (i < 8) [self recordLateResolve:t slice:sl depthPlane:dp level:lv yInvert:yInv slot:(uint32_t)i];
}
- (void)setColorResolveTexture:(id<MTLTexture>)t slice:(NSUInteger)sl depthPlane:(NSUInteger)dp level:(NSUInteger)lv atIndex:(NSUInteger)i {
    [self setColorResolveTexture:t slice:sl depthPlane:dp level:lv yInvert:NO atIndex:i];
}
- (void)setDepthResolveTexture:(id<MTLTexture>)t slice:(NSUInteger)sl depthPlane:(NSUInteger)dp level:(NSUInteger)lv yInvert:(BOOL)yInv {
    [self recordLateResolve:t slice:sl depthPlane:dp level:lv yInvert:yInv slot:8];
}
- (void)setDepthResolveTexture:(id<MTLTexture>)t slice:(NSUInteger)sl depthPlane:(NSUInteger)dp level:(NSUInteger)lv {
    [self setDepthResolveTexture:t slice:sl depthPlane:dp level:lv yInvert:NO];
}
- (void)setStencilResolveTexture:(id<MTLTexture>)t slice:(NSUInteger)sl depthPlane:(NSUInteger)dp level:(NSUInteger)lv yInvert:(BOOL)yInv {
    [self recordLateResolve:t slice:sl depthPlane:dp level:lv yInvert:yInv slot:9];
}
- (void)setStencilResolveTexture:(id<MTLTexture>)t slice:(NSUInteger)sl depthPlane:(NSUInteger)dp level:(NSUInteger)lv {
    [self setStencilResolveTexture:t slice:sl depthPlane:dp level:lv yInvert:NO];
}
- (void)setPointSize:(float)s { (void)s; }
// Options say how custom sample positions are resolved on a store: the runtime keeps them with the pass.
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)o atIndex:(NSUInteger)i {}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)o {}
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)o {}
- (void)setVertexAmplificationCount:(NSUInteger)n viewMappings:(const MTLVertexAmplificationViewMapping *)m { if (n > 1) UNSUPPORTED("the runtime has no vertex amplification"); }
- (void)setDepthTestMinBound:(float)lo maxBound:(float)hi { if (lo != 0 || hi != 1) UNSUPPORTED("the runtime has no depth bounds test"); }
- (void)setColorAttachmentMap:(id)m { if (m) UNSUPPORTED("the runtime has no attachment map"); }

#define PRIM(p) rn_u32(p)
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i baseInstance:(NSUInteger)base {
    SURFACES; REFUSE(rn_rt_render_draw(e, PRIM(p), rn_u32(s), rn_u32(n), rn_u32(i), rn_u32(base)));
}
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i { [self drawPrimitives:p vertexStart:s vertexCount:n instanceCount:i baseInstance:0]; }
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n { [self drawPrimitives:p vertexStart:s vertexCount:n instanceCount:1 baseInstance:0]; }
- (void)drawPrimitives:(MTLPrimitiveType)p indirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o { [self keep:b]; SURFACES; REFUSE(rn_rt_render_draw_indirect(e, PRIM(p), BUF(b), o)); }
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)i
                   baseVertex:(NSInteger)vertex baseInstance:(NSUInteger)base {
    [self keep:b];
    SURFACES; REFUSE(rn_rt_render_draw_indexed(e, PRIM(p), rn_u32(n), rn_u32(t), BUF(b), o, rn_u32(i), (int32_t)vertex, rn_u32(base)));
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)i {
    [self drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:b indexBufferOffset:o instanceCount:i baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o {
    [self drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:b indexBufferOffset:o instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexType:(MTLIndexType)t indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o indirectBuffer:(id<MTLBuffer>)args
         indirectBufferOffset:(NSUInteger)ao {
    [self keep:b]; [self keep:args];
    SURFACES; REFUSE(rn_rt_render_draw_indexed_indirect(e, PRIM(p), rn_u32(t), BUF(b), o, BUF(args), ao));
}

- (void)drawMeshThreadgroups:(MTLSize)g threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m { SURFACES; REFUSE(rn_rt_render_draw_mesh_threadgroups(e, SIZE3(g), SIZE3(o), SIZE3(m))); }
- (void)drawMeshThreads:(MTLSize)g threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m { SURFACES; REFUSE(rn_rt_render_draw_mesh_threads(e, SIZE3(g), SIZE3(o), SIZE3(m))); }
- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)off threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m {
    [self keep:b];
    SURFACES; REFUSE(rn_rt_render_draw_mesh_indirect(e, BUF(b), off, SIZE3(o), SIZE3(m)));
}

- (void)setTessellationFactorBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o instanceStride:(NSUInteger)s { [self keep:b]; REFUSE(rn_rt_render_set_tess_factor_buffer(e, BUF(b), o, s)); }
- (void)setTessellationFactorScale:(float)s { REFUSE(rn_rt_render_set_tess_factor_scale(e, s)); }
- (void)drawPatches:(NSUInteger)k patchStart:(NSUInteger)s patchCount:(NSUInteger)n patchIndexBuffer:(id<MTLBuffer>)pi patchIndexBufferOffset:(NSUInteger)po instanceCount:(NSUInteger)i
       baseInstance:(NSUInteger)base {
    [self keep:pi];
    SURFACES; REFUSE(rn_rt_render_draw_patches(e, rn_u32(k), rn_u32(s), rn_u32(n), BUF(pi), po, NULL, 0, rn_u32(i), rn_u32(base)));
}
- (void)drawIndexedPatches:(NSUInteger)k patchStart:(NSUInteger)s patchCount:(NSUInteger)n patchIndexBuffer:(id<MTLBuffer>)pi patchIndexBufferOffset:(NSUInteger)po
    controlPointIndexBuffer:(id<MTLBuffer>)ci controlPointIndexBufferOffset:(NSUInteger)co instanceCount:(NSUInteger)i baseInstance:(NSUInteger)base {
    [self keep:pi]; [self keep:ci];
    SURFACES; REFUSE(rn_rt_render_draw_patches(e, rn_u32(k), rn_u32(s), rn_u32(n), BUF(pi), po, BUF(ci), co, rn_u32(i), rn_u32(base)));
}
- (void)drawPatches:(NSUInteger)k patchIndexBuffer:(id<MTLBuffer>)pi patchIndexBufferOffset:(NSUInteger)po indirectBuffer:(id<MTLBuffer>)args indirectBufferOffset:(NSUInteger)ao {
    [self keep:pi]; [self keep:args];
    SURFACES; REFUSE(rn_rt_render_draw_patches_indirect(e, rn_u32(k), BUF(pi), po, NULL, 0, BUF(args), ao));
}
- (void)drawIndexedPatches:(NSUInteger)k patchIndexBuffer:(id<MTLBuffer>)pi patchIndexBufferOffset:(NSUInteger)po controlPointIndexBuffer:(id<MTLBuffer>)ci
    controlPointIndexBufferOffset:(NSUInteger)co indirectBuffer:(id<MTLBuffer>)args indirectBufferOffset:(NSUInteger)ao {
    [self keep:pi]; [self keep:ci]; [self keep:args];
    SURFACES; REFUSE(rn_rt_render_draw_patches_indirect(e, rn_u32(k), BUF(pi), po, BUF(ci), co, BUF(args), ao));
}

// The runtime tracks every resource whatever the stages; it takes no stage mask.
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {
    [self keep:r];
    if ([r isKindOfClass:[RedNaviMTLTexture class]]) [cb use:(id<MTLTexture>)r write:(u & MTLResourceUsageWrite) != 0];
    if ([r isKindOfClass:[RedNaviMTLBuffer class]]) REFUSE(rn_rt_render_use_buffer(e, BUF((id<MTLBuffer>)r), (uint32_t)u));
    else if ([r isKindOfClass:[RedNaviMTLTexture class]]) REFUSE(rn_rt_render_use_texture(e, TEX((id<MTLTexture>)r), (uint32_t)u));
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)s { [self useResource:r usage:u]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n usage:(MTLResourceUsage)u { for (NSUInteger i = 0; i < n; i++) [self useResource:r[i] usage:u]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n usage:(MTLResourceUsage)u stages:(MTLRenderStages)s { [self useResources:r count:n usage:u]; }
- (void)useHeap:(id<MTLHeap>)h { [self keep:h]; REFUSE(rn_rt_render_use_heap(e, ((RedNaviMTLHeap *)h)->h)); }
- (void)useHeap:(id<MTLHeap>)h stages:(MTLRenderStages)s { [self useHeap:h]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])h count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self useHeap:h[i]]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])h count:(NSUInteger)n stages:(MTLRenderStages)s { [self useHeaps:h count:n]; }
- (void)updateFence:(id<MTLFence>)f afterStages:(MTLRenderStages)s { [self keep:f]; REFUSE(rn_rt_render_update_fence(e, ((RedNaviMTLFence *)f)->f)); }
- (void)waitForFence:(id<MTLFence>)f beforeStages:(MTLRenderStages)s { [self keep:f]; REFUSE(rn_rt_render_wait_fence(e, ((RedNaviMTLFence *)f)->f)); }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before { REFUSE(rn_rt_render_barrier(e)); }
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    REFUSE(rn_rt_render_barrier(e));
}
- (void)textureBarrier { REFUSE(rn_rt_render_barrier(e)); }
- (void)restoreAfter:(void (NS_NOESCAPE ^)(void))execute {
    id<MTLRenderPipelineState> was = pipeline;
    RNBound vertex[RN_BOUND], fragment[RN_BOUND];
    memcpy(vertex, VertexBound, sizeof vertex);
    memcpy(fragment, FragmentBound, sizeof fragment);
    execute();
    if (was) [self setRenderPipelineState:was];
    for (NSUInteger i = 0; i < RN_BOUND; i++) {
        if (vertex[i].buffer) [self setVertexBuffer:vertex[i].buffer offset:vertex[i].offset atIndex:i];
        if (fragment[i].buffer) [self setFragmentBuffer:fragment[i].buffer offset:fragment[i].offset atIndex:i];
    }
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)b withRange:(NSRange)r { [self restoreAfter:^{ rn_indirect_execute(b, r, self); }]; }
- (void)memoryBarrierForIndirectCommands {}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)b indirectBuffer:(id<MTLBuffer>)range indirectBufferOffset:(NSUInteger)o { [self restoreAfter:^{ rn_indirect_execute_range(b, range, o, self); }]; }
@end

// ------------------------------------------------------------------------------------------------------------------------------------------------ the parallel one
// The runtime has none: each child records its calls, and this one's end makes them on one encoder in the children's order, each from an encoder's default state.
@interface RedNaviMTLParallelRenderCommandEncoder : RedNaviMTLCommandEncoder <MTLParallelRenderCommandEncoder> {
@public
    rn_rt_render_encoder *e;
    NSMutableArray<RedNaviMTLRenderCommandEncoder *> *children;
    NSUInteger size[2];
    BOOL openGL;
    RNPassSlot slots[10];
    RNLateResolve late[10];
}
@end
@implementation RedNaviMTLParallelRenderCommandEncoder
- (id<MTLRenderCommandEncoder>)renderCommandEncoder {
    RedNaviMTLRenderCommandEncoder *x = [RedNaviMTLRenderCommandEncoder new];
    x->cb = cb; x->e = rn_rt_render_recorder(); x->child = YES; x->parentEnc = self;
    x->size[0] = size[0]; x->size[1] = size[1]; x->openGL = openGL;
    memcpy(x->slots, slots, sizeof slots);
    @synchronized (self) { [children addObject:x]; }
    return x;
}
- (void)applyParallelStore:(MTLStoreAction)a slot:(uint32_t)slot {
    late[slot].store = rn_u32(a);
    late[slot].hasStore = YES;
    uint32_t rtAction = rn_u32(a);
    if (!slots[slot].initialResolve && (a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve))
        rtAction = MTLStoreActionStore;
    REFUSE(rn_rt_render_set_store_action(e, slot, rtAction));
}
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i { if (i < 8) [self applyParallelStore:a slot:(uint32_t)i]; }
- (void)setDepthStoreAction:(MTLStoreAction)a { [self applyParallelStore:a slot:8]; }
- (void)setStencilStoreAction:(MTLStoreAction)a { [self applyParallelStore:a slot:9]; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)o atIndex:(NSUInteger)i {}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)o {}
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)o {}
- (void)defaults {
    const double viewport[6] = {0, 0, (double)size[0], (double)size[1], openGL ? 0.5 : 0.0, 1.0};
    const uint64_t scissor[4] = {0, 0, size[0], size[1]};
    rn_rt_render_set_viewports(e, &viewport, 1);
    rn_rt_render_set_scissors(e, &scissor, 1);
    rn_rt_render_set_cull_mode(e, MTLCullModeNone);
    rn_rt_render_set_winding(e, MTLWindingClockwise);
    rn_rt_render_set_fill_mode(e, MTLTriangleFillModeFill);
    rn_rt_render_set_depth_clip(e, MTLDepthClipModeClip);
    rn_rt_render_set_depth_stencil(e, NULL);
    rn_rt_render_set_depth_bias(e, 0, 0, 0);
    rn_rt_render_set_stencil_reference(e, 0, 0);
    rn_rt_render_set_blend_color(e, 0, 0, 0, 0);
    rn_rt_render_set_line_width(e, 1);
    rn_rt_render_set_visibility(e, MTLVisibilityResultModeDisabled, 0);
    rn_rt_render_set_provoking_vertex(e, 0);
    rn_rt_render_set_restart(e, openGL ? RN_RT_RESTART_ALL_ONES : RN_RT_RESTART_NEVER, 0, openGL);
}
- (void)endEncoding {
    if (!e) return;
    for (RedNaviMTLRenderCommandEncoder *x in children) {
        [self defaults];
        if (x->e && !rn_rt_render_replay(e, x->e)) rn_refused("a call of a parallel encoder's child");      // the replay frees the recorder
        x->e = NULL;
        for (int i = 0; i < 10; i++) if (x->late[i].tex) late[i] = x->late[i];
    }
    children = nil;
    rn_rt_render_end(e);
    e = NULL;
    rn_run_late_resolves(cb, slots, late, size);
}
- (void)dealloc { [self endEncoding]; }
@end

id rn_render_encoder(RedNaviMTLCommandBuffer *cb, MTLRenderPassDescriptor *d, BOOL parallel) {
    NSUInteger size[2] = {0, 0};
    BOOL openGL = NO;
    uint32_t used = 0;
    rn_rt_render_encoder *e = rn_begin(cb->c, d, size, &openGL, &used);
    if (!e) { rn_refused(parallel ? "parallelRenderCommandEncoder" : "renderCommandEncoder"); return nil; }
    RNPassSlot slots[10] = {0};
    MTLRenderPassColorAttachmentDescriptorArray *colors = d.colorAttachments;
    for (NSUInteger i = 0; i < 8; i++) {
        if (!(used & (1u << i))) continue;
        MTLRenderPassColorAttachmentDescriptor *color = rn_pass_color(colors, i);
        slots[i] = (RNPassSlot){color.texture, color.resolveTexture, rn_u32(color.level), rn_u32(color.slice),
                                rn_u32(color.depthPlane), 0, rn_u32(color.storeAction), color.loadAction == MTLLoadActionClear};
        const BOOL writesOnEmpty = color.loadAction == MTLLoadActionClear && color.storeAction != MTLStoreActionDontCare;
        [cb use:color.texture write:writesOnEmpty];
        const BOOL resolvesColor = (color.storeAction == MTLStoreActionMultisampleResolve ||
                                    color.storeAction == MTLStoreActionStoreAndMultisampleResolve ||
                                    (color.loadAction == MTLLoadActionClear && color.storeAction == MTLStoreActionUnknown));
        [cb use:color.resolveTexture write:resolvesColor];
    }
    if (d.depthAttachment.texture) {
        MTLRenderPassDepthAttachmentDescriptor *da = d.depthAttachment;
        slots[8] = (RNPassSlot){da.texture, da.resolveTexture, rn_u32(da.level), rn_u32(da.slice),
                                rn_u32(da.depthPlane), rn_u32(da.depthResolveFilter), rn_u32(da.storeAction), da.loadAction == MTLLoadActionClear};
        const BOOL resolvesDepth = (da.storeAction == MTLStoreActionMultisampleResolve ||
                                    da.storeAction == MTLStoreActionStoreAndMultisampleResolve);
        if (da.resolveTexture) [cb use:da.resolveTexture write:resolvesDepth];
    }
    if (d.stencilAttachment.texture) {
        MTLRenderPassStencilAttachmentDescriptor *sa = d.stencilAttachment;
        slots[9] = (RNPassSlot){sa.texture, sa.resolveTexture, rn_u32(sa.level), rn_u32(sa.slice),
                                rn_u32(sa.depthPlane), rn_u32(sa.stencilResolveFilter), rn_u32(sa.storeAction), sa.loadAction == MTLLoadActionClear};
        const BOOL resolvesStencil = (sa.storeAction == MTLStoreActionMultisampleResolve ||
                                      sa.storeAction == MTLStoreActionStoreAndMultisampleResolve);
        if (sa.resolveTexture) [cb use:sa.resolveTexture write:resolvesStencil];
    }
    [cb keep:d.depthAttachment.texture]; [cb keep:d.depthAttachment.resolveTexture];
    [cb keep:d.stencilAttachment.texture]; [cb keep:d.stencilAttachment.resolveTexture];
    [cb keep:d.visibilityResultBuffer];
    if (parallel) {
        RedNaviMTLParallelRenderCommandEncoder *x = [RedNaviMTLParallelRenderCommandEncoder new];
        x->cb = cb; x->e = e; x->size[0] = size[0]; x->size[1] = size[1]; x->openGL = openGL; x->children = [NSMutableArray new];
        memcpy(x->slots, slots, sizeof slots);
        return x;
    }
    RedNaviMTLRenderCommandEncoder *x = [RedNaviMTLRenderCommandEncoder new];
    x->cb = cb; x->e = e; x->size[0] = size[0]; x->size[1] = size[1];
    memcpy(x->slots, slots, sizeof slots);
    if (openGL) {
        x->openGL = YES;
        [x setViewport:(MTLViewport){0, 0, size[0], size[1], 0, 1}];
        [x setPrimitiveRestartEnabled:YES];
    }
    return x;
}
