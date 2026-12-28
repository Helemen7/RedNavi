// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
//
// Indirect command buffers with compute commands, filled by the CPU: three commands with pipelines and kernel buffers of their own, executed in one range, then
// one of them through an indirect range buffer; the encoder's own state must be unchanged after the call.
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/icb_test.m -o icb_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s\n", #c); fails++; } else printf("ok   %s\n", #c); } while (0)

static NSString *const src = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"kernel void mul(device uint *out [[buffer(0)]], constant uint &m [[buffer(1)]], uint tid [[thread_position_in_grid]]) { out[tid] = tid * m; }\n"
"kernel void add(device uint *out [[buffer(0)]], constant uint &m [[buffer(1)]], uint tid [[thread_position_in_grid]]) { out[tid] = tid + m; }\n";

enum { N = 32 };

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { printf("library: %s\n", err.description.UTF8String); return 1; }
        MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
        pd.supportIndirectCommandBuffers = YES;
        pd.computeFunction = [lib newFunctionWithName:@"mul"];
        id<MTLComputePipelineState> mul = [dev newComputePipelineStateWithDescriptor:pd options:0 reflection:nil error:&err];
        pd.computeFunction = [lib newFunctionWithName:@"add"];
        id<MTLComputePipelineState> add = [dev newComputePipelineStateWithDescriptor:pd options:0 reflection:nil error:&err];
        CHECK(mul && add);
        MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads;
        d.inheritPipelineState = NO; d.inheritBuffers = NO; d.maxKernelBufferBindCount = 2;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:d maxCommandCount:4 options:0];
        CHECK(icb != nil && icb.size == 4);
        if (!icb) return 1;
        id<MTLBuffer> o[4], m[4];
        for (int i = 0; i < 4; i++) {
            o[i] = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
            m[i] = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
            *(uint32_t *)m[i].contents = 10 * (i + 1);
            memset(o[i].contents, 0xEE, N * 4);
        }
        for (int i = 0; i < 3; i++) {
            id<MTLIndirectComputeCommand> c = [icb indirectComputeCommandAtIndex:i];
            [c setKernelBuffer:o[i] offset:0 atIndex:0];
            [c setKernelBuffer:m[i] offset:0 atIndex:1];
            [c setComputePipelineState:i == 2 ? add : mul];
            [c concurrentDispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLBuffer> rangeBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        ((uint32_t *)rangeBuf.contents)[0] = 1; ((uint32_t *)rangeBuf.contents)[1] = 1;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:mul];
        for (int i = 0; i < 3; i++) { [e useResource:o[i] usage:MTLResourceUsageWrite]; [e useResource:m[i] usage:MTLResourceUsageRead]; }      // only the commands name them
        [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 3)];
        // the encoder's state is its own again: a plain dispatch with the pipeline and buffers it holds
        [e setBuffer:o[3] offset:0 atIndex:0];
        [e setBuffer:m[3] offset:0 atIndex:1];
        [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        int bad = 0;
        for (int i = 0; i < 4; i++) {
            const uint32_t *p = o[i].contents, mv = 10 * (i + 1);
            for (uint32_t t = 0; t < N; t++) {
                const uint32_t want = i == 2 ? t + mv : t * mv;
                if (p[t] != want) { if (bad++ < 4) printf("  out[%d][%u] = %u want %u\n", i, t, p[t], want); }
            }
        }
        CHECK(bad == 0);
        // a range of one command, given by an indirect buffer
        for (int i = 0; i < 4; i++) memset(o[i].contents, 0xEE, N * 4);
        cb = [q commandBuffer];
        e = [cb computeCommandEncoder];
        [e setComputePipelineState:mul];
        for (int i = 0; i < 3; i++) { [e useResource:o[i] usage:MTLResourceUsageWrite]; [e useResource:m[i] usage:MTLResourceUsageRead]; }      // only the commands name them
        [e executeCommandsInBuffer:icb indirectBuffer:rangeBuf indirectBufferOffset:0];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(((uint32_t *)o[0].contents)[1] == 0xEEEEEEEEu && ((uint32_t *)o[1].contents)[3] == 60 && ((uint32_t *)o[2].contents)[1] == 0xEEEEEEEEu);
    }
    printf(fails ? "FAILED\n" : "all passed\n");
    return fails != 0;
}
