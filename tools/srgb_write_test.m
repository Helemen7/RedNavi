// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Does a write into an sRGB target encode? A fragment shader returns the linear value 0.2 into several kinds of BGRA8 target; Metal stores
// the sRGB encoding of it, 124, in every case. Kinds: a BGRA8Unorm_sRGB texture, an sRGB view of a BGRA8Unorm texture, both also made from an
// IOSurface (what WindowServer draws screen captures into), and a compute kernel writing an sRGB texture.
// Build: clang -fobjc-arc -framework Metal -framework Foundation -framework IOSurface tools/srgb_write_test.m -o /tmp/srgb_write_test
// Run:   RN_METAL_COMPUTE=1 /tmp/srgb_write_test
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

static NSString *const kSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 p [[position]]; };\n"
     "vertex V vs(uint vid [[vertex_id]]) { float2 q[4] = { {-1,-1}, {1,-1}, {-1,1}, {1,1} }; V o; o.p = float4(q[vid], 0, 1); return o; }\n"
     "fragment float4 fs(V in [[stage_in]]) { return float4(0.2, 0.2, 0.2, 1.0); }\n"
     "kernel void cs(texture2d<float, access::write> t [[texture(0)]], uint2 g [[thread_position_in_grid]]) { t.write(float4(0.2, 0.2, 0.2, 1.0), g); }\n";

enum { W = 64, H = 64 };

static IOSurfaceRef make_surface(void) {
    return IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') });
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("no Metal device\n"); return 1; }
        printf("device: %s\n", dev.name.UTF8String);
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&err];
        if (!lib) { printf("library: %s\n", err.description.UTF8String); return 1; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
        id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs"] error:&err];
        if (!ps || !cps) { printf("pipeline: %s\n", err.description.UTF8String); return 1; }

        int bad = 0;
        for (int kind = 0; kind < 6; kind++) {
            const BOOL fromSurface = kind == 2 || kind == 3 || kind == 5, view = kind == 1 || kind == 3, compute = kind >= 4;
            const char *names[] = {"render, sRGB texture", "render, sRGB view of a UNORM texture", "render, sRGB texture of an IOSurface",
                                   "render, sRGB view of a UNORM IOSurface texture", "compute, sRGB texture", "compute, sRGB texture of an IOSurface"};
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:view ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatBGRA8Unorm_sRGB width:W height:H mipmapped:NO];
            d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | (view ? MTLTextureUsagePixelFormatView : 0);
            d.storageMode = MTLStorageModeManaged;
            IOSurfaceRef io = fromSurface ? make_surface() : NULL;
            id<MTLTexture> base = io ? [dev newTextureWithDescriptor:d iosurface:io plane:0] : [dev newTextureWithDescriptor:d];
            id<MTLTexture> target = view ? [base newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB] : base;
            if (!target) { printf("%-48s no texture\n", names[kind]); bad++; continue; }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            if (compute) {
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cps];
                [ce setTexture:target atIndex:0];
                [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce endEncoding];
            } else {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = target;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                [re setRenderPipelineState:ps];
                [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                [re endEncoding];
            }
            if (!io) { id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be synchronizeResource:base]; [be endEncoding]; }
            [cb commit];
            [cb waitUntilCompleted];
            uint8_t px[4];
            if (io) {
                IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL);
                memcpy(px, (uint8_t *)IOSurfaceGetBaseAddress(io) + (H / 2) * IOSurfaceGetBytesPerRow(io) + (W / 2) * 4, 4);
                IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
                CFRelease(io);
            } else {
                [base getBytes:px bytesPerRow:4 fromRegion:MTLRegionMake2D(W / 2, H / 2, 1, 1) mipmapLevel:0];
            }
            const int ok = abs(px[1] - 124) <= 2;
            bad += !ok;
            printf("%-48s stored %3d (expected 124, 51 is the value without the encoding): %s\n", names[kind], px[1], ok ? "ok" : "WRONG");
        }
        return bad ? 2 : 0;
    }
}
