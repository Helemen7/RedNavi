// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Render indirect command buffer (CPU-filled draws): two draws of a full-screen triangle with the pipeline inherited, run in one executeCommandsInBuffer range into a 64x64 target
// cleared to black; the centre pixel must be the fragment colour. Needs /Users/Shared/rednavi-render-icb on the test machine (not run on the card yet).
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/icb_render_test.m -o icb_render_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 vs(uint v [[vertex_id]]) { float2 p[3] = {float2(-1,-1), float2(3,-1), float2(-1,3)}; return float4(p[v], 0, 1); }\n"
            "fragment float4 fs() { return float4(1, 0, 0, 1); }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm; pd.supportIndirectCommandBuffers = YES;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLIndirectCommandBufferDescriptor *id_ = [MTLIndirectCommandBufferDescriptor new];
        id_.commandTypes = MTLIndirectCommandTypeDraw; id_.inheritPipelineState = YES; id_.inheritBuffers = NO;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:id_ maxCommandCount:2 options:0];
        if (!icb) { printf("SKIP: render ICB not available (switch file missing?)\n"); return 0; }
        for (int i = 0; i < 2; i++) [[icb indirectRenderCommandAtIndex:i] drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc executeCommandsInBuffer:icb withRange:NSMakeRange(0, 2)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t px = 0; [tex getBytes:&px bytesPerRow:256 fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
        int ok = px == 0xFFFF0000u;
        printf("%s centre pixel 0x%08x\n", ok ? "ok  " : "FAIL", px);
        return ok ? 0 : 1;
    }
}
