// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// IOSurface textures over surfaces the texture does not write itself, through Metal's public API: another process's CPU and GPU writes, two textures over one surface, planes that
// are not page-aligned and surfaces whose size is no multiple of the page size.
//   clang -fobjc-arc -framework Foundation -framework Metal -framework IOSurface rt_surface_test.m -o rt_surface_test
//   rt_surface_test                  (it starts itself again as the other process)
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;

static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLRenderPipelineState> solid8;
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void setup(void) {
    d = MTLCreateSystemDefaultDevice();
    q = [d newCommandQueue];
    NSError *e = nil;
    id<MTLLibrary> lib = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 full(uint i [[vertex_id]]) { return float4(float2(i & 1, i >> 1) * 2 - 1, 0, 1); }\n"
        "fragment float4 solid(constant float4 &c [[buffer(0)]]) { return c; }\n" options:nil error:&e];
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [lib newFunctionWithName:@"full"];
    p.fragmentFunction = [lib newFunctionWithName:@"solid"];
    p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    solid8 = [d newRenderPipelineStateWithDescriptor:p error:&e];
    if (!solid8) { printf("FAIL: %s\n", e.localizedDescription.UTF8String); exit(1); }
}
static void finish(id<MTLCommandBuffer> c) {
    [c commit];
    [c waitUntilCompleted];
    CHECK(c.status == MTLCommandBufferStatusCompleted, "command buffer: %s", c.error.localizedDescription.UTF8String);
}
static IOSurfaceRef surface(size_t w, size_t h) {
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'), @"IOSurfaceIsGlobal": @YES});
}
static id<MTLTexture> over(IOSurfaceRef s, NSUInteger plane, MTLPixelFormat pf) {
    const BOOL planar = IOSurfaceGetPlaneCount(s) != 0;
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:planar ? IOSurfaceGetWidthOfPlane(s, plane) : IOSurfaceGetWidth(s)
        height:planar ? IOSurfaceGetHeightOfPlane(s, plane) : IOSurfaceGetHeight(s) mipmapped:NO];
    x.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> t = [d newTextureWithDescriptor:x iosurface:s plane:plane];
    CHECK(t, "no texture over a %zux%zu surface, plane %lu", IOSurfaceGetWidth(s), IOSurfaceGetHeight(s), (unsigned long)plane);
    return t;
}
// The pixel at (x, y) as the GPU reads it through the texture.
static uint32_t gpu_read(id<MTLTexture> t, NSUInteger x, NSUInteger y) {
    id<MTLBuffer> b = [d newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(x, y, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:b destinationOffset:0
        destinationBytesPerRow:256 destinationBytesPerImage:256];
    [e endEncoding];
    finish(c);
    return *(uint32_t *)b.contents;
}
static uint32_t cpu_read(IOSurfaceRef s, size_t x, size_t y) {
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const uint32_t v = *(uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(s) + y * IOSurfaceGetBytesPerRow(s) + x * 4);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    return v;
}
static void cpu_fill(IOSurfaceRef s, uint32_t pixel) {
    IOSurfaceLock(s, 0, NULL);
    uint32_t *p = IOSurfaceGetBaseAddress(s);
    for (size_t i = 0; i < IOSurfaceGetBytesPerRow(s) / 4 * IOSurfaceGetHeight(s); i++) p[i] = pixel;
    IOSurfaceUnlock(s, 0, NULL);
}
// Draws `pixel` over the part of `t` inside `r`, keeping the rest.
static void draw(id<MTLCommandBuffer> c, id<MTLTexture> t, uint32_t pixel, MTLScissorRect r) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = MTLLoadActionLoad;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:p];
    const float rgba[4] = {(pixel >> 16 & 255) / 255.f, (pixel >> 8 & 255) / 255.f, (pixel & 255) / 255.f, (pixel >> 24) / 255.f};
    [e setRenderPipelineState:solid8];
    [e setScissorRect:r];
    [e setFragmentBytes:rgba length:sizeof(rgba) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
}
static void gpu_draw(id<MTLTexture> t, uint32_t pixel, MTLScissorRect r) {
    id<MTLCommandBuffer> c = [q commandBuffer];
    draw(c, t, pixel, r);
    finish(c);
}

// The other process: `cpu` or `gpu` writes the surface, `read` checks a pixel.
static int child(char **argv) {
    IOSurfaceRef s = IOSurfaceLookup((IOSurfaceID)strtoul(argv[2], NULL, 0));
    if (!s) return 2;
    const uint32_t pixel = (uint32_t)strtoul(argv[3], NULL, 0);
    if (!strcmp(argv[1], "cpu")) cpu_fill(s, pixel);
    else if (!strcmp(argv[1], "read")) return cpu_read(s, IOSurfaceGetWidth(s) - 1, IOSurfaceGetHeight(s) - 1) == pixel ? 0 : 3;
    else {
        setup();
        gpu_draw(over(s, 0, MTLPixelFormatBGRA8Unorm), pixel, (MTLScissorRect){0, 0, IOSurfaceGetWidth(s), IOSurfaceGetHeight(s)});
        return bad != 0;
    }
    return 0;
}
static int other(const char *self, const char *what, IOSurfaceRef s, uint32_t pixel) {
    char id_[16], value[16];
    snprintf(id_, sizeof(id_), "%u", IOSurfaceGetID(s));
    snprintf(value, sizeof(value), "0x%x", pixel);
    char *argv[] = {(char *)self, (char *)what, id_, value, NULL};
    pid_t pid;
    int status = 0;
    if (posix_spawn(&pid, self, NULL, NULL, argv, environ) || waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void shared(const char *self, size_t w, size_t h) {
    IOSurfaceRef s = surface(w, h);
    cpu_fill(s, 0xff000001);
    id<MTLTexture> t = over(s, 0, MTLPixelFormatBGRA8Unorm), u = over(s, 0, MTLPixelFormatBGRA8Unorm);
    if (!t || !u) { CFRelease(s); return; }
    const MTLScissorRect all = {0, 0, w, h}, left = {0, 0, w / 2, h}, last = {w - 1, h - 1, 1, 1};
    uint32_t v;
#define SEES(value, expected, what) do { v = (value); CHECK(v == (expected), "%zux%zu %s: %08x, not %08x", w, h, what, v, (uint32_t)(expected)); } while (0)
    SEES(gpu_read(t, w - 1, h - 1), 0xff000001, "the first use");
    cpu_fill(s, 0xff000002);
    SEES(gpu_read(t, w - 1, h - 1), 0xff000002, "this process's CPU write");
    CHECK(other(self, "cpu", s, 0xff000003) == 0, "the other process (CPU)");
    SEES(gpu_read(t, w - 1, h - 1), 0xff000003, "another process's CPU write");
    CHECK(other(self, "gpu", s, 0xff000004) == 0, "the other process (GPU)");
    SEES(gpu_read(t, w - 1, h - 1), 0xff000004, "another process's GPU write");
    SEES(gpu_read(u, 0, 0), 0xff000004, "another process's GPU write, the second texture");
    gpu_draw(t, 0xff000005, all);
    SEES(cpu_read(s, w - 1, h - 1), 0xff000005, "a GPU write read by the CPU");
    CHECK(other(self, "read", s, 0xff000005) == 0, "the other process does not see the GPU's write");
    // A partial write keeps what another process wrote before it.
    CHECK(other(self, "cpu", s, 0xff000006) == 0, "the other process (CPU)");
    gpu_draw(t, 0xff000007, left);
    SEES(cpu_read(s, 0, 0), 0xff000007, "a partial write");
    SEES(cpu_read(s, w - 1, h - 1), 0xff000006, "what a partial write leaves of another process's");
    // Two textures: written through one, read through the other, in one command buffer and across them.
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLBuffer> b = [d newBufferWithLength:512 options:MTLResourceStorageModeShared];
    draw(c, t, 0xff000008, last);
    id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
    [e copyFromTexture:u sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(w - 1, h - 1, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:b destinationOffset:0
        destinationBytesPerRow:256 destinationBytesPerImage:256];
    [e endEncoding];
    draw(c, u, 0xff000009, (MTLScissorRect){0, 0, 1, 1});
    e = [c blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:b destinationOffset:256
        destinationBytesPerRow:256 destinationBytesPerImage:256];
    [e endEncoding];
    finish(c);
    SEES(((uint32_t *)b.contents)[0], 0xff000008, "written through one texture, read through the other");
    SEES(((uint32_t *)b.contents)[64], 0xff000009, "and back again");
    SEES(cpu_read(s, w - 1, h - 1), 0xff000008, "both writes in the surface, the first");
    SEES(cpu_read(s, 0, 0), 0xff000009, "both writes in the surface, the second");
    CFRelease(s);
}

// A two-plane surface whose second plane starts in the middle of a page: each plane read by the GPU, written by it and read by the CPU.
static void planar(uint32_t fourcc, size_t w, size_t h, size_t element, MTLPixelFormat luma, MTLPixelFormat chroma) {
    const size_t bpr = (w * element + 63) & ~63ul, first = bpr * h + 64, cw = (w + 1) / 2, ch = (h + 1) / 2;
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfacePixelFormat: @(fourcc),
        (id)kIOSurfaceAllocSize: @(first + bpr * ch), (id)kIOSurfacePlaneInfo: @[
            @{(id)kIOSurfacePlaneWidth: @(w), (id)kIOSurfacePlaneHeight: @(h), (id)kIOSurfacePlaneBytesPerRow: @(bpr), (id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneBytesPerElement: @(element)},
            @{(id)kIOSurfacePlaneWidth: @(cw), (id)kIOSurfacePlaneHeight: @(ch), (id)kIOSurfacePlaneBytesPerRow: @(bpr), (id)kIOSurfacePlaneOffset: @(first), (id)kIOSurfacePlaneBytesPerElement: @(2 * element)}]});
    if (!s) { CHECK(0, "no planar surface %zux%zu", w, h); return; }
    IOSurfaceLock(s, 0, NULL);
    for (int p = 0; p < 2; p++) {
        uint8_t *base = IOSurfaceGetBaseAddressOfPlane(s, p);
        for (size_t y = 0; y < (p ? ch : h); y++) for (size_t x = 0; x < (p ? cw * 2 : w) * element; x++) base[y * bpr + x] = (uint8_t)(17 * p + 3 * y + x);
    }
    IOSurfaceUnlock(s, 0, NULL);
    for (int p = 0; p < 2; p++) {
        id<MTLTexture> t = over(s, p, p ? chroma : luma);
        if (!t) continue;
        const size_t tw = p ? cw : w, th = p ? ch : h, texel = (p ? 2 : 1) * element, row = (tw * texel + 255) & ~255ul;
        id<MTLBuffer> b = [d newBufferWithLength:row * th options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> c = [q commandBuffer];
        id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
        [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(tw, th, 1) toBuffer:b destinationOffset:0
            destinationBytesPerRow:row destinationBytesPerImage:row * th];
        [e endEncoding];
        finish(c);
        size_t wrong = 0;
        for (size_t y = 0; y < th; y++) for (size_t x = 0; x < tw * texel; x++) wrong += ((uint8_t *)b.contents)[y * row + x] != (uint8_t)(17 * p + 3 * y + x);
        CHECK(!wrong, "%.4s %zux%zu plane %d: %zu bytes read wrong", (char[4]){fourcc >> 24, fourcc >> 16, fourcc >> 8, fourcc}, w, h, p, wrong);
        // And written back: the same rows inverted, through a blit.
        for (size_t i = 0; i < row * th; i++) ((uint8_t *)b.contents)[i] ^= 255;
        c = [q commandBuffer];
        e = [c blitCommandEncoder];
        [e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row * th sourceSize:MTLSizeMake(tw, th, 1) toTexture:t destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [e endEncoding];
        finish(c);
        IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
        const uint8_t *base = IOSurfaceGetBaseAddressOfPlane(s, p);
        wrong = 0;
        for (size_t y = 0; y < th; y++) for (size_t x = 0; x < tw * texel; x++) wrong += base[y * bpr + x] != (uint8_t)~(uint8_t)(17 * p + 3 * y + x);
        IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
        CHECK(!wrong, "%.4s %zux%zu plane %d: %zu bytes written wrong", (char[4]){fourcc >> 24, fourcc >> 16, fourcc >> 8, fourcc}, w, h, p, wrong);
    }
    CFRelease(s);
}

// Additive blending: what a pass adds stays only if it started from what the passes before it left.
static id<MTLRenderPipelineState> adding(void) {
    static id<MTLRenderPipelineState> made;
    if (made) return made;
    NSError *e = nil;
    id<MTLLibrary> lib = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 full(uint i [[vertex_id]]) { return float4(float2(i & 1, i >> 1) * 2 - 1, 0, 1); }\n"
        "fragment float4 solid(constant float4 &c [[buffer(0)]]) { return c; }\n" options:nil error:&e];
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [lib newFunctionWithName:@"full"];
    p.fragmentFunction = [lib newFunctionWithName:@"solid"];
    p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    p.colorAttachments[0].blendingEnabled = YES;
    p.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
    p.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
    made = [d newRenderPipelineStateWithDescriptor:p error:&e];
    CHECK(made, "no blending pipeline: %s", e.localizedDescription.UTF8String);
    return made;
}
static void add_one(id<MTLCommandBuffer> c, id<MTLTexture> t) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = MTLLoadActionLoad;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:p];
    const float one[4] = {0, 0, 1 / 255.f, 0};      // blue: the low byte
    [e setRenderPipelineState:adding()];
    [e setFragmentBytes:one length:sizeof(one) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
}

// Ten command buffers in flight, each adding one to the surface: on one queue, on two, enqueued and committed backwards, and with another process's write before them.
static void in_flight(const char *self) {
    IOSurfaceRef s = surface(640, 480);
    id<MTLCommandQueue> other_queue = [d newCommandQueue];
    const char *const names[] = {"one queue", "two queues", "enqueued, committed backwards", "a new texture each"};
    for (int kind = 0; kind < 4; kind++) for (int round = 0; round < 5; round++) {
        cpu_fill(s, 0xff000000);
        id<MTLTexture> t = over(s, 0, MTLPixelFormatBGRA8Unorm);
        id<MTLCommandBuffer> c[10];
        for (int i = 0; i < 10; i++) {
            c[i] = [(kind == 1 && (i & 1) ? other_queue : q) commandBuffer];
            if (kind == 2) [c[i] enqueue];
            add_one(c[i], kind == 3 ? over(s, 0, MTLPixelFormatBGRA8Unorm) : t);
            if (kind != 2) [c[i] commit];
        }
        if (kind == 2) for (int i = 9; i >= 0; i--) [c[i] commit];
        for (int i = 0; i < 10; i++) { [c[i] waitUntilCompleted]; CHECK(c[i].status == MTLCommandBufferStatusCompleted, "in flight, %s: %s", names[kind], c[i].error.localizedDescription.UTF8String); }
        const uint32_t v = cpu_read(s, 639, 479);
        CHECK(v == 0xff00000a, "ten in flight, %s, round %d: %08x, not ff00000a", names[kind], round, v);
        CHECK(gpu_read(t, 0, 0) == 0xff00000a, "ten in flight, %s, round %d: the texture does not have them", names[kind], round);
    }
    // Writes of another process between uses, with the surface cached.
    id<MTLTexture> t = over(s, 0, MTLPixelFormatBGRA8Unorm);
    for (int i = 0; i < 4; i++) {
        CHECK(other(self, i & 1 ? "gpu" : "cpu", s, 0xff000040 + i) == 0, "the other process");
        id<MTLCommandBuffer> c = [(i & 2 ? other_queue : q) commandBuffer];
        add_one(c, t);
        finish(c);
        CHECK(cpu_read(s, 5, 5) == 0xff000041u + i, "over another process's write %d: %08x", i, cpu_read(s, 5, 5));
    }
    CFRelease(s);
}

// Textures of other formats over the surface see and write the same bytes.
static void siblings(void) {
    IOSurfaceRef s = surface(128, 64);
    cpu_fill(s, 0xff102030);
    id<MTLTexture> bgra = over(s, 0, MTLPixelFormatBGRA8Unorm), rgba = over(s, 0, MTLPixelFormatRGBA8Unorm), srgb = over(s, 0, MTLPixelFormatBGRA8Unorm_sRGB),
                   word = over(s, 0, MTLPixelFormatR32Float);
    for (id<MTLTexture> t in @[bgra, rgba, srgb, word]) CHECK(gpu_read(t, 1, 1) == 0xff102030, "format %lu reads %08x", (unsigned long)t.pixelFormat, gpu_read(t, 1, 1));
    const uint32_t pixel = 0x80405060;
    [rgba replaceRegion:MTLRegionMake2D(1, 1, 1, 1) mipmapLevel:0 withBytes:&pixel bytesPerRow:4];
    CHECK(gpu_read(bgra, 1, 1) == pixel && cpu_read(s, 1, 1) == pixel, "replaceRegion through RGBA: %08x %08x", gpu_read(bgra, 1, 1), cpu_read(s, 1, 1));
    // Drawn through RGBA, red lands in the low byte.
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = rgba;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> c = [q commandBuffer];
    [[c renderCommandEncoderWithDescriptor:p] endEncoding];
    finish(c);
    CHECK(gpu_read(bgra, 7, 7) == 0xff0000ff, "cleared red through RGBA, read through BGRA: %08x", gpu_read(bgra, 7, 7));
    CHECK(gpu_read(word, 7, 7) == 0xff0000ff, "and as a word: %08x", gpu_read(word, 7, 7));
    id<MTLTexture> view = [srgb newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    CHECK(view && view.iosurface == s && gpu_read(view, 7, 7) == 0xff0000ff, "a view of a sibling");
    CFRelease(s);
}

// getBytes and replaceRegion, also right after a commit that nobody waited for.
static void cpu_access(void) {
    IOSurfaceRef s = surface(300, 200);
    cpu_fill(s, 0xff000001);
    id<MTLTexture> t = over(s, 0, MTLPixelFormatBGRA8Unorm);
    uint32_t row[300] = {0};
    [t getBytes:row bytesPerRow:sizeof(row) fromRegion:MTLRegionMake2D(0, 199, 300, 1) mipmapLevel:0];
    CHECK(row[299] == 0xff000001, "getBytes before any use: %08x", row[299]);
    id<MTLCommandBuffer> c = [q commandBuffer];
    draw(c, t, 0xff000002, (MTLScissorRect){0, 0, 300, 200});
    [c commit];
    [c waitUntilCompleted];
    [t getBytes:row bytesPerRow:sizeof(row) fromRegion:MTLRegionMake2D(0, 199, 300, 1) mipmapLevel:0];
    CHECK(row[299] == 0xff000002, "getBytes after a draw: %08x", row[299]);
    for (int i = 0; i < 300; i++) row[i] = 0xff000003;
    [t replaceRegion:MTLRegionMake2D(0, 0, 300, 1) mipmapLevel:0 withBytes:row bytesPerRow:sizeof(row)];
    CHECK(cpu_read(s, 299, 0) == 0xff000003, "replaceRegion in the surface: %08x", cpu_read(s, 299, 0));
    CHECK(gpu_read(t, 299, 0) == 0xff000003, "replaceRegion in the texture: %08x", gpu_read(t, 299, 0));
    CHECK(gpu_read(t, 299, 1) == 0xff000002, "replaceRegion keeps the rest: %08x", gpu_read(t, 299, 1));
    CFRelease(s);
}

// Surfaces made and let go, more than the cache parks: a new one never shows an old one's picture.
static void churn(void) {
    for (int i = 0; i < 200; i++) @autoreleasepool {
        IOSurfaceRef s = surface(64 + i % 3, 64);
        cpu_fill(s, 0xff000100 + i);
        id<MTLTexture> t = over(s, 0, MTLPixelFormatBGRA8Unorm);
        const uint32_t v = gpu_read(t, 3, 3);
        CHECK(v == 0xff000100u + i, "surface %d (id %u): %08x", i, IOSurfaceGetID(s), v);
        CFRelease(s);
    }
}

// The plug-in's own rule, with RN_RT_TEST_FAIL: a command buffer treated as failed moves no seed and leaves its surfaces to be loaded again.
static void failed(void) {
    if (!getenv("RN_RT_TEST_FAIL")) return;
    IOSurfaceRef s = surface(64, 64);
    cpu_fill(s, 0xff000001);
    id<MTLTexture> t = over(s, 0, MTLPixelFormatBGRA8Unorm);
    CHECK(gpu_read(t, 0, 0) == 0xff000001, "before");
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    *(uint32_t *)IOSurfaceGetBaseAddress(s) = 0xff000002;      // a write no seed tells of
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    CHECK(gpu_read(t, 0, 0) == 0xff000001, "the cache was not warm: %08x", gpu_read(t, 0, 0));
    // One that reads: the surface is loaded again, and the unseen write shows.
    id<MTLCommandBuffer> c = [q commandBuffer];
    c.label = @"rn-test-fail";
    id<MTLBuffer> to = [d newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:to destinationOffset:0
        destinationBytesPerRow:256 destinationBytesPerImage:256];
    [e endEncoding];
    finish(c);
    CHECK(gpu_read(t, 0, 0) == 0xff000002, "after a failed command buffer: %08x, not loaded again", gpu_read(t, 0, 0));
    // One that writes: no seed moves.
    const uint32_t seed = IOSurfaceGetSeed(s);
    c = [q commandBuffer];
    c.label = @"rn-test-fail";
    draw(c, t, 0xff000003, (MTLScissorRect){10, 10, 1, 1});
    finish(c);
    CHECK(IOSurfaceGetSeed(s) == seed, "a failed command buffer moved the seed");
    CFRelease(s);
}

// Shared textures and events through their handles, in this process (a handle crosses processes by XPC only).
static void handles(void) {
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
    x.storageMode = MTLStorageModePrivate;
    x.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> a = [d newSharedTextureWithDescriptor:x];
    MTLSharedTextureHandle *h = [a newSharedTextureHandle];
    id<MTLTexture> b = h ? [d newSharedTextureWithHandle:h] : nil;
    CHECK(a && h && b, "shared texture %d, handle %d, opened %d", a != nil, h != nil, b != nil);
    if (a && b) {
        gpu_draw(a, 0xff0000aa, (MTLScissorRect){0, 0, 32, 32});
        CHECK(gpu_read(b, 31, 31) == 0xff0000aa, "shared texture read through the handle's: %08x", gpu_read(b, 31, 31));
    }
    id<MTLSharedEvent> e = [d newSharedEvent];
    MTLSharedEventHandle *eh = [e newSharedEventHandle];
    id<MTLSharedEvent> f = eh ? [d newSharedEventWithHandle:eh] : nil;
    CHECK(f, "no event from its handle");
    id<MTLCommandBuffer> waiting = [q commandBuffer];
    [waiting encodeWaitForEvent:f value:2];
    [waiting encodeSignalEvent:f value:3];
    [waiting commit];
    id<MTLCommandBuffer> first = [[d newCommandQueue] commandBuffer];
    [first encodeSignalEvent:e value:2];
    [first commit];
    CHECK([e waitUntilSignaledValue:3 timeoutMS:2000], "the event stayed at %llu", e.signaledValue);
    [waiting waitUntilCompleted];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 4) return child(argv);
        setup();
        printf("device: %s\n", d.name.UTF8String);
        const size_t sizes[][2] = {{256, 256}, {100, 37}, {1000, 601}, {1366, 768}, {2, 3}};
        for (int i = 0; i < 5; i++) { shared(argv[0], sizes[i][0], sizes[i][1]); printf("surface %zux%zu done, %d failures so far\n", sizes[i][0], sizes[i][1], bad); fflush(stdout); }
        planar('420v', 1366, 769, 1, MTLPixelFormatR8Unorm, MTLPixelFormatRG8Unorm);
        planar('x420', 1001, 601, 2, MTLPixelFormatR16Unorm, MTLPixelFormatRG16Unorm);
        void (^const more[])(void) = {^{ in_flight(argv[0]); }, ^{ siblings(); }, ^{ cpu_access(); }, ^{ churn(); }, ^{ failed(); }, ^{ handles(); }};
        const char *const names[] = {"in flight", "sibling formats", "CPU access", "surfaces let go", "failed command buffer", "handles"};
        for (int i = 0; i < 6; i++) { @autoreleasepool { more[i](); } printf("%s done, %d failures so far\n", names[i], bad); fflush(stdout); }
        printf("%s: %d failures\n", bad ? "FAILED" : "PASS", bad);
    }
    return bad != 0;
}
