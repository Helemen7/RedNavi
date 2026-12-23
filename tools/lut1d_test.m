// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Samples a texture1d_array<float> the way SkyLight's colour correction does (UberResample/UberComposite with enable_cc: one layer of the LUT per
// curve): an R32Float 1D array of 256 texels and 3 layers, each layer filled with its own ramp. A fragment shader samples each layer at a few
// coordinates with a linear filter and writes the result into an R32Float target, which is read back and compared with what the layer holds.
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/lut1d_test.m -o /tmp/lut1d_test
// Run:   RN_METAL_COMPUTE=1 /tmp/lut1d_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>

static NSString *const kSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 p [[position]]; };\n"
     "vertex V vs(uint vid [[vertex_id]]) { float2 q[4] = { {-1,-1}, {1,-1}, {-1,1}, {1,1} }; V o; o.p = float4(q[vid], 0, 1); return o; }\n"
     "fragment float4 fs(V in [[stage_in]], texture1d_array<float> lut [[texture(0)]]) {\n"
     "  constexpr sampler s(address::clamp_to_edge, filter::linear);\n"
     "  uint col = uint(in.p.x), layer = uint(in.p.y);\n"
     "  float x = (float(col) + 0.5) / 8.0;\n"
     "  return float4(lut.sample(s, x, layer).r, 0, 0, 0);\n"
     "}\n";

enum { N = 256, LAYERS = 3, W = 8 };

static float ramp(int layer, float x) { return layer == 0 ? x * x : layer == 1 ? sqrtf(x) : 1.0f - x; }

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("device: %s\n", dev.name.UTF8String);
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&err];
        if (!lib) { printf("library: %s\n", err.description.UTF8String); return 1; }
        MTLTextureDescriptor *ld = [MTLTextureDescriptor new];
        ld.textureType = MTLTextureType1DArray; ld.pixelFormat = MTLPixelFormatR32Float;
        ld.width = N; ld.height = 1; ld.arrayLength = LAYERS; ld.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> lut = [dev newTextureWithDescriptor:ld];
        for (int l = 0; l < LAYERS; l++) {
            float row[N];
            for (int i = 0; i < N; i++) row[i] = ramp(l, i / (float)(N - 1));
            [lut replaceRegion:MTLRegionMake1D(0, N) mipmapLevel:0 slice:l withBytes:row bytesPerRow:sizeof(row) bytesPerImage:0];
        }
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
        id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!ps) { printf("pipeline: %s\n", err.description.UTF8String); return 1; }
        MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:W height:LAYERS mipmapped:NO];
        rd.usage = MTLTextureUsageRenderTarget; rd.storageMode = MTLStorageModeManaged;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:rd];
        id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:ps];
        [re setFragmentTexture:lut atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [re endEncoding];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be synchronizeResource:rt]; [be endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        float out[LAYERS][W];
        [rt getBytes:out bytesPerRow:W * sizeof(float) fromRegion:MTLRegionMake2D(0, 0, W, LAYERS) mipmapLevel:0];
        int bad = 0;
        for (int l = 0; l < LAYERS; l++) {
            printf("layer %d:", l);
            for (int c = 0; c < W; c++) {
                const float x = (c + 0.5f) / W, want = ramp(l, x);
                const int ok = fabsf(out[l][c] - want) < 0.01f;
                bad += !ok;
                printf(" %.3f%s", out[l][c], ok ? "" : "!");
            }
            printf("   (expected");
            for (int c = 0; c < W; c++) printf(" %.3f", ramp(l, (c + 0.5f) / W));
            printf(")\n");
        }
        printf("%s\n", bad ? "WRONG" : "ok");
        return bad ? 2 : 0;
    }
}
