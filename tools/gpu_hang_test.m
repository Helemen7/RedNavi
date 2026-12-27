// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
//
// Hangs the graphics queue on purpose: a compute shader that never ends. The kext must drop it after rednavi_hang_ms (8 s), and the queue must work again for this program
// and for the others. The command buffer must end with an error. It stops the whole desktop until the reset, and a card that does not recover needs a reboot: do not run it on a machine that is in use.
// The loop ends when a[0] is not 0, so after 60 s without a reset the program ends it from the CPU.
// Build: clang -fobjc-arc -framework Foundation -framework Metal tools/gpu_hang_test.m -o gpu_hang_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <time.h>

static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void forever(device atomic_uint *a [[buffer(0)]]) { while (atomic_load_explicit(&a[0], memory_order_relaxed) == 0) atomic_fetch_add_explicit(&a[1], 1, memory_order_relaxed); }\n"
    "kernel void count(device atomic_uint *a [[buffer(0)]]) { atomic_fetch_add_explicit(&a[2], 1, memory_order_relaxed); }\n";

static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

static id<MTLCommandBuffer> run(id<MTLCommandQueue> q, id<MTLComputePipelineState> p, id<MTLBuffer> b, NSUInteger threads) {
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
    [e setComputePipelineState:p];
    [e setBuffer:b offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e endEncoding];
    [c commit];
    return c;
}

// The counting shader on a queue of a device: 0 when it gives the right number.
static int check(const char *when, id<MTLDevice> d, id<MTLComputePipelineState> count) {
    id<MTLBuffer> b = [d newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = run([d newCommandQueue], count, b, 4096);
    [c waitUntilCompleted];
    const uint32_t n = ((uint32_t *)b.contents)[2];
    printf("%s: status %lu, counted %u of 4096%s%s\n", when, (unsigned long)c.status, n, c.error ? ", " : "", c.error ? c.error.localizedDescription.UTF8String : "");
    return n != 4096 || c.status != MTLCommandBufferStatusCompleted;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        NSError *err = nil;
        id<MTLLibrary> lib = [d newLibraryWithSource:source options:nil error:&err];
        id<MTLComputePipelineState> forever = lib ? [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"forever"] error:&err] : nil;
        id<MTLComputePipelineState> count = forever ? [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"count"] error:&err] : nil;
        if (!count) { printf("no pipeline: %s\n", err.localizedDescription.UTF8String); return 2; }
        if (check("before", d, count)) return 1;
        if (argc > 1 && !strcmp(argv[1], "check")) return 0;
        id<MTLBuffer> b = [d newBufferWithLength:64 options:MTLResourceStorageModeShared];
        volatile uint32_t *a = b.contents;
        const double t = now();
        id<MTLCommandBuffer> c = run([d newCommandQueue], forever, b, 64);
        while (c.status < MTLCommandBufferStatusCompleted && now() - t < 60) [NSThread sleepForTimeInterval:0.05];
        const BOOL dropped = c.status >= MTLCommandBufferStatusCompleted;
        printf("endless shader: %s after %.1f s, status %lu, %u turns, error: %s\n", dropped ? "ended" : "STILL RUNNING", now() - t, (unsigned long)c.status, a[1],
               c.error ? c.error.description.UTF8String : "none");
        a[0] = 1;
        const BOOL told = c.status == MTLCommandBufferStatusError && c.error.code == MTLCommandBufferErrorTimeout;
        if (dropped && !told) printf("the dropped command buffer does not end with a timeout error\n");
        const int bad = !dropped || !told;
        const int after = check("after, same device", d, count);
        printf("%s\n", bad || after ? "NOT OK" : "ok");
        return bad || after;
    }
}
