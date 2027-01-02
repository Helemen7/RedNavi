// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 Felipe Eliseu and RedNavi contributors

// Textures over IOSurfaces that are only read and ones that are written, mixed in one encoder: what shaders write has to reach the surface's memory, whatever was bound before, and what
// they only read must not be written back over the CPU's own bytes. Every surface and every picture is checked with the CPU.
//   clang -fobjc-arc -mmacosx-version-min=14.0 -framework Foundation -framework Metal -framework IOSurface rt_surface_writes_test.m -o rt_surface_writes_test
//   rt_surface_writes_test      a build that is not installed: with tools/rt_redirect.m
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

static NSString *const source = @"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct V { float4 p [[position]]; float4 c [[flat]]; };\n"
"static V at(uint i, float4 c) { float2 a = float2((i << 1) & 2, i & 2); return {float4(a * 2 - 1, 0, 1), c}; }\n"
"vertex V corner(uint i [[vertex_id]]) { return at(i, 0); }\n"
"vertex V cornerReads(uint i [[vertex_id]], texture2d<float> t [[texture(0)]]) { return at(i, t.read(uint2(1, 1))); }\n"
"vertex V cornerWrites(uint i [[vertex_id]], texture2d<float, access::write> t [[texture(0)]], constant float4 &c [[buffer(0)]]) { t.write(c, uint2(i, 1)); return at(i, c); }\n"
"fragment float4 reads(V v [[stage_in]], texture2d<float> t [[texture(0)]]) { return t.read(uint2(v.p.xy)); }\n"
"fragment float4 writes(V v [[stage_in]], texture2d<float, access::write> t [[texture(0)]], constant float4 &c [[buffer(0)]]) { t.write(c, uint2(v.p.xy)); return v.c; }\n"
"fragment float4 readsWrites(V v [[stage_in]], texture2d<float> t [[texture(0)]], texture2d<float, access::write> o [[texture(1)]], constant float4 &c [[buffer(0)]]) {\n"
"    o.write(c, uint2(v.p.xy)); return t.read(uint2(v.p.xy)); }\n"
"fragment float4 writesHigh(V v [[stage_in]], texture2d<float, access::write> t [[texture(100)]], constant float4 &c [[buffer(0)]]) { t.write(c, uint2(v.p.xy)); return c; }\n"
"kernel void kreads(texture2d<float> t [[texture(0)]], device float4 *o [[buffer(1)]], uint2 i [[thread_position_in_grid]]) { if (all(i == 1)) *o = t.read(i); }\n"
"kernel void kwrites(texture2d<float, access::write> t [[texture(0)]], constant float4 &c [[buffer(0)]], uint2 i [[thread_position_in_grid]]) { t.write(c, i); }\n"
"kernel void kreadsWrites(texture2d<float> t [[texture(0)]], texture2d<float, access::write> w [[texture(1)]], constant float4 &c [[buffer(0)]], device float4 *o [[buffer(1)]],\n"
"    uint2 i [[thread_position_in_grid]]) { w.write(c, i); if (all(i == 1)) *o = t.read(i); }\n"
"kernel void kwritesHigh(texture2d<float, access::write> t [[texture(100)]], constant float4 &c [[buffer(0)]], uint2 i [[thread_position_in_grid]]) { t.write(c, i); }\n"
"struct A { texture2d<float, access::write> t; };\n"
"kernel void kwritesArgument(constant A &a [[buffer(2)]], constant float4 &c [[buffer(0)]], uint2 i [[thread_position_in_grid]]) { a.t.write(c, i); }\n";

enum { R = MTLTextureUsageShaderRead, W = MTLTextureUsageShaderWrite, RW = R | W, N = 64 };
static const uint32_t red = 0xffff0000, green = 0xff00ff00, blue = 0xff0000ff, grey = 0xff336699, old = 0xff111111;
static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLLibrary> l;
static int bad, checks;

static IOSurfaceRef surface(uint32_t fill) {
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(N), (id)kIOSurfaceHeight: @(N), (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    IOSurfaceLock(s, 0, NULL); memset_pattern4(IOSurfaceGetBaseAddress(s), &fill, IOSurfaceGetAllocSize(s)); IOSurfaceUnlock(s, 0, NULL);
    return s;
}
static uint32_t pixel(IOSurfaceRef s, size_t x, size_t y) {
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const uint32_t v = *(const uint32_t *)((const char *)IOSurfaceGetBaseAddress(s) + y * IOSurfaceGetBytesPerRow(s) + x * 4);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    return v;
}
static id<MTLTexture> over(IOSurfaceRef s, MTLTextureUsage usage) {
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:N height:N mipmapped:NO];
    x.usage = usage;
    return s ? [d newTextureWithDescriptor:x iosurface:s plane:0] : [d newTextureWithDescriptor:x];
}
static void sees(const char *test, const char *what, uint32_t is, uint32_t want) {
    checks++;
    if (is != want) { bad++; printf("WRONG %s: %s is %08x, not %08x\n", test, what, is, want); }
}
typedef struct { float v[4]; } Color;
static Color color(uint32_t c) { return (Color){{(c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, 1}}; }
static uint32_t bytes(const float *v) { return 0xff000000 | (uint32_t)lrintf(v[0] * 255) << 16 | (uint32_t)lrintf(v[1] * 255) << 8 | (uint32_t)lrintf(v[2] * 255); }

// A new one each time: the first use of a pipeline is part of what is tested.
static id<MTLRenderPipelineState> render(NSString *vertex, NSString *fragment) {
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [l newFunctionWithName:vertex]; p.fragmentFunction = [l newFunctionWithName:fragment];
    p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSError *e = nil;
    id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:p error:&e];
    if (!s) { printf("%s, %s: %s\n", vertex.UTF8String, fragment.UTF8String, e.localizedDescription.UTF8String); exit(1); }
    return s;
}
static id<MTLComputePipelineState> kernel(NSString *name) {
    NSError *e = nil;
    id<MTLComputePipelineState> s = [d newComputePipelineStateWithFunction:[l newFunctionWithName:name] error:&e];
    if (!s) { printf("%s: %s\n", name.UTF8String, e.localizedDescription.UTF8String); exit(1); }
    return s;
}
static MTLRenderPassDescriptor *onto(IOSurfaceRef s) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = over(s, MTLTextureUsageRenderTarget);
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    return p;
}
static void done(const char *test, id<MTLCommandBuffer> c) {
    [c commit]; [c waitUntilCompleted];
    checks++;
    if (c.status != MTLCommandBufferStatusCompleted) { bad++; printf("WRONG %s: %s\n", test, c.error.localizedDescription.UTF8String); }
}
// A draw into column i of four.
static void draw(id<MTLRenderCommandEncoder> r, int i, uint32_t c) {
    const Color x = color(c);
    [r setScissorRect:(MTLScissorRect){i * N / 4, 0, N / 4, N}];
    [r setVertexBytes:&x length:sizeof x atIndex:0]; [r setFragmentBytes:&x length:sizeof x atIndex:0];
    [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}
static void dispatch(id<MTLComputeCommandEncoder> k, uint32_t c, id<MTLBuffer> out, int i) {
    const Color x = color(c);
    [k setBytes:&x length:sizeof x atIndex:0]; [k setBuffer:out offset:i * sizeof(Color) atIndex:1];
    [k dispatchThreadgroups:MTLSizeMake(N / 8, N / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
}
#define COLUMN(i) ((i) * N / 4 + 3)

// One surface, read in one stage and written in another: with one texture, and with one texture for each use.
static void stages(BOOL vertexWrites, BOOL two) {
    const char *test = vertexWrites ? two ? "the vertex stage writes, the fragment stage reads, two textures" : "the vertex stage writes, the fragment stage reads" :
                       two ? "the vertex stage reads, the fragment stage writes, two textures" : "the vertex stage reads, the fragment stage writes";
    IOSurfaceRef s = surface(grey), to = surface(old);
    id<MTLTexture> read = over(s, two ? R : RW), write = two ? over(s, W) : read;
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> r = [c renderCommandEncoderWithDescriptor:onto(to)];
    [r setRenderPipelineState:vertexWrites ? render(@"cornerWrites", @"reads") : render(@"cornerReads", @"writes")];
    [r setVertexTexture:vertexWrites ? write : read atIndex:0];
    [r setFragmentTexture:vertexWrites ? read : write atIndex:0];
    draw(r, 2, green);      // neither stage touches the other's pixels
    [r endEncoding]; done(test, c);
    sees(test, "the picture", pixel(to, COLUMN(2), 9), grey);
    sees(test, "what was written", vertexWrites ? pixel(s, 1, 1) : pixel(s, COLUMN(2), 9), green);
    sees(test, "the rest of the surface", pixel(s, 9, 9), grey);
    CFRelease(s); CFRelease(to);
}
// Only read, written, only read, written: pipelines of their own, and the second pair the same again.
static void renderTurns(void) {
    const char *test = "render, read and written in turn";
    IOSurfaceRef from = surface(grey), a = surface(old), b = surface(old), to = surface(old);
    id<MTLTexture> in = over(from, R);
    id<MTLRenderPipelineState> reads = render(@"corner", @"reads"), writes = render(@"corner", @"writes");
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> r = [c renderCommandEncoderWithDescriptor:onto(to)];
    [r setRenderPipelineState:reads]; [r setFragmentTexture:in atIndex:0]; draw(r, 0, 0);
    [r setRenderPipelineState:writes]; [r setFragmentTexture:over(a, W) atIndex:0]; draw(r, 1, red);
    [r setRenderPipelineState:reads]; [r setFragmentTexture:in atIndex:0]; draw(r, 2, 0);
    [r setRenderPipelineState:writes]; [r setFragmentTexture:over(b, RW) atIndex:0]; draw(r, 3, blue);
    [r setFragmentTexture:nil atIndex:0];
    [r endEncoding]; done(test, c);
    sees(test, "the first picture", pixel(to, COLUMN(0), 9), grey); sees(test, "the second picture", pixel(to, COLUMN(2), 9), grey);
    sees(test, "the first surface written", pixel(a, COLUMN(1), 9), red); sees(test, "the second surface written", pixel(b, COLUMN(3), 9), blue);
    sees(test, "the surface read", pixel(from, 9, 9), grey);
    CFRelease(from); CFRelease(a); CFRelease(b); CFRelease(to);
}
// One pipeline that reads 0 and writes 1, where 1 is no surface, a surface, no surface, another surface.
static void renderOnePipeline(void) {
    const char *test = "render, one pipeline";
    IOSurfaceRef from = surface(grey), a = surface(old), b = surface(old), to = surface(old);
    id<MTLTexture> plain = over(NULL, RW);
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> r = [c renderCommandEncoderWithDescriptor:onto(to)];
    [r setRenderPipelineState:render(@"corner", @"readsWrites")];
    [r setFragmentTexture:over(from, R) atIndex:0];
    [r setFragmentTexture:plain atIndex:1]; draw(r, 0, red);
    [r setFragmentTexture:over(a, W) atIndex:1]; draw(r, 1, green);
    [r setFragmentTexture:plain atIndex:1]; draw(r, 2, red);
    [r setFragmentTexture:over(b, W) atIndex:1]; draw(r, 3, blue);
    [r endEncoding]; done(test, c);
    for (int i = 0; i < 4; i++) sees(test, "a picture", pixel(to, COLUMN(i), 9), grey);
    sees(test, "the first surface written", pixel(a, COLUMN(1), 9), green); sees(test, "the second surface written", pixel(b, COLUMN(3), 9), blue);
    sees(test, "what no draw touched of the first", pixel(a, COLUMN(3), 9), old);
    CFRelease(from); CFRelease(a); CFRelease(b); CFRelease(to);
}
static void computeTurns(void) {
    const char *test = "compute, read and written in turn";
    IOSurfaceRef from = surface(grey), a = surface(old), b = surface(old);
    id<MTLTexture> in = over(from, R);
    id<MTLComputePipelineState> reads = kernel(@"kreads"), writes = kernel(@"kwrites");
    id<MTLBuffer> out = [d newBufferWithLength:4 * sizeof(Color) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> k = [c computeCommandEncoder];
    [k setComputePipelineState:reads]; [k setTexture:in atIndex:0]; dispatch(k, 0, out, 0);
    [k setComputePipelineState:writes]; [k setTexture:over(a, W) atIndex:0]; dispatch(k, red, out, 3);
    [k setComputePipelineState:reads]; [k setTexture:in atIndex:0]; dispatch(k, 0, out, 1);
    [k setComputePipelineState:writes]; [k setTexture:over(b, RW) atIndex:0]; dispatch(k, blue, out, 3);
    [k setTexture:nil atIndex:0];
    [k endEncoding]; done(test, c);
    const Color *v = out.contents;
    sees(test, "the first read", bytes(v[0].v), grey); sees(test, "the second read", bytes(v[1].v), grey);
    sees(test, "the first surface written", pixel(a, 9, 9), red); sees(test, "the second surface written", pixel(b, 9, 9), blue);
    CFRelease(from); CFRelease(a); CFRelease(b);
}
static void computeOnePipeline(void) {
    const char *test = "compute, one pipeline";
    IOSurfaceRef from = surface(grey), a = surface(old), b = surface(old);
    id<MTLTexture> plain = over(NULL, RW);
    id<MTLBuffer> out = [d newBufferWithLength:4 * sizeof(Color) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> k = [c computeCommandEncoder];
    [k setComputePipelineState:kernel(@"kreadsWrites")];
    [k setTexture:over(from, R) atIndex:0];
    [k setTexture:plain atIndex:1]; dispatch(k, red, out, 0);
    [k setTexture:over(a, W) atIndex:1]; dispatch(k, green, out, 1);
    [k setTexture:plain atIndex:1]; dispatch(k, red, out, 2);
    [k setTexture:over(b, W) atIndex:1]; dispatch(k, blue, out, 3);
    [k endEncoding]; done(test, c);
    for (int i = 0; i < 4; i++) sees(test, "a read", bytes(((const Color *)out.contents)[i].v), grey);
    sees(test, "the first surface written", pixel(a, 9, 9), green); sees(test, "the second surface written", pixel(b, 9, 9), blue);
    CFRelease(from); CFRelease(a); CFRelease(b);
}
// The high half of the argument table alone, a view of a texture over a surface, and an argument buffer, whose textures the encoder learns of by useResource:.
static void places(void) {
    IOSurfaceRef a = surface(old), b = surface(old), v = surface(old), u = surface(old), g = surface(old), to = surface(old);
    id<MTLBuffer> out = [d newBufferWithLength:sizeof(Color) options:MTLResourceStorageModeShared], argument = [d newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> r = [c renderCommandEncoderWithDescriptor:onto(to)];
    [r setRenderPipelineState:render(@"corner", @"writesHigh")]; [r setFragmentTexture:over(a, W) atIndex:100]; draw(r, 1, red);
    [r setRenderPipelineState:render(@"corner", @"writes")]; [r setFragmentTexture:[over(v, RW | MTLTextureUsagePixelFormatView) newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm] atIndex:0]; draw(r, 2, green);
    [r endEncoding];
    id<MTLComputeCommandEncoder> k = [c computeCommandEncoder];
    [k setComputePipelineState:kernel(@"kwritesHigh")]; [k setTexture:over(b, W) atIndex:100]; dispatch(k, blue, out, 0);
    [k setComputePipelineState:kernel(@"kwrites")]; [k setTexture:over(u, 0) atIndex:0]; dispatch(k, green, out, 0);
    id<MTLTexture> t = over(g, W);
    *(MTLResourceID *)argument.contents = t.gpuResourceID;
    [k setComputePipelineState:kernel(@"kwritesArgument")]; [k setBuffer:argument offset:0 atIndex:2]; [k useResource:t usage:MTLResourceUsageWrite]; dispatch(k, red, out, 0);
    [k endEncoding]; done("places", c);
    sees("places", "index 100, render", pixel(a, COLUMN(1), 9), red); sees("places", "index 100, compute", pixel(b, 9, 9), blue);
    sees("places", "a view", pixel(v, COLUMN(2), 9), green); sees("places", "a texture of unknown usage", pixel(u, 9, 9), green); sees("places", "an argument buffer", pixel(g, 9, 9), red);
    CFRelease(a); CFRelease(b); CFRelease(v); CFRelease(u); CFRelease(g); CFRelease(to);
}
// The draws of a parallel pass, each encoder with its own textures.
static void parallel(void) {
    IOSurfaceRef from = surface(grey), a = surface(old), to = surface(old);
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLParallelRenderCommandEncoder> p = [c parallelRenderCommandEncoderWithDescriptor:onto(to)];
    id<MTLRenderCommandEncoder> r = [p renderCommandEncoder], w = [p renderCommandEncoder];
    [r setRenderPipelineState:render(@"corner", @"reads")]; [r setFragmentTexture:over(from, R) atIndex:0]; draw(r, 0, 0); [r endEncoding];
    [w setRenderPipelineState:render(@"corner", @"writes")]; [w setFragmentTexture:over(a, W) atIndex:0]; draw(w, 1, red); [w endEncoding];
    [p endEncoding]; done("parallel", c);
    sees("parallel", "the picture", pixel(to, COLUMN(0), 9), grey); sees("parallel", "the surface written", pixel(a, COLUMN(1), 9), red);
    CFRelease(from); CFRelease(a); CFRelease(to);
}
// A surface that could be written and is only read, next to one that is written. What the CPU puts into the first while the command buffer waits has to stay.
static void onlyRead(BOOL compute) {
    const char *test = compute ? "compute, a writable surface only read" : "render, a writable surface only read";
    IOSurfaceRef from = surface(grey), a = surface(old), to = surface(old);
    id<MTLSharedEvent> gate = [d newSharedEvent];
    id<MTLBuffer> out = [d newBufferWithLength:sizeof(Color) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = [q commandBuffer];
    [c encodeWaitForEvent:gate value:1];
    if (compute) {
        id<MTLComputeCommandEncoder> k = [c computeCommandEncoder];
        [k setComputePipelineState:kernel(@"kreadsWrites")]; [k setTexture:over(from, RW) atIndex:0]; [k setTexture:over(a, RW) atIndex:1]; dispatch(k, green, out, 0);
        [k endEncoding];
    } else {
        id<MTLRenderCommandEncoder> r = [c renderCommandEncoderWithDescriptor:onto(to)];
        [r setRenderPipelineState:render(@"corner", @"readsWrites")]; [r setFragmentTexture:over(from, RW) atIndex:0]; [r setFragmentTexture:over(a, RW) atIndex:1]; draw(r, 1, green);
        [r endEncoding];
    }
    [c commit];
    usleep(200000);
    IOSurfaceLock(from, 0, NULL); memset_pattern4(IOSurfaceGetBaseAddress(from), &blue, IOSurfaceGetAllocSize(from)); IOSurfaceUnlock(from, 0, NULL);
    gate.signaledValue = 1;
    [c waitUntilCompleted];
    usleep(200000);
    sees(test, "what the CPU wrote", pixel(from, COLUMN(1), 9), blue); sees(test, "the surface written", pixel(a, COLUMN(1), 9), green);
    CFRelease(from); CFRelease(a); CFRelease(to);
}

int main(void) { @autoreleasepool {
    d = MTLCreateSystemDefaultDevice();
    q = [d newCommandQueue];
    NSError *e = nil;
    l = [d newLibraryWithSource:source options:nil error:&e];
    if (!l) { printf("no library: %s\n", e.localizedDescription.UTF8String); return 1; }
    for (int i = 0; i < 4; i++) @autoreleasepool { stages(i & 1, i >> 1); }
    renderTurns(); renderOnePipeline(); computeTurns(); computeOnePipeline(); places(); parallel(); onlyRead(NO); onlyRead(YES);
    printf("%s: %d checks, %d wrong\n", d.name.UTF8String, checks, bad);
    printf(bad ? "FAILED\n" : "all passed\n");
    return bad != 0;
} }
