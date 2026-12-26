// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Compute, blits, events and no-copy memory through Metal itself: what an application does, on whatever Metal device this process gets.
//   xcrun metal -o rt_compute_test.metallib rt_compute_test.metal
//   clang -fobjc-arc -framework Foundation -framework Metal -framework CoreGraphics -framework QuartzCore rt_compute_test.m -o rt_compute_test
//   rt_compute_test rt_compute_test.metallib [command buffers of the last part]
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <mach/mach.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
enum { N = 100000 };
static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void square(device uint *v [[buffer(0)]], device atomic_uint &sum [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
    "  v[i] = v[i] * v[i]; atomic_fetch_add_explicit(&sum, v[i], memory_order_relaxed); }\n";

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) return 2;
        setvbuf(stdout, NULL, _IOLBF, 0);
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        printf("device: %s (%s)\n", d.name.UTF8String, class_getName([d class]));
        if (!d) return 2;
        id<MTLCommandQueue> q = [d newCommandQueue];
        printf("queue: %s\n", class_getName([(id)q class]));
        NSError *e = nil;
        id<MTLLibrary> lib = [d newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&e];
        CHECK(lib && [lib.functionNames isEqual:@[@"affine"]], "library: %s", e.localizedDescription.UTF8String);
        MTLFunctionConstantValues *k = [MTLFunctionConstantValues new];
        int times = 5, plus = -9;
        [k setConstantValue:&times type:MTLDataTypeInt atIndex:3];
        [k setConstantValue:&plus type:MTLDataTypeInt withName:@"offset"];
        for (int i = 0; i < 200; i++) @autoreleasepool { CHECK([lib newFunctionWithName:@"affine" constantValues:k error:&e], "constants, round %d", i); }
        id<MTLComputePipelineState> affine = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"affine" constantValues:k error:&e] error:&e];
        CHECK(affine, "pipeline: %s", e.localizedDescription.UTF8String);
        CHECK(![lib newFunctionWithName:@"nothing"], "a function that does not exist");
        id<MTLLibrary> made = [d newLibraryWithSource:source options:nil error:&e];
        CHECK(made, "source: %s", e.localizedDescription.UTF8String);
        __block id<MTLComputePipelineState> square = nil;
        dispatch_semaphore_t built = dispatch_semaphore_create(0);
        [d newComputePipelineStateWithFunction:[made newFunctionWithName:@"square"] completionHandler:^(id<MTLComputePipelineState> p, NSError *why) {
            if (!p) printf("source pipeline: %s\n", why.localizedDescription.UTF8String);
            square = p;
            dispatch_semaphore_signal(built);
        }];
        dispatch_semaphore_wait(built, DISPATCH_TIME_FOREVER);
        CHECK(square, "pipeline from source");
        if (bad) return 1;
        printf("limits: %lu threads, width %lu\n", (unsigned long)affine.maxTotalThreadsPerThreadgroup, (unsigned long)affine.threadExecutionWidth);

        // Private memory between two copies, a kernel in the middle, a grid that is no multiple of the threadgroup.
        id<MTLBuffer> up = [d newBufferWithLength:N * 4 options:MTLResourceStorageModeShared], in = [d newBufferWithLength:N * 4 options:MTLResourceStorageModePrivate];
        id<MTLBuffer> out = [d newBufferWithLength:N * 4 options:MTLResourceStorageModePrivate], down = [d newBufferWithLength:N * 4 options:MTLResourceStorageModeManaged];
        CHECK(!in.contents && up.contents, "contents");
        int *u = up.contents;
        for (int i = 0; i < N; i++) u[i] = i;
        id<MTLCommandBuffer> c = [q commandBuffer];
        id<MTLBlitCommandEncoder> b = [c blitCommandEncoder];
        [b copyFromBuffer:up sourceOffset:0 toBuffer:in destinationOffset:0 size:N * 4];
        [b endEncoding];
        id<MTLComputeCommandEncoder> x = [c computeCommandEncoder];
        int seed = 1000;
        [x setComputePipelineState:affine];
        [x setBuffers:(id<MTLBuffer>[]){in, out} offsets:(NSUInteger[]){0, 0} withRange:NSMakeRange(0, 2)];
        [x setBytes:&seed length:4 atIndex:2];
        [x dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(96, 1, 1)];
        [x endEncoding];
        b = [c blitCommandEncoder];
        [b copyFromBuffer:out sourceOffset:0 toBuffer:down destinationOffset:0 size:N * 4];
        [b synchronizeResource:down];
        [b endEncoding];
        __block int scheduled = 0, completed = 0;
        [c addScheduledHandler:^(id<MTLCommandBuffer> y) { scheduled++; }];
        [c addCompletedHandler:^(id<MTLCommandBuffer> y) { completed += y.status == MTLCommandBufferStatusCompleted; }];
        const CFTimeInterval before = CACurrentMediaTime();
        [c commit];
        [c waitUntilCompleted];
        const CFTimeInterval after = CACurrentMediaTime();
        CHECK(c.status == MTLCommandBufferStatusCompleted && !c.error, "status %lu, %s", (unsigned long)c.status, c.error.localizedDescription.UTF8String);
        CHECK(scheduled == 1 && completed == 1, "handlers: %d scheduled, %d completed", scheduled, completed);
        CHECK(c.GPUStartTime >= before - 0.01 && c.GPUEndTime <= after + 0.01 && c.GPUEndTime >= c.GPUStartTime, "GPU times %f to %f, host %f to %f", c.GPUStartTime, c.GPUEndTime, before, after);
        int wrong = 0;
        const int *o = down.contents;
        for (int i = 0; i < N; i++) wrong += o[i] != i * 5 - 9 + 1000;
        CHECK(!wrong, "affine: %d wrong", wrong);

        // The caller's own pages, and an event between two queues.
        vm_address_t pages = 0;
        const size_t bytes = 1 << 20;
        vm_allocate(mach_task_self(), &pages, bytes, VM_FLAGS_ANYWHERE);
        uint32_t *v = (uint32_t *)pages, want = 0;
        for (uint32_t i = 0; i < bytes / 4; i++) { v[i] = i; want += i * i; }
        dispatch_semaphore_t freed = dispatch_semaphore_create(0);
        @autoreleasepool {
            id<MTLBuffer> own = [d newBufferWithBytesNoCopy:v length:bytes options:0 deallocator:^(void *p, NSUInteger n) { dispatch_semaphore_signal(freed); }];
            id<MTLBuffer> sum = [d newBufferWithLength:4 options:0];
            CHECK(own && own.contents == v, "no-copy buffer");
            id<MTLSharedEvent> ev = [d newSharedEvent];
            id<MTLCommandQueue> q2 = [d newCommandQueueWithMaxCommandBufferCount:4];
            id<MTLCommandBuffer> second = [q2 commandBuffer], first = [q commandBuffer];
            [second encodeWaitForEvent:ev value:7];
            b = [second blitCommandEncoder];
            [b fillBuffer:own range:NSMakeRange(0, 4096) value:0xee];
            [b endEncoding];
            [second commit];
            x = [first computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
            [x setComputePipelineState:square];
            [x setBuffer:own offset:0 atIndex:0];
            [x setBuffer:sum offset:0 atIndex:1];
            [x dispatchThreads:MTLSizeMake(bytes / 4, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [x endEncoding];
            [first encodeSignalEvent:ev value:7];
            dispatch_semaphore_t told = dispatch_semaphore_create(0);
            [ev notifyListener:[MTLSharedEventListener new] atValue:7 block:^(id<MTLSharedEvent> y, uint64_t value) { dispatch_semaphore_signal(told); }];
            [first commit];
            [second waitUntilCompleted];
            CHECK(!dispatch_semaphore_wait(told, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), "listener");
            CHECK(ev.signaledValue == 7, "event value %llu", ev.signaledValue);
            CHECK(*(uint32_t *)sum.contents == want, "sum %u, not %u", *(uint32_t *)sum.contents, want);
            wrong = 0;
            for (uint32_t i = 0; i < bytes / 4; i++) wrong += v[i] != (i < 1024 ? 0xeeeeeeee : i * i);
            CHECK(!wrong, "no-copy: %d wrong", wrong);
        }
        CHECK(!dispatch_semaphore_wait(freed, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), "the deallocator of the caller's pages");

        // Many small command buffers, none waited for but the last: each adds one to every element.
        const int rounds = argc > 2 ? atoi(argv[2]) : 2000;
        times = 1; plus = 1; seed = 0;
        [k setConstantValue:&times type:MTLDataTypeInt atIndex:3];
        [k setConstantValue:&plus type:MTLDataTypeInt withName:@"offset"];
        id<MTLComputePipelineState> inc = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"affine" constantValues:k error:&e] error:&e];
        id<MTLBuffer> n = [d newBufferWithLength:4096 options:0];
        __block _Atomic int ended = 0;
        const CFTimeInterval t0 = CACurrentMediaTime();
        id<MTLCommandBuffer> last = nil;
        for (int i = 0; i < rounds; i++) @autoreleasepool {
            last = [q commandBuffer];
            x = [last computeCommandEncoder];
            [x setComputePipelineState:inc];
            [x setBuffer:n offset:0 atIndex:0];
            [x setBuffer:n offset:0 atIndex:1];
            [x setBytes:&seed length:4 atIndex:2];
            [x dispatchThreads:MTLSizeMake(1024, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [x endEncoding];
            [last addCompletedHandler:^(id<MTLCommandBuffer> y) { ended++; }];
            [last commit];
        }
        [last waitUntilCompleted];
        const CFTimeInterval t1 = CACurrentMediaTime();
        wrong = 0;
        for (int i = 0; i < 1024; i++) wrong += ((int *)n.contents)[i] != rounds;
        CHECK(!wrong && ended == rounds, "%d command buffers: %d wrong (first %d), %d completed", rounds, wrong, *(int *)n.contents, ended);
        printf("%d command buffers: %.1f us each\n", rounds, (t1 - t0) * 1e6 / rounds);
        printf(bad ? "%d failed\n" : "all passed\n", bad);
    }
    return bad != 0;
}
