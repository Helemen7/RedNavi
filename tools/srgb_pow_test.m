// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Checks the two steps of Discord's screen-share colour conversion (capture_macos, fragmentRgbToYp) on the Metal device:
//  1. a BGRA8Unorm_sRGB texture made from an IOSurface is sampled as linear values (the sampler decodes sRGB);
//  2. pow() under fast math (air.fast_pow) gives the right value.
// A render pass draws one quad into an R8Unorm target per test and the bytes are read back.
// Build: clang -fobjc-arc -framework Metal -framework Foundation -framework IOSurface tools/srgb_pow_test.m -o /tmp/srgb_pow_test
// Run:   RN_METAL_COMPUTE=1 /tmp/srgb_pow_test   (the plug-in's device), or without the variable for the system's answer.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <math.h>

static NSString *const kSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 p [[position]]; float2 t; };\n"
     "vertex V vs(uint vid [[vertex_id]]) { float2 q[4] = { {-1,-1}, {1,-1}, {-1,1}, {1,1} }; V o; o.p = float4(q[vid], 0, 1); o.t = q[vid] * float2(0.5, -0.5) + 0.5; return o; }\n"
     "constexpr sampler s(address::clamp_to_edge, filter::linear);\n"
     "fragment float4 fs_sample(V in [[stage_in]], texture2d<float> t [[texture(0)]]) { return float4(t.sample(s, in.t).g, 0, 0, 0); }\n"
     "fragment float4 fs_pow(V in [[stage_in]], constant float &x [[buffer(0)]]) { return float4(pow(x, 1.0f / 2.4f), 0, 0, 0); }\n"
     "float l2s(float l) { if (l <= 0.0031308) { return 12.92f * l; } else { return 1.055f * pow(l, 1.0f / 2.4f) - 0.055f; } }\n"
     "fragment float4 fs_both(V in [[stage_in]], texture2d<float> t [[texture(0)]]) { return float4(l2s(t.sample(s, in.t).g), 0, 0, 0); }\n";

static float srgb_to_linear(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("no Metal device\n"); return 1; }
        printf("device: %s\n", dev.name.UTF8String);
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&err];
        if (!lib) { printf("library: %s\n", err.description.UTF8String); return 1; }
        id<MTLCommandQueue> q = [dev newCommandQueue];

        // A 16x16 BGRA IOSurface with one grey level, as ScreenCaptureKit hands out (BGRA, linear rows).
        const int W = 16, H = 16;
        IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef) @{
            (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4,
            (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') });
        const uint8_t grey = 128;
        IOSurfaceLock(io, 0, NULL);
        uint8_t *base = IOSurfaceGetBaseAddress(io);
        for (int y = 0; y < H; y++) memset(base + y * IOSurfaceGetBytesPerRow(io), grey, W * 4);
        IOSurfaceUnlock(io, 0, NULL);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB width:W height:H mipmapped:NO];
        sd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:sd iosurface:io plane:0];
        if (!src) { printf("no texture from the IOSurface\n"); return 1; }

        MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:W height:H mipmapped:NO];
        rd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        rd.storageMode = MTLStorageModeManaged;

        const float x = 0.2f;
        struct { const char *name; const char *fn; BOOL tex; float expect; } tests[] = {
            {"sample sRGB view (expects linear)", "fs_sample", YES, srgb_to_linear(grey / 255.0f)},
            {"fast pow(0.2, 1/2.4)", "fs_pow", NO, powf(x, 1.0f / 2.4f)},
            {"sample + linearToSrgb (expects the stored byte)", "fs_both", YES, grey / 255.0f},
        };
        int bad = 0;
        for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs"];
            pd.fragmentFunction = [lib newFunctionWithName:[NSString stringWithUTF8String:tests[i].fn]];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
            id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!ps) { printf("pipeline %s: %s\n", tests[i].fn, err.description.UTF8String); return 1; }
            id<MTLTexture> rt = [dev newTextureWithDescriptor:rd];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:ps];
            if (tests[i].tex) [re setFragmentTexture:src atIndex:0];
            else [re setFragmentBytes:&x length:sizeof(x) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [re endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be synchronizeResource:rt];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            uint8_t px[W * H];
            [rt getBytes:px bytesPerRow:W fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            const int want = (int)lrintf(tests[i].expect * 255.0f), got = px[(H / 2) * W + W / 2];
            const int ok = abs(got - want) <= 2;
            bad += !ok;
            printf("%-50s got %3d, expected %3d: %s\n", tests[i].name, got, want, ok ? "ok" : "WRONG");
        }
        CFRelease(io);
        return bad ? 2 : 0;
    }
}
