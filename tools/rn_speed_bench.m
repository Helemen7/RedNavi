// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// What an application pays for the plug-in itself: CPU time to encode a draw and a dispatch, the latency of one small command buffer, and the time to make a pipeline.
//   clang -fobjc-arc -framework Foundation -framework Metal tools/rn_speed_bench.m -o rn_speed_bench
//   rn_speed_bench [tag]
// A pipeline's source holds the tag: a new tag is a shader no cache has seen ("first"), the same tag in a second run finds what the disk holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>

static double now_us(void) { static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb); return (double)mach_absolute_time() * tb.numer / tb.denom / 1e3; }

static int by_value(const void *a, const void *b) { return *(const double *)a < *(const double *)b ? -1 : 1; }
static double median(double *v, int n) { qsort(v, n, sizeof *v, by_value); return v[n / 2]; }

int main(int argc, char **argv) {
    @autoreleasepool {
        const unsigned tag = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : arc4random();
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [dev newCommandQueue];
        printf("%s, unified memory %d\n", dev.name.UTF8String, dev.hasUnifiedMemory);
        NSString *source = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 p [[position]]; float4 c; };\n"
            "vertex V vs(uint i [[vertex_id]], constant float4 &o [[buffer(0)]]) { V v; v.p = float4(float2(i & 1, i >> 1) * 0.1 + o.xy, 0, 1); v.c = o; return v; }\n"
            "fragment float4 fs(V v [[stage_in]]) { return v.c * %u.0; }\n"
            "kernel void k(device uint *out [[buffer(0)]], constant uint &n [[buffer(1)]], uint g [[thread_position_in_grid]]) { out[g] = g + n + %uu; }\n", tag % 1000 + 1, tag];
        NSError *e = nil;
        double t = now_us();
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&e];
        const double library = now_us() - t;
        if (!lib) { printf("library: %s\n", e.description.UTF8String); return 1; }
        t = now_us();
        id<MTLComputePipelineState> compute = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:&e];
        const double computeMade = now_us() - t;
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"vs"]; d.fragmentFunction = [lib newFunctionWithName:@"fs"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        t = now_us();
        id<MTLRenderPipelineState> render = [dev newRenderPipelineStateWithDescriptor:d error:&e];
        const double renderMade = now_us() - t;
        if (!compute || !render) { printf("pipeline: %s\n", e.description.UTF8String); return 1; }
        t = now_us();
        for (int i = 0; i < 100; i++) [dev newRenderPipelineStateWithDescriptor:d error:&e];
        const double renderAgain = (now_us() - t) / 100;
        printf("library from source %.0f us, compute pipeline %.0f us, render pipeline %.0f us, the same render pipeline again %.1f us\n", library, computeMade, renderMade, renderAgain);

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        pass.colorAttachments[0].texture = [dev newTextureWithDescriptor:td];
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        id<MTLBuffer> out = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];

        enum { N = 10000, ROUNDS = 20 };
        double encode[ROUNDS], whole[ROUNDS];
        for (int kind = 0; kind < 4; kind++) {
            for (int r = 0; r < ROUNDS; r++) @autoreleasepool {
                id<MTLCommandBuffer> c = [q commandBuffer];
                const double start = now_us();
                double done;
                if (kind < 2) {
                    id<MTLRenderCommandEncoder> x = [c renderCommandEncoderWithDescriptor:pass];
                    [x setRenderPipelineState:render];
                    const float o[4] = {0, 0, 0, 1};
                    [x setVertexBytes:o length:sizeof o atIndex:0];
                    for (int i = 0; i < N; i++) {
                        if (kind) [x setVertexBytes:o length:sizeof o atIndex:0];
                        [x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [x endEncoding];
                } else {
                    id<MTLComputeCommandEncoder> x = [c computeCommandEncoder];
                    [x setComputePipelineState:compute];
                    [x setBuffer:out offset:0 atIndex:0];
                    const uint32_t n = 1;
                    [x setBytes:&n length:4 atIndex:1];
                    for (int i = 0; i < N; i++) {
                        if (kind == 3) [x setBytes:&n length:4 atIndex:1];
                        [x dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
                    }
                    [x endEncoding];
                }
                done = now_us();
                [c commit]; [c waitUntilCompleted];
                encode[r] = (done - start) / N; whole[r] = now_us() - start;
                if (c.status != MTLCommandBufferStatusCompleted) { printf("command buffer: %s\n", c.error.description.UTF8String); return 1; }
            }
            static const char *const names[] = {"draw", "draw with new bytes", "dispatch", "dispatch with new bytes"};
            printf("%-24s %6.2f us to encode, %7.1f ms for %d with the wait\n", names[kind], median(encode, ROUNDS), median(whole, ROUNDS) / 1000, N);
        }

        enum { SUBMITS = 1000 };
        static double latency[SUBMITS];
        for (int i = 0; i < SUBMITS; i++) @autoreleasepool {
            const double start = now_us();
            id<MTLCommandBuffer> c = [q commandBuffer];
            id<MTLComputeCommandEncoder> x = [c computeCommandEncoder];
            [x setComputePipelineState:compute];
            [x setBuffer:out offset:0 atIndex:0];
            const uint32_t n = 1;
            [x setBytes:&n length:4 atIndex:1];
            [x dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
            [x endEncoding];
            [c commit]; [c waitUntilCompleted];
            latency[i] = now_us() - start;
        }
        printf("one dispatch, commit and wait: median %.1f us\n", median(latency, SUBMITS));

        t = now_us();
        for (int i = 0; i < 2000; i++) @autoreleasepool { [dev newBufferWithLength:256 options:MTLResourceStorageModeShared]; }
        printf("a 256-byte buffer made and freed: %.2f us\n", (now_us() - t) / 2000);
    }
    return 0;
}
