// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Linked functions without a visible function table: a kernel of one library calls a [[visible]] function that another library defines, and the pipeline links it
// (MTLLinkedFunctions.functions). Covers the direct-call path of the translator link (no table in the kernel).
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/linked_function_test.m -o linked_function_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static NSString *const srcFn = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"[[visible]] uint addOne(uint x) { return x + 1; }\n"
"[[visible]] uint timesThree(uint x) { return x * 3; }\n";
static NSString *const srcK = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"[[visible]] uint addOne(uint x);\n"
"[[visible]] uint timesThree(uint x);\n"
"kernel void k(device uint *o [[buffer(0)]], uint tid [[thread_position_in_grid]]) { o[tid] = timesThree(addOne(tid)); }\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("device %s\n", dev.name.UTF8String);
        NSError *err = nil;
        id<MTLLibrary> la = [dev newLibraryWithSource:srcFn options:nil error:&err];
        id<MTLLibrary> lb = la ? [dev newLibraryWithSource:srcK options:nil error:&err] : nil;
        if (!lb) { printf("library: %s\n", err.description.UTF8String); return 1; }
        MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
        pd.computeFunction = [lb newFunctionWithName:@"k"];
        MTLLinkedFunctions *lf = [MTLLinkedFunctions new];
        lf.functions = @[[la newFunctionWithName:@"addOne"], [la newFunctionWithName:@"timesThree"]];
        pd.linkedFunctions = lf;
        id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithDescriptor:pd options:MTLPipelineOptionNone reflection:nil error:&err];
        if (!ps) { printf("FAIL pipeline: %s\n", err.description.UTF8String); return 1; }
        enum { N = 64 };
        id<MTLBuffer> b = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
        memset(b.contents, 0xEE, N * 4);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:ps];
        [e setBuffer:b offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const uint32_t *o = b.contents;
        int bad = 0;
        for (uint32_t i = 0; i < N; i++) if (o[i] != (i + 1) * 3) { if (bad++ < 5) printf("  thread %u: got %u want %u\n", i, o[i], (i + 1) * 3); }
        printf(bad ? "FAIL %d wrong\n" : "ok   linked functions, no table (0 wrong)\n", bad);
        return bad != 0;
    }
}
