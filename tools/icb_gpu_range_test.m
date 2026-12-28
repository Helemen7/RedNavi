// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 vv1raq and RedNavi contributors
//
// Issue #83: an indirect command buffer execution range written by the GPU earlier in the same command buffer.
// The CPU encodes commands; a compute kernel in the same command buffer writes the range {location, length} into an
// indirect buffer; executeCommandsInBuffer:indirectBuffer:indirectBufferOffset: must see that GPU-written range.
//
// Current RedNavi runtime plugin replays ICBs on the CPU and reads the range at encode time, so this is expected to
// FAIL there until GPU-side ICB execution / deferred range read exists.
//
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/icb_gpu_range_test.m -o icb_gpu_range_test
// Passes on an Intel GPU with Apple's driver (macOS 26). Not run in this form on the RX 7800 XT with the runtime plug-in.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <string.h>

static int fails;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL %s\n", msg); fails++; } else printf("ok   %s\n", msg); } while (0)

static NSString *const src = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"kernel void mul(device uint *out [[buffer(0)]], constant uint &m [[buffer(1)]], uint tid [[thread_position_in_grid]]) { out[tid] = tid * m; }\n"
"kernel void add(device uint *out [[buffer(0)]], constant uint &m [[buffer(1)]], uint tid [[thread_position_in_grid]]) { out[tid] = tid + m; }\n"
"kernel void write_range(device uint *range [[buffer(0)]], constant uint *vals [[buffer(1)]], uint tid [[thread_position_in_grid]]) {\n"
"    if (tid == 0) { range[0] = vals[0]; range[1] = vals[1]; }\n"
"}\n";

enum { N = 32 };

static id<MTLComputePipelineState> makePipeline(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name, BOOL indirect, NSError **err) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) return nil;
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = fn;
    d.supportIndirectCommandBuffers = indirect;
    return [dev newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:err];
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("no Metal device\n"); return 2; }
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { printf("library: %s\n", err.localizedDescription.UTF8String); return 2; }
        id<MTLComputePipelineState> mul = makePipeline(dev, lib, @"mul", YES, &err);
        id<MTLComputePipelineState> add = makePipeline(dev, lib, @"add", YES, &err);
        id<MTLComputePipelineState> writeRange = makePipeline(dev, lib, @"write_range", NO, &err);
        if (!mul || !add || !writeRange) { printf("pipelines: %s\n", err.localizedDescription.UTF8String); return 2; }

        MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads;
        d.inheritPipelineState = NO;
        d.inheritBuffers = NO;
        d.maxKernelBufferBindCount = 2;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:d maxCommandCount:4 options:0];
        CHECK(icb != nil && icb.size == 4, "icb created");
        if (!icb) return 1;

        id<MTLBuffer> out[3], mulBy[3];
        for (int i = 0; i < 3; i++) {
            out[i] = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
            mulBy[i] = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
            *(uint32_t *)mulBy[i].contents = 10 * (i + 1); // 10, 20, 30
            memset(out[i].contents, 0xEE, N * 4);
        }
        // cmd 0: out[0][t] = t * 10  (mul)
        // cmd 1: out[1][t] = t * 20  (mul)
        // cmd 2: out[2][t] = t + 30  (add, own pipeline)
        for (int i = 0; i < 3; i++) {
            id<MTLIndirectComputeCommand> c = [icb indirectComputeCommandAtIndex:i];
            [c setComputePipelineState:i == 2 ? add : mul];
            [c setKernelBuffer:out[i] offset:0 atIndex:0];
            [c setKernelBuffer:mulBy[i] offset:0 atIndex:1];
            [c concurrentDispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
        }

        // Indirect range buffer starts with a wrong/empty range. The GPU will write {1, 2}.
        id<MTLBuffer> rangeBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        ((uint32_t *)rangeBuf.contents)[0] = 0;
        ((uint32_t *)rangeBuf.contents)[1] = 0;
        id<MTLBuffer> rangeVals = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        ((uint32_t *)rangeVals.contents)[0] = 1; // location
        ((uint32_t *)rangeVals.contents)[1] = 2; // length  -> execute commands 1 and 2

        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];

        // 1) GPU writes the execution range into rangeBuf.
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:writeRange];
        [ce setBuffer:rangeBuf offset:0 atIndex:0];
        [ce setBuffer:rangeVals offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];

        // 2) Execute ICB using the range the GPU just wrote (same command buffer).
        ce = [cb computeCommandEncoder];
        for (int i = 0; i < 3; i++) {
            [ce useResource:out[i] usage:MTLResourceUsageWrite];
            [ce useResource:mulBy[i] usage:MTLResourceUsageRead];
        }
        [ce executeCommandsInBuffer:icb indirectBuffer:rangeBuf indirectBufferOffset:0];
        [ce endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusError) {
            printf("command buffer error: %s\n", cb.error.localizedDescription.UTF8String);
        }

        uint32_t r0 = ((uint32_t *)rangeBuf.contents)[0];
        uint32_t r1 = ((uint32_t *)rangeBuf.contents)[1];
        printf("  range buffer after GPU write: {location=%u, length=%u}\n", r0, r1);

        // Expected if GPU-written range is honored: cmd 1 and cmd 2 ran, cmd 0 did not.
        const uint32_t *p0 = out[0].contents;
        const uint32_t *p1 = out[1].contents;
        const uint32_t *p2 = out[2].contents;
        int bad0 = 0, bad1 = 0, bad2 = 0;
        for (uint32_t t = 0; t < N; t++) {
            if (p0[t] != 0xEEEEEEEEu) bad0++;             // untouched
            if (p1[t] != t * 20) bad1++;                   // mul by 20
            if (p2[t] != t + 30) bad2++;                   // add 30
        }
        if (bad0) printf("  out[0] changed (%d slots) but range should have skipped cmd 0\n", bad0);
        if (bad1) printf("  out[1] mismatch (%d slots), first bad=%u want=%u\n", bad1, p1[1], 20u);
        if (bad2) printf("  out[2] mismatch (%d slots), first bad=%u want=%u\n", bad2, p2[1], 31u);
        CHECK(bad0 == 0, "cmd 0 skipped (GPU-written range start honored)");
        CHECK(bad1 == 0, "cmd 1 executed (mul)");
        CHECK(bad2 == 0, "cmd 2 executed (add)");
    }
    printf(fails ? "FAILED\n" : "all passed\n");
    return fails != 0;
}
