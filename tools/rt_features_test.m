// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// The parts of Metal an application may use beyond plain compute and drawing, each tried on the default device and checked against computed values. It is both the inventory behind
// docs/RUNTIME_PLUGIN.md and the test of those parts: a part that is not there prints "no" with the reason, one that answers wrongly prints "WRONG".
//   clang -fobjc-arc -mmacosx-version-min=14.0 -framework Foundation -framework Metal -framework CoreImage -framework CoreGraphics -framework MetalPerformanceShaders rt_features_test.m -o rt_features_test
//   rt_features_test [name...]      each part runs in a process of its own, so that one crash is one line
#import <CoreImage/CoreImage.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/wait.h>

extern char **environ;

static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static NSString *why;       // of a "no"
static int wrong;

#define NO_(...) do { why = [NSString stringWithFormat:__VA_ARGS__]; return 1; } while (0)
#define NEED(c, ...) do { if (!(c)) NO_(__VA_ARGS__); } while (0)
#define SAME(got, want) do { if ((uint64_t)(got) != (uint64_t)(want)) { why = [NSString stringWithFormat:@"line %d: got %llu, want %llu", __LINE__, (uint64_t)(got), (uint64_t)(want)]; return 2; } } while (0)

static id<MTLLibrary> compile(NSString *src, NSError **e) {
    MTLCompileOptions *o = [MTLCompileOptions new];
    o.languageVersion = MTLLanguageVersion3_0;
    return [d newLibraryWithSource:[@"#include <metal_stdlib>\nusing namespace metal;\n" stringByAppendingString:src] options:o error:e];
}
static id<MTLComputePipelineState> kernel(id<MTLLibrary> l, NSString *name, NSError **e) {
    id<MTLFunction> f = [l newFunctionWithName:name];
    return f ? [d newComputePipelineStateWithFunction:f error:e] : nil;
}
static id<MTLBuffer> buffer(NSUInteger n) { return [d newBufferWithLength:n options:MTLResourceStorageModeShared]; }
static id<MTLTexture> texture(MTLPixelFormat pf, NSUInteger w, NSUInteger h, MTLTextureUsage usage, MTLStorageMode mode) {
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:w height:h mipmapped:NO];
    x.usage = usage; x.storageMode = mode;
    return [d newTextureWithDescriptor:x];
}
static int run(id<MTLCommandBuffer> c) {
    [c commit];
    [c waitUntilCompleted];
    if (c.status == MTLCommandBufferStatusCompleted) return 0;
    why = [NSString stringWithFormat:@"command buffer: %@", c.error.localizedDescription];
    return 1;
}
static void dispatch1(id<MTLComputeCommandEncoder> e, NSUInteger n) { [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(n, 1, 1)]; }

// ------------------------------------------------------------------------------------------------------------------------------------------------ argument buffers
static NSString *const argsrc = @
"struct Args { device uint *in [[id(0)]]; texture2d<uint, access::read> t [[id(1)]]; uint k [[id(2)]]; };\n"
"kernel void args(constant Args &a [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) { out[i] = a.in[i] + a.t.read(uint2(i, 0)).x + a.k; }\n";

static int arguments(int how) {
    NSError *e = nil;
    id<MTLLibrary> l = compile(argsrc, &e);
    id<MTLFunction> f = [l newFunctionWithName:@"args"];
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:f error:&e];
    NEED(p, @"pipeline: %@", e.localizedDescription);
    id<MTLBuffer> in = buffer(16), out = buffer(16), ab = buffer(256);
    for (int i = 0; i < 4; i++) ((uint32_t *)in.contents)[i] = 10 * i;
    id<MTLTexture> t = texture(MTLPixelFormatR32Uint, 4, 1, MTLTextureUsageShaderRead, MTLStorageModeShared);
    const uint32_t texels[4] = {1, 2, 3, 4};
    [t replaceRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0 withBytes:texels bytesPerRow:16];
    if (how == 2) {       // Metal 3: the program writes the addresses itself
        struct { uint64_t in; MTLResourceID t; uint32_t k; } *a = ab.contents;
        a->in = in.gpuAddress; a->t = t.gpuResourceID; a->k = 100;
        NEED(a->in && a->t._impl, @"no GPU address or resource ID");
    } else {
        id<MTLArgumentEncoder> enc = nil;
        if (how == 0) enc = [f newArgumentEncoderWithBufferIndex:0];
        else {
            MTLArgumentDescriptor *a0 = [MTLArgumentDescriptor argumentDescriptor]; a0.index = 0; a0.dataType = MTLDataTypePointer; a0.access = MTLBindingAccessReadOnly;
            MTLArgumentDescriptor *a1 = [MTLArgumentDescriptor argumentDescriptor]; a1.index = 1; a1.dataType = MTLDataTypeTexture; a1.textureType = MTLTextureType2D;
            MTLArgumentDescriptor *a2 = [MTLArgumentDescriptor argumentDescriptor]; a2.index = 2; a2.dataType = MTLDataTypeUInt;
            enc = [d newArgumentEncoderWithArguments:@[a0, a1, a2]];
        }
        NEED(enc, @"no argument encoder");
        NEED(enc.encodedLength >= 20 && enc.encodedLength <= 256, @"encodedLength %lu", (unsigned long)enc.encodedLength);
        [enc setArgumentBuffer:ab offset:0];
        [enc setBuffer:in offset:0 atIndex:0];
        [enc setTexture:t atIndex:1];
        *(uint32_t *)[enc constantDataAtIndex:2] = 100;
    }
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [c computeCommandEncoder];
    [ce setComputePipelineState:p];
    [ce setBuffer:ab offset:0 atIndex:0]; [ce setBuffer:out offset:0 atIndex:1];
    [ce useResource:in usage:MTLResourceUsageRead]; [ce useResource:t usage:MTLResourceUsageRead];
    dispatch1(ce, 4);
    [ce endEncoding];
    if (run(c)) return 1;
    for (int i = 0; i < 4; i++) SAME(((uint32_t *)out.contents)[i], 10 * i + i + 1 + 100);
    return 0;
}
static int argumentEncoderOfFunction(void) { return arguments(0); }
static int argumentEncoderOfArguments(void) { return arguments(1); }
static int argumentBufferDirect(void) { return arguments(2); }

// --------------------------------------------------------------------------------------------------------------------------------------------- functions of other kinds
static NSString *const vftsrc = @
"[[visible]] uint addOne(uint x) { return x + 1; }\n"
"[[visible]] uint timesThree(uint x) { return x * 3; }\n"
"kernel void k(device uint *o [[buffer(0)]], visible_function_table<uint(uint)> table [[buffer(1)]], uint i [[thread_position_in_grid]]) { o[i] = table[i & 1](i + 10); }\n";

static int functionTable(void) {
    NSError *e = nil;
    id<MTLLibrary> l = compile(vftsrc, &e);
    NEED(l, @"compile: %@", e.localizedDescription);
    id<MTLFunction> add = [l newFunctionWithName:@"addOne"], mul = [l newFunctionWithName:@"timesThree"];
    MTLComputePipelineDescriptor *x = [MTLComputePipelineDescriptor new];
    x.computeFunction = [l newFunctionWithName:@"k"];
    MTLLinkedFunctions *lf = [MTLLinkedFunctions new];
    lf.functions = @[add, mul];
    x.linkedFunctions = lf;
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithDescriptor:x options:MTLPipelineOptionNone reflection:nil error:&e];
    NEED(p, @"pipeline: %@", e.localizedDescription);
    id<MTLFunctionHandle> ha = [p functionHandleWithFunction:add], hm = [p functionHandleWithFunction:mul];
    NEED(ha && hm, @"no function handle");
    MTLVisibleFunctionTableDescriptor *td = [MTLVisibleFunctionTableDescriptor new];
    td.functionCount = 2;
    id<MTLVisibleFunctionTable> t = [p newVisibleFunctionTableWithDescriptor:td];
    NEED(t, @"no table");
    [t setFunction:ha atIndex:0]; [t setFunction:hm atIndex:1];
    id<MTLBuffer> o = buffer(32);
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [c computeCommandEncoder];
    [ce setComputePipelineState:p];
    [ce setBuffer:o offset:0 atIndex:0];
    [ce setVisibleFunctionTable:t atBufferIndex:1];
    dispatch1(ce, 8);
    [ce endEncoding];
    if (run(c)) return 1;
    for (uint32_t i = 0; i < 8; i++) SAME(((uint32_t *)o.contents)[i], (i & 1) ? (i + 10) * 3 : i + 11);
    return 0;
}

// A fragment shader that calls through a table it links: the colour is the called function's.
static int renderFunctionTable(void) {
    NSError *e = nil;
    id<MTLLibrary> l = compile(@"[[visible]] float4 red() { return float4(1,0,0,1); }\n[[visible]] float4 green() { return float4(0,1,0,1); }\n"
                                "vertex float4 v(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
                                "fragment float4 f(visible_function_table<float4()> t [[buffer(0)]]) { return t[1](); }\n", &e);
    NEED(l, @"library: %@", e.localizedDescription);
    id<MTLFunction> red = [l newFunctionWithName:@"red"], green = [l newFunctionWithName:@"green"];
    MTLLinkedFunctions *lf = [MTLLinkedFunctions new];
    lf.functions = @[red, green];
    MTLRenderPipelineDescriptor *x = [MTLRenderPipelineDescriptor new];
    x.vertexFunction = [l newFunctionWithName:@"v"]; x.fragmentFunction = [l newFunctionWithName:@"f"];
    x.fragmentLinkedFunctions = lf;
    x.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:x error:&e];
    NEED(p, @"pipeline: %@", e.localizedDescription);
    id<MTLFunctionHandle> hr = [p functionHandleWithFunction:red stage:MTLRenderStageFragment], hg = [p functionHandleWithFunction:green stage:MTLRenderStageFragment];
    NEED(hr && hg, @"no function handle");
    MTLVisibleFunctionTableDescriptor *td = [MTLVisibleFunctionTableDescriptor new];
    td.functionCount = 2;
    id<MTLVisibleFunctionTable> t = [p newVisibleFunctionTableWithDescriptor:td stage:MTLRenderStageFragment];
    NEED(t, @"no table");
    [t setFunction:hr atIndex:0]; [t setFunction:hg atIndex:1];
    id<MTLTexture> to = texture(MTLPixelFormatRGBA8Unorm, 4, 4, MTLTextureUsageRenderTarget, MTLStorageModeShared);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = to;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear; pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:pass];
    [re setRenderPipelineState:p];
    [re setFragmentVisibleFunctionTable:t atBufferIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    if (run(c)) return 1;
    uint32_t got = 0;
    [to getBytes:&got bytesPerRow:16 fromRegion:MTLRegionMake2D(1, 1, 1, 1) mipmapLevel:0];
    SAME(got, 0xFF00FF00u);
    return 0;
}

static int linkedFunctions(void) {
    NSError *e = nil;
    id<MTLLibrary> l = compile(@"[[visible]] uint twice(uint x) { return x * 2; }\n"
                               "[[visible]] uint twice(uint x);\n"
                               "kernel void k(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = twice(i + 1); }\n", &e);
    if (!l) l = compile(@"extern \"C\" [[visible]] uint twice(uint x);\nkernel void k(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = twice(i + 1); }\n", &e);
    NEED(l, @"compile: %@", e.localizedDescription);
    id<MTLLibrary> other = compile(@"extern \"C\" [[visible]] uint twice(uint x) { return x * 2; }\n", &e);
    id<MTLLibrary> user = compile(@"extern \"C\" [[visible]] uint twice(uint x);\nkernel void k(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = twice(i + 1); }\n", &e);
    NEED(user && other, @"compile: %@", e.localizedDescription);
    MTLComputePipelineDescriptor *x = [MTLComputePipelineDescriptor new];
    x.computeFunction = [user newFunctionWithName:@"k"];
    MTLLinkedFunctions *lf = [MTLLinkedFunctions new];
    lf.functions = @[[other newFunctionWithName:@"twice"]];
    x.linkedFunctions = lf;
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithDescriptor:x options:MTLPipelineOptionNone reflection:nil error:&e];
    NEED(p, @"pipeline: %@", e.localizedDescription);
    id<MTLBuffer> o = buffer(32);
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [c computeCommandEncoder];
    [ce setComputePipelineState:p]; [ce setBuffer:o offset:0 atIndex:0];
    dispatch1(ce, 8);
    [ce endEncoding];
    if (run(c)) return 1;
    for (uint32_t i = 0; i < 8; i++) SAME(((uint32_t *)o.contents)[i], (i + 1) * 2);
    return 0;
}

static int stitched(void) {
    NSError *e = nil;
    id<MTLLibrary> l = compile(@"[[stitchable]] float addf(float a, float b) { return a + b; }\n"
                               "[[stitchable]] float loadf(const device float *p) { return *p; }\n"
                               "[[stitchable]] void storef(device float *p, float v) { *p = v; }\n", &e);
    NEED(l, @"compile: %@", e.localizedDescription);
    MTLFunctionStitchingInputNode *a = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:0], *o = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:1];
    MTLFunctionStitchingFunctionNode *load = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"loadf" arguments:@[a] controlDependencies:@[]];
    MTLFunctionStitchingFunctionNode *add = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"addf" arguments:@[load, load] controlDependencies:@[]];
    MTLFunctionStitchingFunctionNode *store = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"storef" arguments:@[o, add] controlDependencies:@[]];
    MTLFunctionStitchingGraph *g = [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"graph" nodes:@[load, add] outputNode:store attributes:@[]];
    MTLStitchedLibraryDescriptor *sd = [MTLStitchedLibraryDescriptor new];
    sd.functions = @[[l newFunctionWithName:@"addf"], [l newFunctionWithName:@"loadf"], [l newFunctionWithName:@"storef"]];
    sd.functionGraphs = @[g];
    id<MTLLibrary> s = [d newLibraryWithStitchedDescriptor:sd error:&e];
    NEED(s, @"stitched library: %@", e.localizedDescription);
    id<MTLFunction> gf = [s newFunctionWithName:@"graph"];
    NEED(gf, @"no stitched function");
    // Stitched functions are visible functions: a kernel calls this one through a table.
    id<MTLLibrary> k = compile(@"using F = void(const device float *, device float *);\n"
                               "kernel void k(visible_function_table<void(const device float *, device float *)> t [[buffer(2)]], const device float *a [[buffer(0)]], device float *o [[buffer(1)]]) { t[0](a, o); }\n", &e);
    NEED(k, @"compile: %@", e.localizedDescription);
    MTLComputePipelineDescriptor *x = [MTLComputePipelineDescriptor new];
    x.computeFunction = [k newFunctionWithName:@"k"];
    MTLLinkedFunctions *lf = [MTLLinkedFunctions new];
    lf.functions = @[gf];
    x.linkedFunctions = lf;
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithDescriptor:x options:MTLPipelineOptionNone reflection:nil error:&e];
    NEED(p, @"pipeline: %@", e.localizedDescription);
    MTLVisibleFunctionTableDescriptor *td = [MTLVisibleFunctionTableDescriptor new];
    td.functionCount = 1;
    id<MTLVisibleFunctionTable> t = [p newVisibleFunctionTableWithDescriptor:td];
    NEED(t, @"no table");
    [t setFunction:[p functionHandleWithFunction:gf] atIndex:0];
    id<MTLBuffer> in = buffer(4), out = buffer(4);
    *(float *)in.contents = 21;
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [c computeCommandEncoder];
    [ce setComputePipelineState:p]; [ce setBuffer:in offset:0 atIndex:0]; [ce setBuffer:out offset:0 atIndex:1]; [ce setVisibleFunctionTable:t atBufferIndex:2];
    dispatch1(ce, 1);
    [ce endEncoding];
    if (run(c)) return 1;
    SAME(*(float *)out.contents, 42);
    return 0;
}

static int dynamicLibrary(void) {
    NEED(d.supportsDynamicLibraries, @"supportsDynamicLibraries is NO");
    NSError *e = nil;
    MTLCompileOptions *o = [MTLCompileOptions new];
    o.libraryType = MTLLibraryTypeDynamic;
    o.installName = @"@executable_path/rn_dyl.metallib";
    id<MTLLibrary> l = [d newLibraryWithSource:@"extern \"C\" unsigned int thrice(unsigned int x) { return x * 3; }\n" options:o error:&e];
    NEED(l, @"compile: %@", e.localizedDescription);
    NEED([d newDynamicLibrary:l error:&e], @"newDynamicLibrary: %@", e.localizedDescription);
    NO_(@"made, but linking it is not tried here");
}
static int binaryArchive(void) {
    NSError *e = nil;
    id<MTLBinaryArchive> a = [d newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&e];
    NEED(a, @"%@", e.localizedDescription ?: @"nil");
    MTLComputePipelineDescriptor *x = [MTLComputePipelineDescriptor new];
    x.computeFunction = [compile(@"kernel void k(device uint *o [[buffer(0)]]) { o[0] = 1; }\n", &e) newFunctionWithName:@"k"];
    NEED([a addComputePipelineFunctionsWithDescriptor:x error:&e], @"add: %@", e.localizedDescription);
    NEED([a serializeToURL:[NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"rn.binarchive"]] error:&e], @"serialize: %@", e.localizedDescription);
    return 0;
}

// ------------------------------------------------------------------------------------------------------------------------------------------ indirect command buffers
static int indirectCompute(void) {
    NSError *e = nil;
    id<MTLComputePipelineState> p = nil;
    MTLComputePipelineDescriptor *x = [MTLComputePipelineDescriptor new];
    x.computeFunction = [compile(@"kernel void k(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i * 7; }\n", &e) newFunctionWithName:@"k"];
    x.supportIndirectCommandBuffers = YES;
    p = [d newComputePipelineStateWithDescriptor:x options:MTLPipelineOptionNone reflection:nil error:&e];
    NEED(p, @"pipeline: %@", e.localizedDescription);
    MTLIndirectCommandBufferDescriptor *i = [MTLIndirectCommandBufferDescriptor new];
    i.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads; i.inheritPipelineState = YES; i.maxKernelBufferBindCount = 1;
    id<MTLIndirectCommandBuffer> icb = [d newIndirectCommandBufferWithDescriptor:i maxCommandCount:2 options:0];
    NEED(icb, @"no indirect command buffer");
    id<MTLBuffer> o = buffer(32);
    id<MTLIndirectComputeCommand> cmd = [icb indirectComputeCommandAtIndex:0];
    [cmd setKernelBuffer:o offset:0 atIndex:0];
    [cmd concurrentDispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [c computeCommandEncoder];
    [ce setComputePipelineState:p];
    [ce useResource:o usage:MTLResourceUsageWrite];
    [ce executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
    [ce endEncoding];
    if (run(c)) return 1;
    for (uint32_t k = 0; k < 8; k++) SAME(((uint32_t *)o.contents)[k], k * 7);
    return 0;
}

static NSString *const trisrc = @
"struct V { float4 p [[position]]; };\n"
"vertex V vs(uint i [[vertex_id]], constant float &z [[buffer(0)]]) { const float2 p[3] = {{-1,-1},{3,-1},{-1,3}}; return {float4(p[i], z, 1)}; }\n"
"fragment float4 fs() { return float4(1, 0, 0, 1); }\n";

// A target of 4 x 4 cleared black, drawn into by `draw`; the middle pixel is left in *pixel.
static int drawn(MTLRenderPipelineDescriptor *x, MTLPixelFormat depth, double clearDepth, void (^draw)(id<MTLRenderCommandEncoder>, id<MTLRenderPipelineState>), uint32_t *pixel, BOOL icb) {
    NSError *e = nil;
    x.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    x.depthAttachmentPixelFormat = depth;
    x.supportIndirectCommandBuffers = icb;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:x error:&e];
    NEED(p, @"pipeline: %@", e.localizedDescription);
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 4, 4, MTLTextureUsageRenderTarget, MTLStorageModeShared);
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor new];
    r.colorAttachments[0].texture = t; r.colorAttachments[0].loadAction = MTLLoadActionClear; r.colorAttachments[0].storeAction = MTLStoreActionStore;
    r.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    if (depth) {
        r.depthAttachment.texture = texture(depth, 4, 4, MTLTextureUsageRenderTarget, MTLStorageModePrivate);
        r.depthAttachment.loadAction = MTLLoadActionClear; r.depthAttachment.clearDepth = clearDepth;
    }
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:r];
    NEED(re, @"no encoder");
    draw(re, p);
    [re endEncoding];
    if (run(c)) return 1;
    [t getBytes:pixel bytesPerRow:16 fromRegion:MTLRegionMake2D(2, 2, 1, 1) mipmapLevel:0];
    return 0;
}
static MTLRenderPipelineDescriptor *triangle(void) {
    NSError *e = nil;
    id<MTLLibrary> l = compile(trisrc, &e);
    MTLRenderPipelineDescriptor *x = [MTLRenderPipelineDescriptor new];
    x.vertexFunction = [l newFunctionWithName:@"vs"]; x.fragmentFunction = [l newFunctionWithName:@"fs"];
    return x;
}

static int indirectRender(void) {
    MTLIndirectCommandBufferDescriptor *i = [MTLIndirectCommandBufferDescriptor new];
    i.commandTypes = MTLIndirectCommandTypeDraw; i.inheritPipelineState = YES; i.maxVertexBufferBindCount = 1;
    id<MTLIndirectCommandBuffer> icb = [d newIndirectCommandBufferWithDescriptor:i maxCommandCount:1 options:0];
    NEED(icb, @"no indirect command buffer");
    id<MTLBuffer> z = buffer(4);
    *(float *)z.contents = 0;
    id<MTLIndirectRenderCommand> cmd = [icb indirectRenderCommandAtIndex:0];
    [cmd setVertexBuffer:z offset:0 atIndex:0];
    [cmd drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    uint32_t px = 0;
    int r = drawn(triangle(), MTLPixelFormatInvalid, 1, ^(id<MTLRenderCommandEncoder> re, id<MTLRenderPipelineState> p) {
        [re setRenderPipelineState:p];
        [re useResource:z usage:MTLResourceUsageRead];
        [re executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
    }, &px, YES);
    if (r) return r;
    SAME(px, 0xff0000ffu);
    return 0;
}

static int depthBounds(void) {
    uint32_t px = 0;
    // The buffer holds 1.0 where the triangle lands, outside the bounds: nothing may be drawn.
    int r = drawn(triangle(), MTLPixelFormatDepth32Float, 1, ^(id<MTLRenderCommandEncoder> re, id<MTLRenderPipelineState> p) {
        [re setRenderPipelineState:p];
        [re setDepthTestMinBound:0 maxBound:0.5];
        float z = 0;
        [re setVertexBytes:&z length:4 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }, &px, NO);
    if (r) return r;
    NEED(px == 0xff000000u, @"the bounds are ignored: the triangle was drawn");
    return 0;
}

static int amplification(void) {
    NEED([d supportsVertexAmplificationCount:2], @"supportsVertexAmplificationCount:2 is NO");
    return 0;
}

static int meshDraw(int how) {
    NSError *e = nil;
    id<MTLLibrary> l = compile(@"struct V { float4 p [[position]]; };\n"
        "struct P { float shift; };\n"
        "using M = metal::mesh<V, void, 3, 1, metal::topology::triangle>;\n"
        "[[object]] void os(object_data P &p [[payload]], mesh_grid_properties g) { p.shift = 0; g.set_threadgroups_per_grid(uint3(1)); }\n"
        "[[mesh]] void ms(M m) { const float2 c[3] = {{-1,-1},{3,-1},{-1,3}}; m.set_primitive_count(1); for (uint i = 0; i < 3; i++) { m.set_vertex(i, V{float4(c[i], 0, 1)}); m.set_index(i, i); } }\n"
        "fragment float4 fs() { return float4(0, 1, 0, 1); }\n", &e);
    NEED(l, @"compile: %@", e.localizedDescription);
    MTLMeshRenderPipelineDescriptor *x = [MTLMeshRenderPipelineDescriptor new];
    if (how) x.objectFunction = [l newFunctionWithName:@"os"];
    x.meshFunction = [l newFunctionWithName:@"ms"]; x.fragmentFunction = [l newFunctionWithName:@"fs"];
    x.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithMeshDescriptor:x options:MTLPipelineOptionNone reflection:nil error:&e];
    NEED(p, @"pipeline: %@", e.localizedDescription);
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 4, 4, MTLTextureUsageRenderTarget, MTLStorageModeShared);
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor new];
    r.colorAttachments[0].texture = t; r.colorAttachments[0].loadAction = MTLLoadActionClear; r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:r];
    [re setRenderPipelineState:p];
    [re drawMeshThreadgroups:MTLSizeMake(1, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
    [re endEncoding];
    if (run(c)) return 1;
    uint32_t px = 0;
    [t getBytes:&px bytesPerRow:16 fromRegion:MTLRegionMake2D(2, 2, 1, 1) mipmapLevel:0];
    SAME(px, 0xff00ff00u);
    return 0;
}
static int mesh(void) { return meshDraw(0); }
static int meshWithObject(void) { return meshDraw(1); }

// ------------------------------------------------------------------------------------------------------------------------------------------------ residency, IO, memory
// A surface texture with ShaderWrite usage that the kernel only reads: what the CPU writes into the surface while the command buffer waits must survive it.
static int surfaceOnlyRead(void) {
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @64, (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    NEED(s, @"no surface");
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    x.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> t = [d newTextureWithDescriptor:x iosurface:s plane:0];
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void first(texture2d<float> t [[texture(0)]], device float4 *out [[buffer(0)]]) { out[0] = t.read(uint2(0, 0)); }" options:nil error:&e];
    id<MTLComputePipelineState> p = kernel(l, @"first", &e);
    NEED(t && p, @"%@", e.localizedDescription ?: @"no texture");
    IOSurfaceLock(s, 0, NULL); memset(IOSurfaceGetBaseAddress(s), 0x11, IOSurfaceGetAllocSize(s)); IOSurfaceUnlock(s, 0, NULL);
    id<MTLSharedEvent> gate = [d newSharedEvent];
    id<MTLBuffer> out = buffer(16);
    id<MTLCommandBuffer> c = [q commandBuffer];
    [c encodeWaitForEvent:gate value:1];
    id<MTLComputeCommandEncoder> enc = [c computeCommandEncoder];
    [enc setComputePipelineState:p]; [enc setTexture:t atIndex:0]; [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [c commit];
    usleep(200000);
    IOSurfaceLock(s, 0, NULL); memset(IOSurfaceGetBaseAddress(s), 0x22, IOSurfaceGetAllocSize(s)); IOSurfaceUnlock(s, 0, NULL);
    gate.signaledValue = 1;
    [c waitUntilCompleted];
    NEED(c.status == MTLCommandBufferStatusCompleted, @"command buffer: %@", c.error.localizedDescription);
    usleep(200000);
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const uint32_t now = *(const uint32_t *)IOSurfaceGetBaseAddress(s);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    CFRelease(s);
    SAME(now, 0x22222222);
    return 0;
}
// Function constants of a library compiled from source.
static int sourceConstants(void) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"constant int k [[function_constant(0)]]; kernel void set(device int *out [[buffer(0)]]) { out[0] = is_function_constant_defined(k) ? k : 7; }"
                                       options:nil error:&e];
    NEED(l, @"%@", e.localizedDescription);
    for (int want = 5; want <= 9; want += 4) {
        MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
        [v setConstantValue:&want type:MTLDataTypeInt atIndex:0];
        id<MTLFunction> f = [l newFunctionWithName:@"set" constantValues:v error:&e];
        NEED(f, @"%@", e.localizedDescription);
        id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:f error:&e];
        NEED(p, @"%@", e.localizedDescription);
        id<MTLBuffer> out = buffer(4);
        id<MTLCommandBuffer> c = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [c computeCommandEncoder];
        [enc setComputePipelineState:p]; [enc setBuffer:out offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        if (run(c)) return 1;
        SAME(*(int *)out.contents, want);
    }
    return 0;
}
static int residency(void) {
    NEED([d respondsToSelector:@selector(newResidencySetWithDescriptor:error:)], @"no residency sets");
    NSError *e = nil;
    if (@available(macOS 15.0, *)) {
        id<MTLResidencySet> s = [d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&e];
        NEED(s, @"%@", e.localizedDescription ?: @"nil");
        id<MTLBuffer> b = buffer(65536);
        [s addAllocation:b];
        [s commit];
        SAME(s.allocationCount, 1);
        NEED(s.allocatedSize >= 65536, @"allocatedSize %llu", s.allocatedSize);
        [q addResidencySet:s];
        id<MTLCommandBuffer> c = [q commandBuffer];
        [c useResidencySet:s];
        if (run(c)) return 1;
        [q removeResidencySet:s];
    }
    return 0;
}
static int ioQueue(void) {
    NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:@"rn_io_test.bin"];
    NSMutableData *data = [NSMutableData dataWithLength:65536];
    for (NSUInteger i = 0; i < data.length / 4; i++) ((uint32_t *)data.mutableBytes)[i] = (uint32_t)i;
    [data writeToFile:path atomically:YES];
    NSError *e = nil;
    if (@available(macOS 13.0, *)) {
        id<MTLIOFileHandle> f = [d newIOFileHandleWithURL:[NSURL fileURLWithPath:path] error:&e];
        NEED(f, @"file handle: %@", e.localizedDescription);
        id<MTLIOCommandQueue> io = [d newIOCommandQueueWithDescriptor:[MTLIOCommandQueueDescriptor new] error:&e];
        NEED(io, @"queue: %@", e.localizedDescription);
        id<MTLBuffer> b = buffer(65536);
        id<MTLIOCommandBuffer> c = [io commandBuffer];
        [c loadBuffer:b offset:0 size:65536 sourceHandle:f sourceHandleOffset:0];
        [c commit];
        [c waitUntilCompleted];
        NEED(c.status == MTLIOStatusComplete, @"status %ld: %@", (long)c.status, c.error.localizedDescription);
        SAME(((uint32_t *)b.contents)[1234], 1234);
    }
    return 0;
}
static int memoryFigures(void) {
    NEED(d.recommendedMaxWorkingSetSize > (1ull << 30), @"recommendedMaxWorkingSetSize %llu", d.recommendedMaxWorkingSetSize);
    fprintf(stderr, "recommendedMaxWorkingSetSize %llu, maxBufferLength %lu\n", d.recommendedMaxWorkingSetSize, (unsigned long)d.maxBufferLength);
    const NSUInteger before = d.currentAllocatedSize;
    id<MTLBuffer> b = [d newBufferWithLength:64 << 20 options:MTLResourceStorageModePrivate];
    const NSUInteger after = d.currentAllocatedSize;
    NEED(after >= before + (64 << 20), @"currentAllocatedSize %lu then %lu after 64 MB", (unsigned long)before, (unsigned long)after);
    NEED(b.allocatedSize >= 64 << 20, @"allocatedSize %lu", (unsigned long)b.allocatedSize);
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 1024, 1024, MTLTextureUsageShaderRead, MTLStorageModePrivate);
    NEED(t.allocatedSize >= 4 << 20, @"texture allocatedSize %lu", (unsigned long)t.allocatedSize);
    return 0;
}
static int counters(void) {
    MTLTimestamp cpu = 0, gpu = 0;
    [d sampleTimestamps:&cpu gpuTimestamp:&gpu];
    NEED(cpu && gpu, @"sampleTimestamps answers %llu %llu", cpu, gpu);
    NEED(d.counterSets.count, @"no counter sets");
    return 0;
}
static int sparse(void) {
    MTLHeapDescriptor *h = [MTLHeapDescriptor new];
    h.type = MTLHeapTypeSparse; h.storageMode = MTLStorageModePrivate; h.size = 4 << 20;
    NEED(d.sparseTileSizeInBytes && [d newHeapWithDescriptor:h], @"no sparse heap");
    return 0;
}
static int raytracing(void) {
    NEED(d.supportsRaytracing, @"supportsRaytracing is NO");
    return 0;
}
static int metal4(void) {
    NEED([d respondsToSelector:sel_registerName("newMTL4CommandQueue")] && [d supportsFamily:(MTLGPUFamily)5002], @"no Metal 4");
    return 0;
}
static int formats(void) {
    const MTLPixelFormat all[] = {1, 10, 11, 12, 13, 14, 20, 22, 23, 24, 25, 30, 31, 32, 33, 34, 40, 41, 42, 43, 53, 54, 55, 60, 62, 63, 64, 65, 70, 71, 72, 73, 74, 80, 81, 90, 91, 92, 93, 94,
                                  103, 104, 105, 110, 112, 113, 114, 115, 123, 124, 125, 130, 131, 132, 133, 134, 135, 140, 141, 142, 143, 150, 151, 152, 153,   
                                  240, 241, 250, 252, 253, 255, 260, 261};
    NSMutableString *none = [NSMutableString new];
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        @autoreleasepool {
            MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:all[i] width:16 height:16 mipmapped:NO];
            x.storageMode = MTLStorageModePrivate; x.usage = MTLTextureUsageShaderRead;
            @try { if (![d newTextureWithDescriptor:x]) [none appendFormat:@" %lu", (unsigned long)all[i]]; } @catch (NSException *ex) { [none appendFormat:@" %lu!", (unsigned long)all[i]]; }
        }
    }
    NEED(!none.length, @"no texture of MTLPixelFormat%@", none);
    return 0;
}
static int msaa(void) {
    NEED([d supportsTextureSampleCount:4] && [d supportsTextureSampleCount:2], @"2 or 4 samples refused");
    return 0;
}

// --------------------------------------------------------------------------------------------------------------------------------------------------- the frameworks
static int coreImage(void) {
    CIContext *ctx = [CIContext contextWithMTLDevice:d options:@{kCIContextWorkingColorSpace: NSNull.null}];
    CIImage *i = [CIImage imageWithColor:[CIColor colorWithRed:0.25 green:0.5 blue:0.75]];
    i = [[i imageByCroppingToRect:CGRectMake(0, 0, 64, 64)] imageByApplyingFilter:@"CIColorInvert"];
    i = [[i imageByApplyingGaussianBlurWithSigma:2] imageByCroppingToRect:CGRectMake(16, 16, 32, 32)];
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget, MTLStorageModeShared);
    id<MTLCommandBuffer> c = [q commandBuffer];
    [ctx render:i toMTLTexture:t commandBuffer:c bounds:CGRectMake(16, 16, 32, 32) colorSpace:(CGColorSpaceRef)CFAutorelease(CGColorSpaceCreateDeviceRGB())];
    if (run(c)) return 1;
    uint8_t px[4] = {0};
    [t getBytes:px bytesPerRow:128 fromRegion:MTLRegionMake2D(16, 16, 1, 1) mipmapLevel:0];
    NEED(abs(px[0] - 191) < 4 && abs(px[1] - 128) < 4 && abs(px[2] - 64) < 4, @"pixel %d %d %d, want 191 128 64", px[0], px[1], px[2]);
    return 0;
}
static int mps(void) {
    NEED(MPSSupportsMTLDevice(d), @"MPSSupportsMTLDevice is NO");
    id<MTLTexture> a = texture(MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead, MTLStorageModeShared);
    id<MTLTexture> b = texture(MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, MTLStorageModeShared);
    uint32_t *p = malloc(64 * 64 * 4);
    for (int i = 0; i < 64 * 64; i++) p[i] = 0xff804020u;
    [a replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:p bytesPerRow:256];
    MPSImageGaussianBlur *blur = [[MPSImageGaussianBlur alloc] initWithDevice:d sigma:3];
    blur.edgeMode = MPSImageEdgeModeClamp;
    id<MTLCommandBuffer> c = [q commandBuffer];
    [blur encodeToCommandBuffer:c sourceTexture:a destinationTexture:b];
    int r = run(c);
    if (!r) [b getBytes:p bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
    const uint32_t got = p[32 * 64 + 32];
    free(p);
    if (r) return 1;
    NEED(abs((int)(got & 255) - 0x20) < 3 && abs((int)((got >> 16) & 255) - 0x80) < 3, @"pixel %08x, want ff804020", got);
    return 0;
}

static const struct { const char *name; int (*f)(void); } parts[] = {
    {"argument-encoder-function", argumentEncoderOfFunction}, {"argument-encoder-arguments", argumentEncoderOfArguments}, {"argument-buffer-direct", argumentBufferDirect},
    {"visible-function-table", functionTable}, {"linked-functions", linkedFunctions}, {"render-function-table", renderFunctionTable}, {"stitched-functions", stitched}, {"dynamic-library", dynamicLibrary},
    {"binary-archive", binaryArchive}, {"indirect-compute", indirectCompute}, {"indirect-render", indirectRender}, {"depth-bounds", depthBounds},
    {"vertex-amplification", amplification}, {"mesh-draw", mesh}, {"mesh-object-draw", meshWithObject}, {"residency-set", residency}, {"source-constants", sourceConstants}, {"surface-only-read", surfaceOnlyRead}, {"io-queue", ioQueue},
    {"memory-figures", memoryFigures}, {"counters", counters}, {"sparse", sparse}, {"raytracing", raytracing}, {"metal4", metal4}, {"pixel-formats", formats},
    {"msaa", msaa}, {"core-image", coreImage}, {"mps", mps}};

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        if (argc > 2 && !strcmp(argv[1], "--one")) {
            d = MTLCreateSystemDefaultDevice();
            if (!d) { printf("%-28s no     no Metal device\n", argv[2]); return 1; }
            q = [d newCommandQueue];
            for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
                if (strcmp(argv[2], parts[i].name)) continue;
                int r = 1;
                @try { r = parts[i].f(); } @catch (NSException *ex) { why = [NSString stringWithFormat:@"exception: %@", ex.reason]; }
                why = [why stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
                if (why.length > 150) why = [why substringToIndex:150];
                printf("%-28s %-6s %s\n", parts[i].name, r == 0 ? "ok" : r == 1 ? "no" : "WRONG", r ? why.UTF8String : "");
                return r;
            }
            return 1;
        }
        char self_[4096];
        uint32_t n = sizeof self_;
        _NSGetExecutablePath(self_, &n);
        for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
            BOOL wanted = argc < 2;
            for (int a = 1; a < argc; a++) wanted |= !strcmp(argv[a], parts[i].name);
            if (!wanted) continue;
            char *av[] = {self_, "--one", (char *)parts[i].name, NULL};
            pid_t pid;
            int status = 0;
            if (posix_spawn(&pid, self_, NULL, NULL, av, environ)) { printf("%-28s no     cannot start\n", parts[i].name); wrong++; continue; }
            // 60 s each: a part that hangs is one line, not the end of the run.
            int waited = 0;
            while (waitpid(pid, &status, WNOHANG) == 0 && waited < 600) { usleep(100000); waited++; }
            if (waited >= 600) { kill(pid, SIGKILL); waitpid(pid, &status, 0); printf("%-28s no     hung for 60 s\n", parts[i].name); wrong++; }
            else if (WIFSIGNALED(status)) { printf("%-28s no     crashed, signal %d\n", parts[i].name, WTERMSIG(status)); wrong++; }
            else wrong += WEXITSTATUS(status) != 0;
        }
        printf("%d not ok\n", wrong);
    }
    return 0;
}
