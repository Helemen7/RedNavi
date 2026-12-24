// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
// Work on the shared queues to be killed in the middle of: `draw` keeps three command buffers of a few ms each in flight on the graphics queue, `compute` does it on the compute
// queue, both until they are killed. `check` draws and computes once and compares the results; exit code 0 when both are right.
// clang -arch x86_64 -O2 -fobjc-arc -framework Metal -framework Foundation tools/rn_kill_draw.m -o rn_kill_draw; see tools/rn_kill_test.sh
#import <Metal/Metal.h>
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
"vertex float4 v(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
"fragment float4 heavy(float4 p [[position]], constant uint &n [[buffer(0)]]) { float2 a = p.xy * 1e-3f; for (uint i = 0; i < n; i++) a = fract(a.yx * 1.7f + .31f); return float4(a, 0, .5f); }\n"
"fragment float4 flat1(float4 p [[position]]) { return float4(p.x < 32 ? 1 : 0, 0, 1, 1); }\n"
"kernel void k(device uint *o [[buffer(0)]], constant uint &n [[buffer(1)]], uint i [[thread_position_in_grid]]) { uint x = i; for (uint j = 0; j < n; j++) x = x * 1664525u + 1013904223u; o[i] = x; }\n";
int main(int argc, char **argv) { @autoreleasepool {
    const char *mode = argc > 1 ? argv[1] : "check";
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&e];
    if (!lib) { fprintf(stderr, "library: %s\n", e.description.UTF8String); return 2; }
    id<MTLCommandQueue> q = [dev newCommandQueue];
    const BOOL check = !strcmp(mode, "check");
    const NSUInteger w = check ? 64 : 1920, h = check ? 64 : 1080;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"v"]; pd.fragmentFunction = [lib newFunctionWithName:check ? @"flat1" : @"heavy"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.colorAttachments[0].blendingEnabled = !check;
    id<MTLRenderPipelineState> rp = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
    id<MTLComputePipelineState> cp = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:&e];
    if (!rp || !cp) { fprintf(stderr, "pipeline: %s\n", e.description.UTF8String); return 2; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    const uint32_t count = check ? 4096 : 1u << 20, loops = check ? 10 : 4000, frag = 60;
    id<MTLBuffer> out = [dev newBufferWithLength:count * 4 options:MTLResourceStorageModeManaged], px = [dev newBufferWithLength:w * h * 4 options:MTLResourceStorageModeManaged];
    dispatch_semaphore_t room = dispatch_semaphore_create(3);
    for (unsigned long f = 0;; f++) @autoreleasepool {
        dispatch_semaphore_wait(room, DISPATCH_TIME_FOREVER);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        if (check || !strcmp(mode, "draw")) {
            MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
            r.colorAttachments[0].texture = t; r.colorAttachments[0].loadAction = MTLLoadActionClear; r.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:r];
            [en setRenderPipelineState:rp]; [en setFragmentBytes:&frag length:4 atIndex:0];
            for (int i = 0; i < (check ? 1 : 40); i++) [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [en endEncoding];
        }
        if (check || !strcmp(mode, "compute")) {
            id<MTLComputeCommandEncoder> en = [cb computeCommandEncoder];
            [en setComputePipelineState:cp]; [en setBuffer:out offset:0 atIndex:0]; [en setBytes:&loops length:4 atIndex:1];
            [en dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [en endEncoding];
        }
        if (check) {
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:px destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:w * h * 4];
            [b synchronizeResource:px]; [b synchronizeResource:out]; [b endEncoding];
        }
        [cb addCompletedHandler:^(id<MTLCommandBuffer> c) { if (c.error) fprintf(stderr, "%s: %s\n", mode, c.error.description.UTF8String); dispatch_semaphore_signal(room); }];
        [cb commit];
        if (!check) { if (f == 20) { printf("busy\n"); fflush(stdout); } continue; }
        [cb waitUntilCompleted];
        unsigned bad = cb.error != nil;
        const uint32_t *o = out.contents, *p = px.contents;
        for (uint32_t i = 0; i < count; i++) { uint32_t x = i; for (uint32_t j = 0; j < loops; j++) x = x * 1664525u + 1013904223u; bad += o[i] != x; }
        for (uint32_t i = 0; i < w * h; i++) bad += p[i] != (i % w < 32 ? 0xffff00ffu : 0xffff0000u);
        printf(bad ? "check: WRONG (%u)\n" : "check: ok\n", bad);
        return bad != 0;
    }
} }
