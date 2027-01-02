// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 Felipe Eliseu and RedNavi contributors

// How long the thread that draws is held by the first draw with a pipeline while a texture over an IOSurface is bound: what the window server does when an effect comes up for the
// first time. Every pipeline is a fragment function specialized with constants of its own. It also checks the pictures, and that a fragment function that writes a surface still does.
//   clang -fobjc-arc -mmacosx-version-min=14.0 -framework Foundation -framework Metal -framework IOSurface rt_first_draw_bench.m -o rt_first_draw_bench
//   rt_first_draw_bench [pipelines]      a build that is not installed: with tools/rt_redirect.m
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>

static NSString *const source = @"#include <metal_stdlib>\n"
"using namespace metal;\n"
"constant int seed [[function_constant(0)]];\n"
"constant bool rounded [[function_constant(1)]];\n"
"constant bool blurred [[function_constant(2)]];\n"
"constant bool toned [[function_constant(3)]];\n"
"struct V { float4 p [[position]]; float2 uv; };\n"
"vertex V corner(uint i [[vertex_id]]) { float2 a = float2((i << 1) & 2, i & 2); return {float4(a * 2 - 1, 0, 1), a}; }\n"
"fragment float4 effect(V v [[stage_in]], texture2d<float> t [[texture(0)]], constant float4x4 &m [[buffer(0)]]) {\n"
"    constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
"    float4 c = t.sample(s, v.uv);\n"
"    if (blurred) for (int i = -12; i <= 12; i++) { float w = exp(-0.02 * i * i); c += w * (t.sample(s, v.uv + float2(i, 0) / 64) - t.sample(s, v.uv + float2(0, i) / 64)); }\n"
"    if (rounded) { float2 q = abs(v.uv - 0.5) - 0.9; c *= saturate(0.5 - 64 * length(max(q, 0))) * 2; }\n"
"    if (toned) { float l = dot(c.rgb, float3(0.2126, 0.7152, 0.0722)); c.rgb = mix(float3(l), c.rgb, 1.0); c = m * c; }\n"
"    for (int i = 0; i < 4; i++) c.a = mix(c.a, 1.0, float(seed >> (8 * i) & 255) / 255);\n"
"    return float4(c.rgb, 1);\n"
"}\n"
"fragment float4 store(V v [[stage_in]], texture2d<float, access::write> t [[texture(0)]]) { t.write(float4(0, 1, 0, 1), uint2(v.p.xy)); return float4(0, 0, 1, 1); }\n";

static double now(void) {
    static mach_timebase_info_data_t t;
    if (!t.denom) mach_timebase_info(&t);
    return mach_absolute_time() * 1e-3 * t.numer / t.denom;
}
static IOSurfaceRef surface(uint32_t fill) {
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @64, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    IOSurfaceLock(s, 0, NULL);
    memset_pattern4(IOSurfaceGetBaseAddress(s), &fill, IOSurfaceGetAllocSize(s));
    IOSurfaceUnlock(s, 0, NULL);
    return s;
}
static uint32_t pixel(IOSurfaceRef s) {
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const uint32_t x = *(const uint32_t *)((const char *)IOSurfaceGetBaseAddress(s) + 32 * IOSurfaceGetBytesPerRow(s) + 32 * 4);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    return x;
}
static int order(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static void line(const char *name, double *t, int n) {
    double sum = 0;
    for (int i = 0; i < n; i++) sum += t[i];
    qsort(t, n, sizeof *t, order);
    printf("%-34s mean %7.1f us   median %7.1f   longest %7.1f\n", name, sum / n, t[n / 2], t[n - 1]);
}

int main(int argc, char **argv) { @autoreleasepool {
    const int n = argc > 1 ? MAX(1, MIN(atoi(argv[1]), 512)) : 64;
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> q = [d newCommandQueue];
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:source options:nil error:&e];
    if (!l) { printf("no library: %s\n", e.localizedDescription.UTF8String); return 1; }
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    IOSurfaceRef from = surface(0xff336699), to = surface(0), other = surface(0);
    x.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> in = [d newTextureWithDescriptor:x iosurface:from plane:0];
    x.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> out = [d newTextureWithDescriptor:x iosurface:to plane:0];
    x.usage = MTLTextureUsageShaderWrite;
    id<MTLTexture> written = [d newTextureWithDescriptor:x iosurface:other plane:0];

    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [l newFunctionWithName:@"corner"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = out;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    const float one[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    double *make = calloc(n, sizeof(double)), *first = calloc(n, sizeof(double)), *second = calloc(n, sizeof(double)), *frame = calloc(n, sizeof(double)), *finished = calloc(n, sizeof(double));
    int wrong = 0;
    const int base = (int)(mach_absolute_time() & 0xffffff) << 7;      // new constants in every run, so that no cache holds the pipelines
    for (int i = 0; i < n; i++) @autoreleasepool {
        MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
        const int seed = (base + i) & 0x7fffffff;
        [v setConstantValue:&seed type:MTLDataTypeInt atIndex:0];
        for (int b = 0; b < 3; b++) { const BOOL on = i >> b & 1; [v setConstantValue:&on type:MTLDataTypeBool atIndex:1 + b]; }
        pd.fragmentFunction = [l newFunctionWithName:@"effect" constantValues:v error:&e];
        double t = now();
        id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
        make[i] = now() - t;
        if (!p) { printf("pipeline %d: %s\n", i, e.localizedDescription.UTF8String); return 1; }
        const double from = now();      // the whole frame too: what a draw no longer pays must not come back in the encoder or the commit
        id<MTLCommandBuffer> c = [q commandBuffer];
        id<MTLRenderCommandEncoder> r = [c renderCommandEncoderWithDescriptor:pass];
        [r setRenderPipelineState:p];
        [r setFragmentTexture:in atIndex:0];
        [r setFragmentBytes:one length:sizeof one atIndex:0];
        t = now(); [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; first[i] = now() - t;
        t = now(); [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; second[i] = now() - t;
        [r endEncoding]; [c commit]; frame[i] = now() - from;
        [c waitUntilCompleted]; finished[i] = now() - from;
        if (c.status != MTLCommandBufferStatusCompleted || pixel(to) != 0xff336699) { if (!wrong++) printf("pipeline %d: status %lu, pixel %08x instead of ff336699\n", i, (unsigned long)c.status, pixel(to)); }
    }
    printf("%s, %d pipelines\n", d.name.UTF8String, n);
    line("make the pipeline", make, n); line("first draw with it", first, n); line("second draw with it", second, n);
    line("the frame, to its commit", frame, n); line("the frame, to its completion", finished, n);

    pd.fragmentFunction = [l newFunctionWithName:@"store"];
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> r = [c renderCommandEncoderWithDescriptor:pass];
    [r setRenderPipelineState:p];
    [r setFragmentTexture:written atIndex:0];
    [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [r endEncoding]; [c commit]; [c waitUntilCompleted];
    const BOOL stored = p && pixel(other) == 0xff00ff00 && pixel(to) == 0xff0000ff;
    printf("pictures: %d of %d wrong; a fragment function that writes a surface: %s\n", wrong, n, stored ? "right" : "WRONG");
    return wrong || !stored;
} }
