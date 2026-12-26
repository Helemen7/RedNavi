// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Render pipelines, render passes and their encoders through Metal itself, on offscreen targets read back and compared with computed values.
//   xcrun metal -o rt_render_test.metallib rt_render_test.metal
//   clang -fobjc-arc -mmacosx-version-min=14.0 -framework Foundation -framework Metal -framework IOSurface rt_render_test.m -o rt_render_test
//   rt_render_test rt_render_test.metallib [part]
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <math.h>
#include <mach/mach_time.h>
#import <objc/runtime.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLLibrary> lib;

typedef struct { float r[4]; float z; float pad[3]; } Quad;
static const Quad whole = {{-1, -1, 1, 1}, 0};
typedef struct { float c[4]; } Color;
static const Color red = {{1, 0, 0, 1}}, green = {{0, 1, 0, 1}}, blue = {{0, 0, 1, 1}}, white = {{1, 1, 1, 1}};
#define RED 0xff0000ffu
#define GREEN 0xff00ff00u
#define BLUE 0xffff0000u
#define WHITE 0xffffffffu
#define BLACK 0xff000000u

static void finish(id<MTLCommandBuffer> c) {
    [c commit];
    [c waitUntilCompleted];
    CHECK(c.status == MTLCommandBufferStatusCompleted, "command buffer: %s", c.error.localizedDescription.UTF8String);
}
static id<MTLTexture> target(MTLPixelFormat pf, NSUInteger w, NSUInteger h) {
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:w height:h mipmapped:NO];
    x.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    x.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [d newTextureWithDescriptor:x];
    CHECK(t, "target %lu", (unsigned long)pf);
    return t;
}
// The bytes of one level and slice (a depth plane of a 3D texture), through a blit.
static NSData *read_(id<MTLTexture> t, NSUInteger level, NSUInteger slice, NSUInteger z, NSUInteger bytes) {
    const NSUInteger w = MAX(t.width >> level, 1u), h = MAX(t.height >> level, 1u);
    id<MTLBuffer> b = [d newBufferWithLength:w * h * bytes options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, z) sourceSize:MTLSizeMake(w, h, 1) toBuffer:b destinationOffset:0
        destinationBytesPerRow:w * bytes destinationBytesPerImage:w * h * bytes];
    [e endEncoding];
    finish(c);
    return [NSData dataWithBytes:b.contents length:b.length];
}
static uint32_t at(id<MTLTexture> t, NSUInteger x, NSUInteger y) { NSData *p = read_(t, 0, 0, 0, 4); return ((const uint32_t *)p.bytes)[y * t.width + x]; }
// Every channel within one of the expected value.
static BOOL near(uint32_t a, uint32_t b) {
    for (int i = 0; i < 32; i += 8) if (abs((int)((a >> i) & 255) - (int)((b >> i) & 255)) > 1) return NO;
    return YES;
}
#define PIXEL(t, x, y, want) do { const uint32_t got_ = at(t, x, y); CHECK(near(got_, want), "pixel %d,%d is %08x, not %08x", (int)(x), (int)(y), got_, (uint32_t)(want)); } while (0)
static NSUInteger count(id<MTLTexture> t, uint32_t want) {
    NSData *p = read_(t, 0, 0, 0, 4);
    NSUInteger n = 0;
    for (NSUInteger i = 0; i < t.width * t.height; i++) n += near(((const uint32_t *)p.bytes)[i], want);
    return n;
}

static id<MTLFunction> function(NSString *name) {
    id<MTLFunction> f = [lib newFunctionWithName:name];
    CHECK(f, "function %s", name.UTF8String);
    return f;
}
static MTLRenderPipelineDescriptor *describe(NSString *vs, NSString *fs, MTLPixelFormat pf) {
    MTLRenderPipelineDescriptor *x = [MTLRenderPipelineDescriptor new];
    x.vertexFunction = function(vs);
    if (fs) x.fragmentFunction = function(fs);
    x.colorAttachments[0].pixelFormat = pf;
    return x;
}
static id<MTLRenderPipelineState> make(MTLRenderPipelineDescriptor *x) {
    NSError *e = nil;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:x error:&e];
    CHECK(p, "pipeline %s/%s: %s", x.vertexFunction.name.UTF8String, x.fragmentFunction.name.UTF8String, e.localizedDescription.UTF8String);
    return p;
}
static id<MTLRenderPipelineState> simple(NSString *vs, NSString *fs) { return make(describe(vs, fs, MTLPixelFormatRGBA8Unorm)); }

static MTLRenderPassDescriptor *pass(id<MTLTexture> t) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    return p;
}
static void render(MTLRenderPassDescriptor *p, void (^what)(id<MTLRenderCommandEncoder>)) {
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:p];
    CHECK(e, "no render encoder");
    if (e) what(e);
    [e endEncoding];
    finish(c);
}
static void rect(id<MTLRenderCommandEncoder> e, Quad r, Color c) {
    [e setVertexBytes:&r length:sizeof r atIndex:0];
    [e setFragmentBytes:&c length:sizeof c atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}
static id<MTLBuffer> buffer(const void *p, NSUInteger n) { return [d newBufferWithBytes:p length:n options:MTLResourceStorageModeShared]; }

// ------------------------------------------------------------------------------------------------ pipelines, vertex descriptors, attachments
static void attributes(void) {
    // Two quads by instances: a position per vertex, an offset and a color per instance, taken from the second on.
    static const float corners[] = {-1, -1, 0, -1, -1, 1, 0, 1};
    static const float instances[] = {9, 9, 0, 0, 0, 0,  0, 0, 1, 0, 0, 1,  1, 0, 0, 1, 0, 1};      // offset, color; the first is skipped
    MTLRenderPipelineDescriptor *x = describe(@"attr_vs", @"varying_fs", MTLPixelFormatRGBA8Unorm);
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat2; v.attributes[0].bufferIndex = 0;
    v.attributes[1].format = MTLVertexFormatFloat2; v.attributes[1].bufferIndex = 1;
    v.attributes[2].format = MTLVertexFormatFloat4; v.attributes[2].bufferIndex = 1; v.attributes[2].offset = 8;
    v.layouts[0].stride = 8;
    v.layouts[1].stride = 24; v.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
    x.vertexDescriptor = v;
    id<MTLRenderPipelineState> p = make(x);
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 64, 64);
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setVertexBuffer:buffer(corners, sizeof corners) offset:0 atIndex:0];
        [e setVertexBuffer:buffer(instances, sizeof instances) offset:0 atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:2 baseInstance:1];
    });
    PIXEL(t, 16, 32, RED);
    PIXEL(t, 48, 32, GREEN);
    // Rate 2: both instances take the first element.
    v.layouts[1].stepRate = 2;
    x.vertexDescriptor = v;
    p = make(x);
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setVertexBytes:corners length:sizeof corners atIndex:0];
        [e setVertexBuffer:buffer(instances, sizeof instances) offset:24 atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:2];
    });
    PIXEL(t, 16, 32, RED);
    PIXEL(t, 48, 32, BLACK);
    // A dynamic stride, and an offset moved afterwards.
    v.layouts[0].stride = MTLBufferLayoutStrideDynamic;
    v.layouts[1].stepRate = 1;
    x.vertexDescriptor = v;
    p = make(x);
    static float wide[32];
    for (int i = 0; i < 4; i++) { wide[4 + i * 4] = corners[i * 2]; wide[5 + i * 4] = corners[i * 2 + 1]; }
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setVertexBuffer:buffer(wide, sizeof wide) offset:0 attributeStride:16 atIndex:0];
        [e setVertexBufferOffset:16 attributeStride:16 atIndex:0];
        [e setVertexBuffer:buffer(instances, sizeof instances) offset:24 atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:2];
    });
    PIXEL(t, 16, 32, RED);
    PIXEL(t, 48, 32, GREEN);
}

static void attachments(void) {
    id<MTLTexture> a = target(MTLPixelFormatRGBA8Unorm, 16, 16), b = target(MTLPixelFormatBGRA8Unorm, 16, 16);
    MTLRenderPipelineDescriptor *x = describe(@"rect_vs", @"two_fs", MTLPixelFormatRGBA8Unorm);
    x.colorAttachments[1].pixelFormat = MTLPixelFormatBGRA8Unorm;
    x.colorAttachments[1].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskAlpha;
    id<MTLRenderPipelineState> p = make(x);
    MTLRenderPassDescriptor *r = pass(a);
    r.colorAttachments[1].texture = b;
    r.colorAttachments[1].loadAction = MTLLoadActionClear;
    r.colorAttachments[1].storeAction = MTLStoreActionStore;
    r.colorAttachments[1].clearColor = MTLClearColorMake(0, 0, 1, 1);
    static const Color two[2] = {{{0, 1, 0, 1}}, {{1, 1, 0, 1}}};
    render(r, ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setVertexBytes:&whole length:sizeof whole atIndex:0];
        [e setFragmentBytes:two length:sizeof two atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    });
    PIXEL(a, 8, 8, GREEN);
    PIXEL(b, 8, 8, 0xffff00ffu);      // BGRA bytes: blue kept from the clear, red written, green masked off

    // Blending: source alpha over the clear, then the blend color as a factor.
    x = describe(@"rect_vs", @"color_fs", MTLPixelFormatRGBA8Unorm);
    x.colorAttachments[0].blendingEnabled = YES;
    x.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    x.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    x.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    x.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
    id<MTLRenderPipelineState> over = make(x);
    x.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
    x.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorZero;
    x.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    id<MTLRenderPipelineState> constant = make(x);
    MTLRenderPassDescriptor *m = pass(a);
    m.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    render(m, ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:over];
        rect(e, (Quad){{-1, -1, 0, 1}, 0}, (Color){{1, 0, 0, 0.6}});
        [e setRenderPipelineState:constant];
        [e setBlendColorRed:0.2 green:0.4 blue:0.6 alpha:1];
        rect(e, (Quad){{0, -1, 1, 1}, 0}, white);
    });
    PIXEL(a, 4, 8, 0x99660099u);      // red .6, blue .4, the source's alpha .6
    PIXEL(a, 12, 8, 0xff996633u);
}

static void depth_stencil(void) {
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 32, 32), ds = target(MTLPixelFormatDepth32Float_Stencil8, 32, 32);
    MTLRenderPipelineDescriptor *x = describe(@"rect_vs", @"color_fs", MTLPixelFormatRGBA8Unorm);
    x.depthAttachmentPixelFormat = x.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> p = make(x);
    MTLDepthStencilDescriptor *s = [MTLDepthStencilDescriptor new];
    s.depthCompareFunction = MTLCompareFunctionLess; s.depthWriteEnabled = YES;
    s.label = @"less";
    id<MTLDepthStencilState> less = [d newDepthStencilStateWithDescriptor:s];
    CHECK(less, "depth state");
    printf("note: depth state label %s, device %s\n", less.label.UTF8String, less.device == d ? "yes" : "no");
    // The stencil: replace front faces' with the reference, then draw where it equals.
    s = [MTLDepthStencilDescriptor new];
    s.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
    s.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
    id<MTLDepthStencilState> mark = [d newDepthStencilStateWithDescriptor:s];
    s = [MTLDepthStencilDescriptor new];
    s.frontFaceStencil.stencilCompareFunction = s.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
    id<MTLDepthStencilState> equal = [d newDepthStencilStateWithDescriptor:s];
    MTLRenderPassDescriptor *r = pass(t);
    r.depthAttachment.texture = r.stencilAttachment.texture = ds;
    r.depthAttachment.loadAction = r.stencilAttachment.loadAction = MTLLoadActionClear;
    r.depthAttachment.clearDepth = 0.75;
    r.stencilAttachment.clearStencil = 3;
    r.depthAttachment.storeAction = r.stencilAttachment.storeAction = MTLStoreActionStore;
    render(r, ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setDepthStencilState:less];
        rect(e, (Quad){{-1, -1, 1, 1}, 0.5}, red);
        rect(e, (Quad){{-1, -1, 0, 1}, 0.6}, green);      // behind
        rect(e, (Quad){{0, -1, 1, 1}, 0.25}, blue);       // in front, over the right half
        [e setDepthStencilState:mark];
        [e setStencilFrontReferenceValue:7 backReferenceValue:9];
        rect(e, (Quad){{-1, 0, 0, 1}, 0}, red);           // the top left quarter: whichever face it is
        [e setStencilReferenceValue:3];
        [e setDepthStencilState:equal];
        rect(e, (Quad){{-1, -1, 1, 1}, 0}, white);        // where the stencil is still 3
    });
    PIXEL(t, 8, 8, RED);
    PIXEL(t, 24, 8, WHITE);
    PIXEL(t, 8, 24, WHITE);
    NSData *stencil = nil, *depth = nil;
    id<MTLBuffer> out = [d newBufferWithLength:32 * 32 * 4 options:MTLResourceStorageModeShared], outs = [d newBufferWithLength:32 * 32 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
    [e copyFromTexture:ds sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1) toBuffer:out destinationOffset:0
        destinationBytesPerRow:128 destinationBytesPerImage:4096 options:MTLBlitOptionDepthFromDepthStencil];
    [e copyFromTexture:ds sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1) toBuffer:outs destinationOffset:0
        destinationBytesPerRow:32 destinationBytesPerImage:1024 options:MTLBlitOptionStencilFromDepthStencil];
    [e endEncoding];
    finish(c);
    depth = [NSData dataWithBytes:out.contents length:out.length];
    stencil = [NSData dataWithBytes:outs.contents length:outs.length];
    const float *z = depth.bytes;
    const uint8_t *st = stencil.bytes;
    CHECK(z[8 * 32 + 24] == 0.25f && z[24 * 32 + 8] == 0.5f, "depth %f %f", z[8 * 32 + 24], z[24 * 32 + 8]);
    CHECK((st[8 * 32 + 8] == 7 || st[8 * 32 + 8] == 9) && st[24 * 32 + 24] == 3, "stencil %d %d", st[8 * 32 + 8], st[24 * 32 + 24]);
}

// ------------------------------------------------------------------------------------------------ passes
static void passes(void) {
    // A level and slice of a mipmapped array, loaded again by a second pass.
    id<MTLRenderPipelineState> p = simple(@"rect_vs", @"color_fs");
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
    x.textureType = MTLTextureType2DArray; x.arrayLength = 3;
    x.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; x.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [d newTextureWithDescriptor:x];
    MTLRenderPassDescriptor *r = pass(t);
    r.colorAttachments[0].level = 1; r.colorAttachments[0].slice = 2;
    r.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    render(r, ^(id<MTLRenderCommandEncoder> e) {});
    r.colorAttachments[0].loadAction = MTLLoadActionLoad;
    r.colorAttachments[0].storeAction = MTLStoreActionUnknown;
    render(r, ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        rect(e, (Quad){{-1, -1, 0, 1}, 0}, red);
        [e setColorStoreAction:MTLStoreActionStore atIndex:0];
    });
    NSData *got = read_(t, 1, 2, 0, 4);
    const uint32_t *g = got.bytes;
    CHECK(g[8 * 16 + 4] == RED && g[8 * 16 + 12] == BLUE, "level 1 slice 2: %08x %08x", g[8 * 16 + 4], g[8 * 16 + 12]);

    // A depth plane of a 3D texture.
    x = [MTLTextureDescriptor new];
    x.textureType = MTLTextureType3D; x.pixelFormat = MTLPixelFormatRGBA8Unorm; x.width = x.height = 8; x.depth = 4;
    x.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; x.storageMode = MTLStorageModePrivate;
    t = [d newTextureWithDescriptor:x];
    for (NSUInteger z = 0; z < 4; z++) {
        r = pass(t);
        r.colorAttachments[0].depthPlane = z;
        r.colorAttachments[0].clearColor = MTLClearColorMake(z / 255.0, 0, 0, 1);
        render(r, ^(id<MTLRenderCommandEncoder> e) {});
    }
    for (NSUInteger z = 0; z < 4; z++) {
        NSData *plane = read_(t, 0, 0, z, 4);
        CHECK(*(const uint32_t *)plane.bytes == (BLACK | (uint32_t)z), "plane %lu: %08x", z, *(const uint32_t *)plane.bytes);
    }

    // Layered: an instance per layer.
    x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
    x.textureType = MTLTextureType2DArray; x.arrayLength = 4;
    x.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; x.storageMode = MTLStorageModePrivate;
    t = [d newTextureWithDescriptor:x];
    MTLRenderPipelineDescriptor *l = describe(@"layer_vs", @"layer_fs", MTLPixelFormatRGBA8Unorm);
    l.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
    id<MTLRenderPipelineState> layered = make(l);
    r = pass(t);
    r.renderTargetArrayLength = 4;
    render(r, ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:layered];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:3];
    });
    for (NSUInteger i = 0; i < 4; i++) {
        NSData *layer = read_(t, 0, i, 0, 4);
        const uint32_t want = i < 3 ? BLACK | (uint32_t)((i + 1) * 40) : BLACK;
        CHECK(near(*(const uint32_t *)layer.bytes, want), "layer %lu: %08x", i, *(const uint32_t *)layer.bytes);
    }
}

static void multisample(void) {
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    x.textureType = MTLTextureType2DMultisample; x.sampleCount = 4;
    x.usage = MTLTextureUsageRenderTarget; x.storageMode = MTLStorageModePrivate;
    id<MTLTexture> ms = [d newTextureWithDescriptor:x], t = target(MTLPixelFormatRGBA8Unorm, 16, 16);
    MTLRenderPipelineDescriptor *l = describe(@"rect_vs", @"color_fs", MTLPixelFormatRGBA8Unorm);
    l.rasterSampleCount = 4;
    id<MTLRenderPipelineState> p = make(l);
    MTLRenderPassDescriptor *r = pass(ms);
    r.colorAttachments[0].resolveTexture = t;
    r.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    render(r, ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        rect(e, (Quad){{-1, -1, 1.0 / 16, 1}, 0}, red);      // half of column 8
    });
    PIXEL(t, 4, 8, RED);
    PIXEL(t, 12, 8, BLACK);
    PIXEL(t, 8, 8, 0xff000080u);

    // Alpha to coverage: half the samples; alpha to one: the alpha written is one.
    l = describe(@"rect_vs", @"alpha_fs", MTLPixelFormatRGBA8Unorm);
    l.rasterSampleCount = 4;
    l.alphaToCoverageEnabled = YES; l.alphaToOneEnabled = YES;
    p = make(l);
    render(r, ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        const float a = 0.5;
        [e setVertexBytes:&whole length:sizeof whole atIndex:0];
        [e setFragmentBytes:&a length:4 atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    });
    PIXEL(t, 8, 8, 0xff000080u);

    MTLSamplePosition s[4] = {{0, 0}};
    [d getDefaultSamplePositions:s count:4];
    for (int i = 0; i < 4; i++) CHECK(s[i].x > 0 && s[i].x < 1 && s[i].y > 0 && s[i].y < 1, "sample %d at %f %f", i, s[i].x, s[i].y);
    CHECK([d supportsVertexAmplificationCount:1], "amplification 1");
    printf("note: programmable sample positions %d, amplification 2: %d\n", d.areProgrammableSamplePositionsSupported, [d supportsVertexAmplificationCount:2]);
    if (d.areProgrammableSamplePositionsSupported) {
        // All four samples left of the middle of a pixel: a half-covered column is covered.
        static MTLSamplePosition left[4] = {{0.125, 0.125}, {0.25, 0.375}, {0.125, 0.625}, {0.25, 0.875}};
        [r setSamplePositions:left count:4];
        l = describe(@"rect_vs", @"color_fs", MTLPixelFormatRGBA8Unorm);
        l.rasterSampleCount = 4;
        p = make(l);
        render(r, ^(id<MTLRenderCommandEncoder> e) {
            [e setRenderPipelineState:p];
            rect(e, (Quad){{-1, -1, 1.0 / 16, 1}, 0}, red);
        });
        PIXEL(t, 8, 8, RED);
    }
}

static void visibility(void) {
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 32, 32);
    id<MTLRenderPipelineState> p = simple(@"rect_vs", @"color_fs");
    id<MTLBuffer> v = [d newBufferWithLength:32 options:MTLResourceStorageModeShared];
    memset(v.contents, 0x55, 32);
    MTLRenderPassDescriptor *r = pass(t);
    r.visibilityResultBuffer = v;
    render(r, ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
        rect(e, (Quad){{-1, -1, 0, 0}, 0}, red);
        [e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:8];
        rect(e, whole, red);
        [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:16];
        rect(e, (Quad){{2, 2, 3, 3}, 0}, red);
        [e setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        rect(e, whole, red);
    });
    const uint64_t *n = v.contents;
    CHECK(n[0] == 256 && n[1] != 0 && n[2] == 0, "visibility %llu %llu %llu", n[0], n[1], n[2]);
}

static void state(void) {
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 64, 64);
    id<MTLRenderPipelineState> p = simple(@"rect_vs", @"color_fs"), ports = simple(@"port_vs", @"color_fs");
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setViewport:(MTLViewport){0, 0, 16, 16, 0, 1}];
        rect(e, whole, red);
        [e setViewport:(MTLViewport){0, 0, 64, 64, 0, 1}];
        [e setScissorRect:(MTLScissorRect){48, 0, 16, 8}];
        rect(e, whole, green);
        [e setScissorRect:(MTLScissorRect){0, 0, 64, 64}];
        // The strip's triangles turn counterclockwise: front only under that winding.
        [e setCullMode:MTLCullModeBack];
        rect(e, (Quad){{-1, -1, -0.5, -0.5}, 0}, red);
        [e setFrontFacingWinding:MTLWindingCounterClockwise];
        rect(e, (Quad){{0.5, -1, 1, -0.5}, 0}, blue);
        [e setCullMode:MTLCullModeFront];
        rect(e, (Quad){{-0.5, -1, 0, -0.5}, 0}, blue);
        [e setCullMode:MTLCullModeNone];
        // Beyond the far plane: clipped, then clamped.
        rect(e, (Quad){{-0.25, -0.25, 0, 0}, 1.5}, white);
        [e setDepthClipMode:MTLDepthClipModeClamp];
        rect(e, (Quad){{0, -0.25, 0.25, 0}, 1.5}, white);
        [e setDepthClipMode:MTLDepthClipModeClip];
    });
    PIXEL(t, 8, 8, RED);
    PIXEL(t, 20, 20, BLACK);
    PIXEL(t, 56, 4, GREEN);
    PIXEL(t, 40, 4, BLACK);
    PIXEL(t, 8, 56, BLACK);
    PIXEL(t, 56, 56, BLUE);
    PIXEL(t, 24, 56, BLACK);
    PIXEL(t, 28, 36, BLACK);
    PIXEL(t, 36, 36, WHITE);
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setTriangleFillMode:MTLTriangleFillModeLines];
        rect(e, (Quad){{-0.75, -0.75, 0.75, 0.75}, 0}, red);
    });
    CHECK(count(t, RED) > 60 && count(t, RED) < 400, "lines: %lu pixels", count(t, RED));
    static const MTLViewport two[2] = {{0, 0, 32, 32, 0, 1}, {32, 32, 32, 32, 0, 1}};
    static const MTLScissorRect scissors[2] = {{0, 0, 16, 16}, {32, 32, 32, 32}};
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:ports];
        [e setViewports:two count:2];
        [e setScissorRects:scissors count:2];
        [e setFragmentBytes:&green length:sizeof green atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:2];
    });
    CHECK(count(t, GREEN) == 256 + 1024, "two viewports: %lu pixels", count(t, GREEN));
    PIXEL(t, 8, 8, GREEN);
    PIXEL(t, 24, 8, BLACK);
    PIXEL(t, 48, 48, GREEN);

    // Depth bias: coplanar, drawn again with a bias towards the eye.
    id<MTLTexture> z = target(MTLPixelFormatDepth32Float, 64, 64);
    MTLRenderPipelineDescriptor *x = describe(@"rect_vs", @"color_fs", MTLPixelFormatRGBA8Unorm);
    x.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> deep = make(x);
    MTLDepthStencilDescriptor *s = [MTLDepthStencilDescriptor new];
    s.depthCompareFunction = MTLCompareFunctionLess; s.depthWriteEnabled = YES;
    id<MTLDepthStencilState> less = [d newDepthStencilStateWithDescriptor:s];
    MTLRenderPassDescriptor *r = pass(t);
    r.depthAttachment.texture = z;
    r.depthAttachment.loadAction = MTLLoadActionClear;
    r.depthAttachment.clearDepth = 1;
    render(r, ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:deep];
        [e setDepthStencilState:less];
        rect(e, (Quad){{-1, -1, 1, 1}, 0.5}, red);
        [e setDepthBias:-1000 slopeScale:0 clamp:0];
        rect(e, (Quad){{-1, -1, 0, 1}, 0.5}, green);
        [e setDepthBias:0 slopeScale:0 clamp:0];
        rect(e, (Quad){{0, -1, 1, 1}, 0.5}, blue);
    });
    PIXEL(t, 16, 32, GREEN);
    PIXEL(t, 48, 32, RED);
}

// ------------------------------------------------------------------------------------------------ draws and resources
static void draws(void) {
    id<MTLRenderPipelineState> p = simple(@"ids_vs", @"point_fs");
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 64, 64);
    static float points[16][2];
    for (int i = 0; i < 16; i++) { points[i][0] = i * 4 + 0.5f; points[i][1] = 0.5f; }
    static const uint16_t i16[] = {99, 1, 2, 3};
    static const uint32_t i32[] = {99, 99, 4, 5};
    const MTLDrawPrimitivesIndirectArguments da = {1, 2, 6, 3};
    const MTLDrawIndexedPrimitivesIndirectArguments ia = {2, 1, 2, 7, 1};
    id<MTLBuffer> pb = buffer(points, sizeof points), b16 = buffer(i16, sizeof i16), b32 = buffer(i32, sizeof i32);
    #define COLOR(v, i, bv, bi) ((uint32_t)(v) | (uint32_t)(i) << 8 | (uint32_t)(bv) << 16 | (uint32_t)(bi) << 24)
    #define DRAW(...) render(pass(t), ^(id<MTLRenderCommandEncoder> e) { [e setRenderPipelineState:p]; [e setVertexBuffer:pb offset:0 atIndex:0]; __VA_ARGS__; })
    DRAW([e drawPrimitives:MTLPrimitiveTypePoint vertexStart:2 vertexCount:2]);
    PIXEL(t, 8, 0, COLOR(2, 0, 2, 0)); PIXEL(t, 12, 0, COLOR(3, 0, 2, 0));
    DRAW([e drawPrimitives:MTLPrimitiveTypePoint vertexStart:1 vertexCount:1 instanceCount:2 baseInstance:5]);
    PIXEL(t, 4, 0, COLOR(1, 5, 1, 5)); PIXEL(t, 4, 8, COLOR(1, 6, 1, 5));
    DRAW([e drawIndexedPrimitives:MTLPrimitiveTypePoint indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:b16 indexBufferOffset:2]);
    for (int v = 1; v <= 3; v++) PIXEL(t, v * 4, 0, COLOR(v, 0, 0, 0));
    DRAW([e drawIndexedPrimitives:MTLPrimitiveTypePoint indexCount:2 indexType:MTLIndexTypeUInt32 indexBuffer:b32 indexBufferOffset:8 instanceCount:2 baseVertex:3 baseInstance:4]);
    PIXEL(t, 28, 0, COLOR(7, 4, 3, 4)); PIXEL(t, 32, 8, COLOR(8, 5, 3, 4));
    DRAW([e drawPrimitives:MTLPrimitiveTypePoint indirectBuffer:buffer(&da, sizeof da) indirectBufferOffset:0]);
    PIXEL(t, 24, 0, COLOR(6, 3, 6, 3)); PIXEL(t, 24, 8, COLOR(6, 4, 6, 3));
    DRAW([e drawIndexedPrimitives:MTLPrimitiveTypePoint indexType:MTLIndexTypeUInt16 indexBuffer:b16 indexBufferOffset:0 indirectBuffer:buffer(&ia, sizeof ia) indirectBufferOffset:0]);
    PIXEL(t, 36, 0, COLOR(9, 1, 7, 1)); PIXEL(t, 40, 0, COLOR(10, 1, 7, 1));
    CHECK(count(t, BLACK) >= 64 * 64 - 2, "indirect indexed drew %lu pixels", 64 * 64 - count(t, BLACK));
}

static void resources(void) {
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 16, 16);
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:YES];
    id<MTLTexture> src = [d newTextureWithDescriptor:x];
    static const uint32_t l0[4] = {RED, RED, RED, RED}, l1 = GREEN;
    [src replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:l0 bytesPerRow:8];
    [src replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:1 withBytes:&l1 bytesPerRow:4];
    MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
    s.mipFilter = MTLSamplerMipFilterNearest;
    id<MTLSamplerState> sm = [d newSamplerStateWithDescriptor:s];
    id<MTLRenderPipelineState> p = simple(@"rect_vs", @"color_fs"), sampling = simple(@"rect_vs", @"color_fs");
    sampling = simple(@"rect_vs", @"sample_fs");
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:sampling];
        [e setVertexBytes:&whole length:sizeof whole atIndex:0];
        [e setFragmentTexture:src atIndex:0];
        [e setFragmentSamplerState:sm atIndex:0];
        [e setViewport:(MTLViewport){0, 0, 8, 16, 0, 1}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e setFragmentSamplerState:sm lodMinClamp:1 lodMaxClamp:1 atIndex:0];
        [e setViewport:(MTLViewport){8, 0, 8, 16, 0, 1}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    });
    PIXEL(t, 4, 8, RED);
    const BOOL clamps = ![d.name hasPrefix:@"Intel"];      // Apple's Intel driver ignores the encoder's clamps (a sampler's own are honored)
    if (clamps) PIXEL(t, 12, 8, GREEN);
    id<MTLRenderPipelineState> vs = simple(@"sample_vs", @"sampled_fs");
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:vs];
        [e setVertexTexture:src atIndex:1];
        [e setVertexSamplerState:sm lodMinClamp:1 lodMaxClamp:1 atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    });
    if (clamps) PIXEL(t, 8, 8, GREEN);

    // Buffers by offset, a heap, useResource and useHeap, fences and barriers between passes and draws.
    static const Color colors[32] = {[16] = {{0, 0, 1, 1}}};
    MTLHeapDescriptor *h = [MTLHeapDescriptor new];
    h.size = 1 << 20; h.storageMode = MTLStorageModePrivate;
    id<MTLHeap> heap = [d newHeapWithDescriptor:h];
    id<MTLBuffer> held = [heap newBufferWithLength:256 options:MTLResourceStorageModePrivate], cb = buffer(colors, sizeof colors);
    CHECK(held, "heap buffer");
    id<MTLFence> fence = [d newFence];
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:pass(t)];
    [e setRenderPipelineState:p];
    [e useResource:cb usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [e useResource:src usage:MTLResourceUsageRead];
    [e useHeap:heap stages:MTLRenderStageVertex];
    [e setVertexBytes:&whole length:sizeof whole atIndex:0];
    [e setFragmentBuffer:cb offset:0 atIndex:0];
    [e setFragmentBufferOffset:256 atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageVertex];
    [e textureBarrier];
    [e updateFence:fence afterStages:MTLRenderStageFragment];
    [e endEncoding];
    MTLRenderPassDescriptor *r = pass(t);
    r.colorAttachments[0].loadAction = MTLLoadActionLoad;
    e = [c renderCommandEncoderWithDescriptor:r];
    [e waitForFence:fence beforeStages:MTLRenderStageVertex];
    [e setRenderPipelineState:p];
    rect(e, (Quad){{0, -1, 1, 1}, 0}, red);
    [e endEncoding];
    finish(c);
    PIXEL(t, 4, 8, BLUE);
    PIXEL(t, 12, 8, RED);
}

static void parallel(void) {
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 64, 64);
    id<MTLRenderPipelineState> p = simple(@"rect_vs", @"color_fs");
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLParallelRenderCommandEncoder> pe = [c parallelRenderCommandEncoderWithDescriptor:pass(t)];
    CHECK(pe, "parallel encoder");
    id<MTLRenderCommandEncoder> first = [pe renderCommandEncoder], second = [pe renderCommandEncoder];
    // The second is encoded first, and leaves state the first must not get nor give.
    [second setRenderPipelineState:p];
    rect(second, (Quad){{-0.5, -0.5, 0.5, 0.5}, 0}, green);
    [first setRenderPipelineState:p];
    [first setScissorRect:(MTLScissorRect){0, 0, 32, 64}];
    rect(first, whole, red);
    [second endEncoding];
    [first endEncoding];
    [pe endEncoding];
    finish(c);
    PIXEL(t, 4, 4, RED);
    PIXEL(t, 60, 4, BLACK);
    PIXEL(t, 24, 32, GREEN);
    PIXEL(t, 40, 32, GREEN);
}

// ------------------------------------------------------------------------------------------------ the rest of a pipeline
static void stages(void) {
    // A pass with no attachments: the fragments count themselves.
    id<MTLBuffer> n = [d newBufferWithLength:4 options:MTLResourceStorageModeShared];
    memset(n.contents, 0, 4);
    MTLRenderPipelineDescriptor *x = describe(@"rect_vs", @"count_fs", MTLPixelFormatInvalid);
    id<MTLRenderPipelineState> p = make(x);
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.renderTargetWidth = 40; r.renderTargetHeight = 20; r.defaultRasterSampleCount = 1;
    render(r, ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setVertexBytes:&whole length:sizeof whole atIndex:0];
        [e setFragmentBuffer:n offset:0 atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    });
    CHECK(*(uint32_t *)n.contents == 800, "%u fragments", *(uint32_t *)n.contents);

    // No rasterization: the vertex function's writes alone.
    x = describe(@"store_vs", nil, MTLPixelFormatRGBA8Unorm);
    x.rasterizationEnabled = NO;
    p = make(x);
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 16, 16);
    id<MTLBuffer> out = [d newBufferWithLength:64 options:MTLResourceStorageModeShared];
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setVertexBuffer:out offset:0 atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8];
    });
    CHECK(((uint32_t *)out.contents)[7] == 22, "vertex writes: %u", ((uint32_t *)out.contents)[7]);
    PIXEL(t, 8, 8, BLACK);

    // Function constants on both stages.
    MTLFunctionConstantValues *k = [MTLFunctionConstantValues new];
    const float half = 0.5, one = 1;
    const bool yes = true;
    [k setConstantValue:&one type:MTLDataTypeFloat atIndex:0];
    [k setConstantValue:&half type:MTLDataTypeFloat withName:@"scale"];
    [k setConstantValue:&yes type:MTLDataTypeBool atIndex:2];
    NSError *error = nil;
    x = [MTLRenderPipelineDescriptor new];
    x.vertexFunction = [lib newFunctionWithName:@"constant_vs" constantValues:k error:&error];
    x.fragmentFunction = [lib newFunctionWithName:@"constant_fs" constantValues:k error:&error];
    x.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    CHECK(x.vertexFunction && x.fragmentFunction, "specialized: %s", error.localizedDescription.UTF8String);
    p = make(x);
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    });
    PIXEL(t, 8, 8, 0xff00ffffu);
    PIXEL(t, 1, 1, BLACK);

    // The asynchronous variants.
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block id got = nil, reflected = nil;
    [d newRenderPipelineStateWithDescriptor:x completionHandler:^(id<MTLRenderPipelineState> s, NSError *e) { got = s; dispatch_semaphore_signal(done); }];
    CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20e9)) && got, "completion handler");
    [d newRenderPipelineStateWithDescriptor:x options:MTLPipelineOptionArgumentInfo completionHandler:^(id<MTLRenderPipelineState> s, MTLRenderPipelineReflection *f, NSError *e) {
        reflected = f; dispatch_semaphore_signal(done);
    }];
    CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20e9)) && reflected, "completion handler with reflection");
    // A refusal is an error, not a state.
    x = describe(@"rect_vs", @"color_fs", MTLPixelFormatRGBA8Unorm);
    x.vertexFunction = nil;
    printf("note: a pipeline without a vertex function is not tried: Metal's validation asserts on it\n");

    // Framebuffer fetch.
    x = describe(@"rect_vs", @"fetch_fs", MTLPixelFormatRGBA8Unorm);
    p = [d newRenderPipelineStateWithDescriptor:x error:&error];
    if (!p) printf("note: framebuffer fetch: %s\n", error.localizedDescription.UTF8String);
    else {
        render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
            [e setRenderPipelineState:p];
            rect(e, whole, (Color){{0.2, 0, 0, 0}});
            rect(e, whole, (Color){{0.2, 0.4, 0, 0}});
        });
        PIXEL(t, 8, 8, 0xff006666u);
    }
}

static void tessellation(void) {
    MTLRenderPipelineDescriptor *x = describe(@"tess_vs", @"color_fs", MTLPixelFormatRGBA8Unorm);
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat2;
    v.layouts[0].stride = 8; v.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
    x.vertexDescriptor = v;
    id<MTLRenderPipelineState> p = make(x);
    if (!p) return;
    static const float points[] = {-0.5, 0.5, 0.5, 0.5, -0.5, -0.5, 0.5, -0.5};
    const MTLQuadTessellationFactorsHalf f = {{0x4400, 0x4400, 0x4400, 0x4400}, {0x4400, 0x4400}};      // 4.0
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 64, 64);
    render(pass(t), ^(id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:p];
        [e setVertexBuffer:buffer(points, sizeof points) offset:0 atIndex:0];
        [e setFragmentBytes:&green length:sizeof green atIndex:0];
        [e setTessellationFactorBuffer:buffer(&f, sizeof f) offset:0 instanceStride:0];
        [e drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
    });
    CHECK(count(t, GREEN) == 1024, "tessellated quad: %lu pixels", count(t, GREEN));
}

// ------------------------------------------------------------------------------------------------ reflection
static void reflection(void) {
    MTLRenderPipelineDescriptor *x = describe(@"reflect_vs", @"reflect_fs", MTLPixelFormatRGBA8Unorm);
    MTLRenderPipelineReflection *r = nil;
    NSError *error = nil;
    const MTLPipelineOption options = MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:x options:options reflection:&r error:&error];
    CHECK(p && r, "reflection: %s", error.localizedDescription.UTF8String);
    if (!r) return;
    CHECK(r.vertexBindings.count == 2 && r.fragmentBindings.count == 3, "%lu and %lu bindings", r.vertexBindings.count, r.fragmentBindings.count);
    #pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CHECK(r.vertexArguments.count == 2 && r.fragmentArguments.count == 3, "%lu and %lu arguments", r.vertexArguments.count, r.fragmentArguments.count);
    int seen = 0;
    for (id<MTLBinding> b in r.vertexBindings) {
        if (b.type != MTLBindingTypeBuffer) continue;
        id<MTLBufferBinding> bb = (id)b;
        if ([b.name isEqual:@"uniforms"]) {
            seen |= 1;
            CHECK(b.index == 2 && bb.bufferDataType == MTLDataTypeStruct && bb.bufferDataSize == 112 && b.used, "uniforms %lu %lu %lu", b.index, bb.bufferDataType, bb.bufferDataSize);
            MTLStructType *s = bb.bufferStructType;
            MTLStructMember *m = [s memberByName:@"m"], *n = [s memberByName:@"n"], *k = [s memberByName:@"count"];
            CHECK(s.members.count == 4 && m.dataType == MTLDataTypeFloat4x4 && m.offset == 0 && n.offset == 80 && k.offset == 104 && k.dataType == MTLDataTypeUInt,
                  "members %lu %lu %lu %lu", s.members.count, m.dataType, n.offset, k.offset);
            MTLStructMember *a = [n.structType memberByName:@"b"];
            CHECK(a.dataType == MTLDataTypeArray && a.arrayType.arrayLength == 3 && a.arrayType.elementType == MTLDataTypeUInt && a.arrayType.stride == 4, "nested array");
        }
        if ([b.name isEqual:@"positions"]) { seen |= 2; CHECK(b.index == 3 && bb.bufferDataSize == 16 && bb.bufferDataType == MTLDataTypeFloat4, "positions %lu %lu", b.index, bb.bufferDataSize); }
    }
    for (id<MTLBinding> b in r.fragmentBindings) {
        if ([b.name isEqual:@"diffuse"]) {
            seen |= 4;
            CHECK(b.type == MTLBindingTypeTexture && b.index == 4 && [(id<MTLTextureBinding>)b textureType] == MTLTextureType2D && [(id<MTLTextureBinding>)b textureDataType] == MTLDataTypeFloat, "diffuse");
        }
        if ([b.name isEqual:@"smooth"]) { seen |= 8; CHECK(b.type == MTLBindingTypeSampler && b.index == 5, "smooth"); }
        if ([b.name isEqual:@"gain"]) { seen |= 16; CHECK(b.index == 1 && [(id<MTLBufferBinding>)b bufferDataSize] == 4, "gain"); }
    }
    CHECK(seen == 31, "named bindings 0x%x", seen);
    MTLComputePipelineReflection *cr = nil;
    id<MTLComputePipelineState> cp = [d newComputePipelineStateWithFunction:function(@"reflect_cs") options:options reflection:&cr error:&error];
    CHECK(cp && cr, "compute reflection: %s", error.localizedDescription.UTF8String);
    CHECK(cr.bindings.count == 3 && cr.arguments.count == 3, "%lu compute bindings", cr.bindings.count);
    for (id<MTLBinding> b in cr.bindings) {
        if (b.type == MTLBindingTypeBuffer) CHECK(b.index == 0 && [(id<MTLBufferBinding>)b bufferDataSize] == 112, "u");
        if (b.type == MTLBindingTypeTexture) CHECK(b.index == 2 && b.access == MTLBindingAccessWriteOnly, "o %lu %lu", b.index, b.access);
        if (b.type == MTLBindingTypeThreadgroupMemory) CHECK(b.index == 1 && [(id<MTLThreadgroupBinding>)b threadgroupMemoryDataSize] == 4, "scratch");
    }
}

// ------------------------------------------------------------------------------------------------ load, surfaces
static void load(void) {
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 100, 100);
    id<MTLRenderPipelineState> p = simple(@"rect_vs", @"color_fs");
    const int passes_ = 500, draws_ = 100;
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    const uint64_t t0 = mach_absolute_time();
    id<MTLCommandBuffer> last = nil;
    for (int n = 0; n < passes_; n++) {
        @autoreleasepool {
            id<MTLCommandBuffer> c = [q commandBuffer];
            id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:pass(t)];
            [e setRenderPipelineState:p];
            for (int i = 0; i < draws_; i++) {
                const float x = (i % 10) / 5.0f - 1, y = (i / 10) / 5.0f - 1;
                rect(e, (Quad){{x, y, x + 0.2f, y + 0.2f}, 0}, (Color){{((i + n) & 255) / 255.0f, 0, 0, 1}});
            }
            [e endEncoding];
            [c commit];
            last = c;
        }
    }
    [last waitUntilCompleted];
    const double ms = (mach_absolute_time() - t0) * (double)base.numer / base.denom / 1e6;
    CHECK(last.status == MTLCommandBufferStatusCompleted, "load: %s", last.error.localizedDescription.UTF8String);
    printf("load: %d passes of %d draws in %.0f ms, %.3f ms a pass\n", passes_, draws_, ms, ms / passes_);
    NSData *got = read_(t, 0, 0, 0, 4);
    NSUInteger wrong = 0;
    for (int i = 0; i < draws_; i++) wrong += !near(((const uint32_t *)got.bytes)[(99 - (i / 10) * 10 - 5) * 100 + (i % 10) * 10 + 5], BLACK | ((i + passes_ - 1) & 255));
    CHECK(!wrong, "%lu squares of the last pass are wrong", wrong);
}

static void surface(void) {
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @100, (id)kIOSurfaceHeight: @30, (id)kIOSurfaceBytesPerElement: @4,
                                                                (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:100 height:30 mipmapped:NO];
    x.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; x.storageMode = MTLStorageModeManaged;
    id<MTLTexture> t = [d newTextureWithDescriptor:x iosurface:s plane:0];
    CHECK(t, "IOSurface texture");
    id<MTLRenderPipelineState> p = make(describe(@"rect_vs", @"color_fs", MTLPixelFormatBGRA8Unorm));
    MTLRenderPassDescriptor *r = pass(t);
    r.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:r];
    [e setRenderPipelineState:p];
    rect(e, (Quad){{-1, -1, 0, 1}, 0}, red);
    [e endEncoding];
    id<MTLBlitCommandEncoder> b = [c blitCommandEncoder];
    [b synchronizeResource:t];
    [b endEncoding];
    finish(c);
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = IOSurfaceGetBaseAddress(s);
    const size_t row = IOSurfaceGetBytesPerRow(s);
    NSUInteger wrong = 0;
    for (int y = 0; y < 30; y++)
        for (int i = 0; i < 100; i++) wrong += *(const uint32_t *)(base + y * row + i * 4) != (i < 50 ? 0xffff0000u : 0xff0000ffu);      // BGRA bytes
    CHECK(!wrong, "%lu wrong pixels in the surface, first %08x", wrong, *(const uint32_t *)base);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    CFRelease(s);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        d = MTLCreateSystemDefaultDevice();
        setvbuf(stdout, NULL, _IONBF, 0);
        printf("device: %s (%s)\n", d.name.UTF8String, object_getClassName(d));
        q = [d newCommandQueue];
        NSError *e = nil;
        lib = [d newLibraryWithURL:[NSURL fileURLWithPath:@(argc > 1 ? argv[1] : "rt_render_test.metallib")] error:&e];
        if (!lib) { printf("library: %s\n", e.localizedDescription.UTF8String); return 2; }
        const struct { const char *name; void (*run)(void); } parts[] = {{"attributes", attributes}, {"attachments", attachments}, {"depth_stencil", depth_stencil}, {"passes", passes},
            {"multisample", multisample}, {"visibility", visibility}, {"state", state}, {"draws", draws}, {"resources", resources}, {"parallel", parallel}, {"stages", stages},
            {"tessellation", tessellation}, {"reflection", reflection}, {"surface", surface}, {"load", load}};
        for (unsigned i = 0; i < sizeof parts / sizeof *parts; i++) {
            if (argc > 2 && strcmp(argv[2], parts[i].name)) continue;
            const int before = bad;
            printf("%s\n", parts[i].name);
            @autoreleasepool { parts[i].run(); }
            printf("%s: %s\n", parts[i].name, bad == before ? "ok" : "FAILED");
        }
        if (bad) printf("%d FAILED\n", bad); else printf("all passed\n");
        return bad != 0;
    }
}
