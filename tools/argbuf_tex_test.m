// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// A texture and a sampler in an argument buffer, set through MTLArgumentEncoder (setTexture:atIndex:, setSamplerState:atIndex:). The kernel reads texels through the struct.
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/argbuf_tex_test.m -o argbuf_tex_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s\n", #c); fails++; } else printf("ok   %s\n", #c); } while (0)

static NSString *const src = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct Args { texture2d<float, access::read> t [[id(0)]]; device float *out [[id(1)]]; sampler s [[id(2)]]; texture2d<float> u [[id(3)]]; };\n"
"kernel void k(constant Args &a [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
"  a.out[tid] = a.t.read(uint2(tid, 0)).x + a.u.sample(a.s, float2((tid + 0.5) / 16.0, 0.5)).x * 1000.0; }\n";
// textures only (run with the argument "tex"): isolates texture reads from the sampler
static NSString *const srcTex = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct Args { texture2d<float, access::read> t [[id(0)]]; device float *out [[id(1)]]; };\n"
"kernel void k(constant Args &a [[buffer(0)]], uint tid [[thread_position_in_grid]]) { a.out[tid] = a.t.read(uint2(tid, 0)).x + 500.0; }\n";

enum { N = 16 };

int main(int argc, char **argv) {
    const int texOnly = argc > 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:texOnly ? srcTex : src options:nil error:&err];
        if (!lib) { printf("library: %s\n", err.description.UTF8String); return 1; }
        id<MTLFunction> fn = [lib newFunctionWithName:@"k"];
        id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:fn error:&err];
        CHECK(ps != nil);
        if (!ps) { printf("pipeline: %s\n", err.description.UTF8String); return 1; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:N height:1 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td], u = [dev newTextureWithDescriptor:td];
        float tv[N], uv[N];
        for (int i = 0; i < N; i++) { tv[i] = i * 2 + 1; uv[i] = 0.5f; }
        [t replaceRegion:MTLRegionMake2D(0, 0, N, 1) mipmapLevel:0 withBytes:tv bytesPerRow:N * 4];
        [u replaceRegion:MTLRegionMake2D(0, 0, N, 1) mipmapLevel:0 withBytes:uv bytesPerRow:N * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest; sd.supportArgumentBuffers = YES;
        id<MTLSamplerState> s = [dev newSamplerStateWithDescriptor:sd];
        id<MTLBuffer> out = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
        id<MTLArgumentEncoder> enc = [fn newArgumentEncoderWithBufferIndex:0];
        CHECK(enc != nil);
        if (!enc) return 1;
        id<MTLBuffer> ab = [dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
        [enc setArgumentBuffer:ab offset:0];
        [enc setTexture:t atIndex:0];
        [enc setBuffer:out offset:0 atIndex:1];
        if (!texOnly) { [enc setSamplerState:s atIndex:2]; [enc setTexture:u atIndex:3]; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        memset(out.contents, 0, N * 4);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:ps];
        [e setBuffer:ab offset:0 atIndex:0];
        [e useResource:t usage:MTLResourceUsageRead];
        if (!texOnly) [e useResource:u usage:MTLResourceUsageRead];
        [e useResource:out usage:MTLResourceUsageWrite];
        [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const float *o = out.contents;
        int bad = 0;
        for (int i = 0; i < N; i++) if (o[i] != tv[i] + 500.0f) { if (bad++ < 4) printf("  thread %d: got %g want %g\n", i, o[i], tv[i] + 500.0f); }
        CHECK(bad == 0);
    }
    printf(fails ? "FAILED\n" : "all passed\n");
    return fails != 0;
}
