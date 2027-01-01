// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// What IOSurface textures cost a compositor, through Metal's public API only: GPU and wall time of the operations a window server repeats every frame.
//   clang -fobjc-arc -framework Foundation -framework Metal -framework IOSurface rt_surface_bench.m -o rt_surface_bench
//   rt_surface_bench [frames]
// Each row: the median GPU time (GPUStartTime to GPUEndTime) and the median wall time (commit to completion) of a command buffer. A 144 Hz frame is 6.94 ms.
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLRenderPipelineState> copyState, fillState;
static id<MTLSamplerState> sampler;
static int frames = 100, bad;

static NSString *const source = @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct V { float4 p [[position]]; float2 t; };\n"
    "vertex V corner(uint i [[vertex_id]], constant float4 &r [[buffer(0)]]) {\n"
    "    float2 c = float2(i & 1, i >> 1);\n"
    "    V v; v.p = float4(r.xy + c * r.zw, 0, 1); v.t = float2(c.x, 1 - c.y); return v;\n"
    "}\n"
    "fragment float4 copy(V v [[stage_in]], texture2d<float> x [[texture(0)]], sampler s [[sampler(0)]]) { return x.sample(s, v.t); }\n"
    "fragment float4 fill(V v [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }\n";

static IOSurfaceRef surface(size_t w, size_t h, uint32_t pixel) {
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    IOSurfaceLock(s, 0, NULL);
    uint32_t *p = IOSurfaceGetBaseAddress(s);
    for (size_t i = 0; i < IOSurfaceGetBytesPerRow(s) / 4 * h; i++) p[i] = pixel;
    IOSurfaceUnlock(s, 0, NULL);
    return s;
}
static id<MTLTexture> over(IOSurfaceRef s, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:IOSurfaceGetWidth(s) height:IOSurfaceGetHeight(s) mipmapped:NO];
    d.usage = usage;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d iosurface:s plane:0];
    if (!t) { bad++; printf("FAIL: no texture over a %zux%zu surface\n", IOSurfaceGetWidth(s), IOSurfaceGetHeight(s)); }
    return t;
}
static id<MTLTexture> private_target(size_t w, size_t h) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModePrivate;
    return [dev newTextureWithDescriptor:d];
}
static id<MTLRenderCommandEncoder> pass(id<MTLCommandBuffer> c, id<MTLTexture> target) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = target;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    return [c renderCommandEncoderWithDescriptor:p];
}
static void draw(id<MTLRenderCommandEncoder> e, id<MTLTexture> from, float x, float y, float w, float h) {
    const float r[4] = {x, y, w, h}, grey[4] = {0.25f, 0.5f, 0.75f, 1};
    [e setRenderPipelineState:from ? copyState : fillState];
    [e setVertexBytes:r length:sizeof(r) atIndex:0];
    if (from) { [e setFragmentTexture:from atIndex:0]; [e setFragmentSamplerState:sampler atIndex:0]; }
    else [e setFragmentBytes:grey length:sizeof(grey) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}

static int by_value(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
// `before` changes what the frame reads (the CPU's part, not timed); `encode` records the frame and is timed with it.
static void row(const char *name, const char *size, void (^before)(int), void (^encode)(id<MTLCommandBuffer>)) {
    double gpu[1000], wall[1000];
    const int n = frames > 1000 ? 1000 : frames;
    for (int i = -3; i < n; i++) @autoreleasepool {
        if (before) before(i);
        const CFTimeInterval from = CACurrentMediaTime();
        id<MTLCommandBuffer> c = [queue commandBuffer];
        encode(c);
        [c commit];
        [c waitUntilCompleted];
        if (c.status != MTLCommandBufferStatusCompleted) { bad++; printf("FAIL %s %s: %s\n", name, size, c.error.localizedDescription.UTF8String); return; }
        if (i >= 0) { wall[i] = (CACurrentMediaTime() - from) * 1e3; gpu[i] = (c.GPUEndTime - c.GPUStartTime) * 1e3; }
    }
    qsort(gpu, n, sizeof(double), by_value);
    qsort(wall, n, sizeof(double), by_value);
    printf("%-34s %-10s gpu %7.2f ms   wall %7.2f ms   p95 %7.2f\n", name, size, gpu[n / 2], wall[n / 2], wall[n * 95 / 100]);
    fflush(stdout);
}
static void touch(IOSurfaceRef s, int frame) {      // one row, as a window's small update
    IOSurfaceLock(s, 0, NULL);
    memset((uint8_t *)IOSurfaceGetBaseAddress(s) + (size_t)(frame & 63) * IOSurfaceGetBytesPerRow(s), frame, IOSurfaceGetWidth(s) * 4);
    IOSurfaceUnlock(s, 0, NULL);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 1) frames = atoi(argv[1]);
        dev = MTLCreateSystemDefaultDevice();
        queue = [dev newCommandQueue];
        printf("device: %s\n", dev.name.UTF8String);
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&error];
        if (!lib) { printf("FAIL: %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"corner"];
        d.fragmentFunction = [lib newFunctionWithName:@"copy"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        copyState = [dev newRenderPipelineStateWithDescriptor:d error:&error];
        d.fragmentFunction = [lib newFunctionWithName:@"fill"];
        fillState = [dev newRenderPipelineStateWithDescriptor:d error:&error];
        sampler = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        if (!copyState || !fillState) { printf("FAIL: %s\n", error.localizedDescription.UTF8String); return 1; }

        const struct { size_t w, h; const char *name; } sizes[] = {{256, 256, "256x256"}, {1920, 1080, "1920x1080"}, {2560, 1440, "2560x1440"}};
        for (int i = 0; i < 3; i++) {
            const size_t w = sizes[i].w, h = sizes[i].h;
            IOSurfaceRef s = surface(w, h, 0xff336699);
            id<MTLTexture> read = over(s, MTLTextureUsageShaderRead), written = over(s, MTLTextureUsageRenderTarget), plain = private_target(w, h);
            row("sample one surface", sizes[i].name, nil, ^(id<MTLCommandBuffer> c) { id<MTLRenderCommandEncoder> e = pass(c, plain); draw(e, read, -1, -1, 2, 2); [e endEncoding]; });
            row("render into a surface", sizes[i].name, nil, ^(id<MTLCommandBuffer> c) { id<MTLRenderCommandEncoder> e = pass(c, written); draw(e, nil, -1, -1, 2, 2); [e endEncoding]; });
            row("new texture each frame, sample", sizes[i].name, nil, ^(id<MTLCommandBuffer> c) {
                id<MTLTexture> t = over(s, MTLTextureUsageShaderRead);
                id<MTLRenderCommandEncoder> e = pass(c, plain); draw(e, t, -1, -1, 2, 2); [e endEncoding];
            });
            read = written = nil;
            CFRelease(s);
        }

        // A compositor's frame: 20 windows of 1280x720 over a 1920x1080 screen surface.
        enum { WINDOWS = 20 };
        IOSurfaceRef windows[WINDOWS], screen = surface(1920, 1080, 0);
        NSMutableArray<id<MTLTexture>> *textures = [NSMutableArray new];
        for (int i = 0; i < WINDOWS; i++) {
            windows[i] = surface(1280, 720, 0xff000000u | (uint32_t)(i * 0x0b0703));
            [textures addObject:over(windows[i], MTLTextureUsageShaderRead)];
        }
        id<MTLTexture> out = over(screen, MTLTextureUsageRenderTarget), plain = private_target(1920, 1080);
        void (^compose)(id<MTLCommandBuffer>, id<MTLTexture>) = ^(id<MTLCommandBuffer> c, id<MTLTexture> target) {
            id<MTLRenderCommandEncoder> e = pass(c, target);
            for (int i = 0; i < WINDOWS; i++) draw(e, textures[i], -1 + 0.04f * i, -1 + 0.03f * i, 1.1f, 1.1f);
            [e endEncoding];
        };
        IOSurfaceRef *all = windows;
        row("compose 20, unchanged, to private", "1920x1080", nil, ^(id<MTLCommandBuffer> c) { compose(c, plain); });
        row("compose 20, unchanged, to surface", "1920x1080", nil, ^(id<MTLCommandBuffer> c) { compose(c, out); });
        row("compose 20, all changed, to surface", "1920x1080", ^(int f) { for (int i = 0; i < WINDOWS; i++) touch(all[i], f); }, ^(id<MTLCommandBuffer> c) { compose(c, out); });
        row("compose 20, one changed, to surface", "1920x1080", ^(int f) { touch(all[0], f); }, ^(id<MTLCommandBuffer> c) { compose(c, out); });
        printf("%s\n", bad ? "FAILED" : "done");
    }
    return bad != 0;
}
