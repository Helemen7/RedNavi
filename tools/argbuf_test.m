// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Argument buffers of buffers and constants. Part 1 writes the struct by hand with MTLBuffer.gpuAddress (what argument buffers tier 2 allow); part 2 fills the same struct through an
// MTLArgumentEncoder (setBuffer:offset:atIndex:, constantDataAtIndex:). The kernel reads two buffers and a constant through the struct and writes a third.
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/argbuf_test.m -o argbuf_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s\n", #c); fails++; } else printf("ok   %s\n", #c); } while (0)

static NSString *const src = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct Args { device const uint *in [[id(0)]]; device uint *out [[id(1)]]; uint scale [[id(2)]]; constant uint *add [[id(3)]]; };\n"
"kernel void k(constant Args &a [[buffer(0)]], uint tid [[thread_position_in_grid]]) { a.out[tid] = a.in[tid] * a.scale + a.add[0]; }\n";

enum { N = 64 };

static int run(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLComputePipelineState> ps, id<MTLBuffer> ab, id<MTLBuffer> in, id<MTLBuffer> out, id<MTLBuffer> add) {
    memset(out.contents, 0xEE, N * 4);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:ps];
    [e setBuffer:ab offset:0 atIndex:0];
    [e useResource:in usage:MTLResourceUsageRead];
    [e useResource:out usage:MTLResourceUsageWrite];
    [e useResource:add usage:MTLResourceUsageRead];
    [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const uint32_t *o = out.contents;
    const uint32_t *i = in.contents, *a = add.contents;
    int bad = 0;
    for (uint32_t t = 0; t < N; t++) if (o[t] != i[t] * 3 + a[0]) { if (bad++ < 4) printf("  thread %u: got %u want %u\n", t, o[t], i[t] * 3 + a[0]); }
    return bad;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("device %s, argumentBuffersSupport %ld\n", dev.name.UTF8String, (long)dev.argumentBuffersSupport);
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { printf("library: %s\n", err.description.UTF8String); return 1; }
        id<MTLFunction> fn = [lib newFunctionWithName:@"k"];
        id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:fn error:&err];
        CHECK(ps != nil);
        if (!ps) { printf("pipeline: %s\n", err.description.UTF8String); return 1; }
        id<MTLBuffer> in = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> add = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        for (uint32_t i = 0; i < N; i++) ((uint32_t *)in.contents)[i] = i * 5 + 1;
        ((uint32_t *)add.contents)[0] = 1000;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        CHECK(in.gpuAddress != 0 && out.gpuAddress != 0 && in.gpuAddress != out.gpuAddress);
        printf("gpuAddress in %llx out %llx add %llx\n", in.gpuAddress, out.gpuAddress, add.gpuAddress);
        // part 1: by hand
        id<MTLBuffer> ab = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        struct { uint64_t in, out; uint32_t scale, pad; uint64_t add; } *a = ab.contents;
        a->in = in.gpuAddress; a->out = out.gpuAddress; a->scale = 3; a->add = add.gpuAddress;
        CHECK(run(dev, q, ps, ab, in, out, add) == 0);
        // part 2: an argument encoder
        id<MTLArgumentEncoder> enc = [fn newArgumentEncoderWithBufferIndex:0];
        CHECK(enc != nil);
        if (enc) {
            printf("encodedLength %lu alignment %lu\n", (unsigned long)enc.encodedLength, (unsigned long)enc.alignment);
            id<MTLBuffer> ab2 = [dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
            [enc setArgumentBuffer:ab2 offset:0];
            [enc setBuffer:in offset:0 atIndex:0];
            [enc setBuffer:out offset:0 atIndex:1];
            *(uint32_t *)[enc constantDataAtIndex:2] = 3;
            [enc setBuffer:add offset:0 atIndex:3];
            CHECK(run(dev, q, ps, ab2, in, out, add) == 0);
        }
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
