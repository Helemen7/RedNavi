// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Visible function tables on the default Metal device: a kernel that calls functions through a visible_function_table, with the table filled with function handles of the pipeline,
// then filled again with other handles (same pipeline, no new compile), a slot set to nil, and handles of a function that is not linked.
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/function_table_test.m -o function_table_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s\n", #c); fails++; } else printf("ok   %s\n", #c); } while (0)

static NSString *const src = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"[[visible]] uint addOne(uint x) { return x + 1; }\n"
"[[visible]] uint timesThree(uint x) { return x * 3; }\n"
"[[visible]] uint square(uint x) { return x * x; }\n"
"[[visible]] uint notLinked(uint x) { return 7; }\n"
"kernel void k(device uint *o [[buffer(0)]], visible_function_table<uint(uint)> table [[buffer(1)]], uint tid [[thread_position_in_grid]]) {\n"
"    o[tid] = table[tid & 3](tid + 10);\n"
"}\n";

static void run(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLComputePipelineState> ps, id<MTLVisibleFunctionTable> t, uint32_t *out, uint32_t n) {
    id<MTLBuffer> b = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
    memset(b.contents, 0xEE, n * 4);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:ps];
    [e setBuffer:b offset:0 atIndex:0];
    [e setVisibleFunctionTable:t atBufferIndex:1];
    [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(n, 1, 1)];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    memcpy(out, b.contents, n * 4);
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("device %s\n", dev.name.UTF8String);
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { printf("library: %s\n", err.description.UTF8String); return 1; }
        id<MTLFunction> add = [lib newFunctionWithName:@"addOne"], mul = [lib newFunctionWithName:@"timesThree"], sq = [lib newFunctionWithName:@"square"], nl = [lib newFunctionWithName:@"notLinked"];
        MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
        pd.computeFunction = [lib newFunctionWithName:@"k"];
        MTLLinkedFunctions *lf = [MTLLinkedFunctions new];
        lf.functions = @[add, mul, sq];
        pd.linkedFunctions = lf;
        id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithDescriptor:pd options:MTLPipelineOptionNone reflection:nil error:&err];
        CHECK(ps != nil);
        if (!ps) { printf("pipeline: %s\n", err.description.UTF8String); return 1; }
        id<MTLFunctionHandle> hAdd = [ps functionHandleWithFunction:add], hMul = [ps functionHandleWithFunction:mul], hSq = [ps functionHandleWithFunction:sq];
        CHECK(hAdd && hMul && hSq);
        CHECK([[hAdd name] isEqualToString:@"addOne"]);
        CHECK([ps functionHandleWithFunction:nl] == nil);
        MTLVisibleFunctionTableDescriptor *td = [MTLVisibleFunctionTableDescriptor new];
        td.functionCount = 4;
        id<MTLVisibleFunctionTable> t = [ps newVisibleFunctionTableWithDescriptor:td];
        CHECK(t != nil);
        if (!t) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        enum { N = 16 };
        uint32_t o[N];
        // slots 0..3: addOne, timesThree, square, addOne
        [t setFunction:hAdd atIndex:0]; [t setFunction:hMul atIndex:1]; [t setFunction:hSq atIndex:2]; [t setFunction:hAdd atIndex:3];
        run(dev, q, ps, t, o, N);
        int bad = 0;
        for (uint32_t i = 0; i < N; i++) {
            uint32_t x = i + 10, want = (i & 3) == 1 ? x * 3 : (i & 3) == 2 ? x * x : x + 1;
            if (o[i] != want) { printf("  thread %u: got %u want %u\n", i, o[i], want); bad++; }
        }
        CHECK(bad == 0);
        // the same pipeline, other functions in the slots
        [t setFunction:hSq atIndex:0]; [t setFunction:hAdd atIndex:1]; [t setFunction:hMul atIndex:2]; [t setFunction:hMul atIndex:3];
        run(dev, q, ps, t, o, N);
        bad = 0;
        for (uint32_t i = 0; i < N; i++) {
            uint32_t x = i + 10, want = (i & 3) == 0 ? x * x : (i & 3) == 1 ? x + 1 : x * 3;
            if (o[i] != want) { printf("  thread %u: got %u want %u\n", i, o[i], want); bad++; }
        }
        CHECK(bad == 0);
        // setFunctions:withRange:
        id<MTLFunctionHandle> hs[4] = {hMul, hMul, hAdd, hSq};
        [t setFunctions:hs withRange:NSMakeRange(0, 4)];
        run(dev, q, ps, t, o, N);
        bad = 0;
        for (uint32_t i = 0; i < N; i++) {
            uint32_t x = i + 10, want = (i & 3) < 2 ? x * 3 : (i & 3) == 2 ? x + 1 : x * x;
            if (o[i] != want) { printf("  thread %u: got %u want %u\n", i, o[i], want); bad++; }
        }
        CHECK(bad == 0);
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
