// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// A blur chain in one texture, like QuartzCore's glass on macOS 26: each pass clears, is limited to the top left corner (renderTargetWidth/Height) and draws a half-size copy
// of the level before, which it samples from the same texture. Metal clears only the render area, and the sampled texture is read as it was before the pass. Checks:
// 1. the corner holds the downsampled level, 2. the pixels outside the render area keep what the passes before left there.
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/render_area_test.m -o render_area_test   (run with RN_METAL_COMPUTE=1 on the RedNavi device)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static NSString *const src = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct V { float4 p [[position]]; float2 uv; };\n"
"vertex V vs(uint vid [[vertex_id]], constant float2 &scale [[buffer(0)]]) {\n"
"    float2 q = float2((vid << 1) & 2, vid & 2);\n"
"    V o; o.p = float4(q * 2 - 1, 0, 1); o.p.y = -o.p.y; o.uv = q * scale; return o; }\n"
"fragment float4 fill(V in [[stage_in]]) { return float4(in.p.x / 64, in.p.y / 64, 0.5, 1); }\n"
"fragment float4 down(V in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
"    constexpr sampler s(filter::linear, address::clamp_to_edge); return t.sample(s, in.uv); }\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("device %s\n", dev.name.UTF8String);
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { printf("library: %s\n", err.description.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pd.fragmentFunction = [lib newFunctionWithName:@"fill"];
        id<MTLRenderPipelineState> pFill = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        pd.fragmentFunction = [lib newFunctionWithName:@"down"];
        id<MTLRenderPipelineState> pDown = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pFill || !pDown) { printf("pipeline: %s\n", err.description.UTF8String); return 1; }
        enum { S = 64 };
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:S height:S mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = t;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];      // level 0: a gradient over the whole texture
        float one[2] = {1, 1};
        [e setRenderPipelineState:pFill]; [e setVertexBytes:one length:8 atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        const int split = getenv("SPLIT") != NULL;                                     // SPLIT=1: one command buffer per pass, as WindowServer does
        for (unsigned lv = 1; lv <= 4; lv++) {                                           // levels 1 to 4: half the size of the one before, into the corner
            const NSUInteger a = S >> lv;
            if (split) { [cb commit]; [cb waitUntilCompleted]; cb = [q commandBuffer]; }
            rp.renderTargetWidth = a; rp.renderTargetHeight = a;
            e = [cb renderCommandEncoderWithDescriptor:rp];
            float sc[2] = {(float)(2 * a) / S, (float)(2 * a) / S};                       // the level before covers 2a x 2a texels from the corner
            [e setRenderPipelineState:pDown]; [e setVertexBytes:sc length:8 atIndex:0]; [e setFragmentTexture:t atIndex:0];
            [e setViewport:(MTLViewport){0, 0, (double)a, (double)a, 0, 1}];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding];
        }
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b synchronizeResource:t];
        [b endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint8_t px[S * S * 4];
        [t getBytes:px bytesPerRow:S * 4 fromRegion:MTLRegionMake2D(0, 0, S, S) mipmapLevel:0];
        // expected (BGRA: index 2 red, 1 green): outside 32x32 level 0, red (x + 0.5) / 64; level 1 pixel i holds (2i + 1) / 64; level 2 pixel 8 samples level 1 between texels 16 and 17
        int bad = 0;
        struct { int x, y; float r, g; const char *what; } chk[] = {
            {48, 48, 48.5f / 64, 48.5f / 64, "outside the level 1 area (level 0 kept)"},
            {40, 8, 40.5f / 64, 8.5f / 64, "right of the corner (level 0 kept)"},
            {24, 24, 49.0f / 64, 49.0f / 64, "level 1 outside the level 2 area (kept)"},
            {12, 12, 50.0f / 64, 50.0f / 64, "level 2 outside the level 3 area (kept)"},
            {2, 2, 20.0f / 64, 20.0f / 64, "level 4 (not black)"},
        };
        for (unsigned i = 0; i < sizeof(chk) / sizeof(chk[0]); i++) {
            const uint8_t *p = px + (chk[i].y * S + chk[i].x) * 4;
            const int r = (int)lroundf(chk[i].r * 255), g = (int)lroundf(chk[i].g * 255);
            const int ok = i == 4 ? p[2] > 40 && p[1] > 40 : abs(p[2] - r) <= 6 && abs(p[1] - g) <= 6;   // level 4: only that it is not black
            printf("%s (%d,%d) %s: got r %u g %u b %u a %u, want r %d g %d\n", ok ? "ok  " : "FAIL", chk[i].x, chk[i].y, chk[i].what, p[2], p[1], p[0], p[3], r, g);
            bad += !ok;
        }
        printf(bad ? "FAIL %d\n" : "ok   render area chain\n", bad);
        return bad != 0;
    }
}
