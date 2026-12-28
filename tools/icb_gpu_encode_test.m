// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 vv1raq and RedNavi contributors
//
// Issue #83: a shader encodes commands into an indirect command buffer earlier in the same command buffer.
// A compute kernel writes an ICB command (buffers + dispatch) via the command_buffer argument; a later compute
// encoder executes the ICB. This covers the "shader encodes commands" / GPU-written command case.
//
// Current RedNavi runtime plugin does not expose a GPU-resource ICB (gpuResourceID returns 0) and replays
// CPU-encoded commands, so this is expected to FAIL until GPU-side ICB support exists.
//
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/icb_gpu_encode_test.m -o icb_gpu_encode_test
// Not tested (written on Windows; needs a run on macOS with the runtime plug-in; MSL/binding details may need adjustment).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <string.h>

static int fails;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL %s\n", msg); fails++; } else printf("ok   %s\n", msg); } while (0)

static NSString *const src = @
"#include <metal_stdlib>\n"
"#include <metal_command_buffer>\n"
"using namespace metal;\n"
"kernel void mul(device uint *out [[buffer(0)]], constant uint &m [[buffer(1)]], uint tid [[thread_position_in_grid]]) {\n"
"    out[tid] = tid * m;\n"
"}\n"
"struct Icb { command_buffer cb [[id(0)]]; };\n"
"// Encodes one compute command into the indirect command buffer.\n"
"kernel void encode(device Icb &icb [[buffer(0)]],\n"
"                   device uint *out [[buffer(1)]],\n"
"                   constant uint *m [[buffer(2)]],\n"
"                   uint tid [[thread_position_in_grid]]) {\n"
"    if (tid != 0) return;\n"
"    compute_command cmd(icb.cb, 0);\n"
"    cmd.set_kernel_buffer(out, 0);\n"
"    cmd.set_kernel_buffer(m, 1);\n"
"    cmd.concurrent_dispatch_threadgroups(uint3(1, 1, 1), uint3(32, 1, 1));\n"
"}\n";

enum { N = 32 };

static id<MTLComputePipelineState> makePipeline(id<MTLDevice> dev, id<MTLFunction> fn, BOOL indirect, NSError **err) {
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
        printf("device: %s\n", dev.name.UTF8String);
        NSError *err = nil;
        MTLCompileOptions *opts = [MTLCompileOptions new];
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
        if (!lib) { printf("library: %s\n", err.localizedDescription.UTF8String); return 2; }
        id<MTLFunction> mulFn = [lib newFunctionWithName:@"mul"];
        id<MTLFunction> encFn = [lib newFunctionWithName:@"encode"];
        CHECK(mulFn != nil, "mul function");
        CHECK(encFn != nil, "encode function");
        if (!mulFn || !encFn) return 2;

        id<MTLComputePipelineState> mul = makePipeline(dev, mulFn, YES, &err);
        id<MTLComputePipelineState> encoder = makePipeline(dev, encFn, NO, &err);
        if (!mul || !encoder) { printf("pipelines: %s\n", err.localizedDescription.UTF8String); return 2; }

        MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        d.inheritPipelineState = YES;   // encoder does not set pipeline
        d.inheritBuffers = NO;
        d.maxKernelBufferBindCount = 2;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:d maxCommandCount:1 options:0];
        CHECK(icb != nil, "icb created");
        if (!icb) return 1;

        // The target buffers for the command that the GPU will encode.
        id<MTLBuffer> out = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> mulBy = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(out.contents, 0xEE, N * 4);
        *(uint32_t *)mulBy.contents = 7;

        id<MTLArgumentEncoder> ae = [encFn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> args = [dev newBufferWithLength:ae.encodedLength options:MTLResourceStorageModeShared];
        [ae setArgumentBuffer:args offset:0];
        [ae setIndirectCommandBuffer:icb atIndex:0];

        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];

        // 1) GPU encodes command 0 into the ICB.
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:encoder];
        [ce setBuffer:args offset:0 atIndex:0];
        [ce useResource:icb usage:MTLResourceUsageWrite];
        [ce setBuffer:out offset:0 atIndex:1];
        [ce setBuffer:mulBy offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];

        // 2) Execute the GPU-encoded command in the same command buffer.
        ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:mul];
        [ce useResource:out usage:MTLResourceUsageWrite];
        [ce useResource:mulBy usage:MTLResourceUsageRead];
        [ce executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
        [ce endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusError) {
            printf("command buffer error: %s\n", cb.error.localizedDescription.UTF8String);
        }

        uint32_t *p = out.contents;
        int bad = 0;
        for (uint32_t t = 0; t < N; t++) {
            const uint32_t want = t * 7;
            if (p[t] != want) { if (bad < 4) printf("  out[%u] = %u want %u\n", t, p[t], want); bad++; }
        }
        CHECK(bad == 0, "GPU-encoded ICB command executed");
    }
    printf(fails ? "FAILED\n" : "all passed\n");
    return fails != 0;
}
