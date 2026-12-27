// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
//
// Every device atomic operation on a Shared, a Managed and a Private buffer, compared with what the CPU computes. With host memory mapped uncached (rednavi_userptr_uc=1) SUB, XOR,
// OR, AND, MIN and MAX on a Shared buffer do nothing: PCIe has no such AtomicOps.
// Build: clang -fobjc-arc -framework Foundation -framework Metal tools/atomic_ops_test.m -o atomic_ops_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

enum { THREADS = 1 << 16, WORDS = 16 };
enum { ADD, SUB, XOR, OR, AND, MINIMUM, MAXIMUM, CAS, EXCHANGE, OPS };
#define EACH "&a[g & 15]"
static const struct { const char *name, *body; uint32_t first; } ops[OPS] = {
    {"add", "atomic_fetch_add_explicit(" EACH ", v, memory_order_relaxed);", 5},
    {"sub", "atomic_fetch_sub_explicit(" EACH ", v, memory_order_relaxed);", 5},
    {"xor", "atomic_fetch_xor_explicit(" EACH ", v, memory_order_relaxed);", 5},
    {"or", "atomic_fetch_or_explicit(" EACH ", 1u << (g >> 4 & 31), memory_order_relaxed);", 5},
    {"and", "atomic_fetch_and_explicit(" EACH ", ~(1u << (g >> 4 & 15)), memory_order_relaxed);", 0xffffffff},
    {"min", "atomic_fetch_min_explicit(" EACH ", v, memory_order_relaxed);", 0x7fffffff},
    {"max", "atomic_fetch_max_explicit(" EACH ", v, memory_order_relaxed);", 5},
    {"cas", "uint o = atomic_load_explicit(" EACH ", memory_order_relaxed);"
            " while (!atomic_compare_exchange_weak_explicit(" EACH ", &o, o + v, memory_order_relaxed, memory_order_relaxed)) {}", 5},
    // what every exchange took out, added up in the second half: with what is left at the end it makes the sum of all values
    {"exchange", "uint o = atomic_exchange_explicit(" EACH ", v, memory_order_relaxed); atomic_fetch_add_explicit(&a[16 + (g & 15)], o, memory_order_relaxed);", 5},
};
static uint32_t value(uint32_t g) { return (g * 2654435761u) >> 12; }

static void expected(int op, uint32_t want[WORDS]) {
    for (int i = 0; i < WORDS; i++) want[i] = ops[op].first;
    for (uint32_t g = 0; g < THREADS; g++) {
        const uint32_t v = value(g);
        uint32_t *a = &want[g & 15];
        switch (op) {
        case ADD: case CAS: case EXCHANGE: *a += v; break;
        case SUB: *a -= v; break;
        case XOR: *a ^= v; break;
        case OR: *a |= 1u << (g >> 4 & 31); break;
        case AND: *a &= ~(1u << (g >> 4 & 15)); break;
        case MINIMUM: *a = MIN(*a, v); break;
        case MAXIMUM: *a = MAX(*a, v); break;
        }
    }
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        const char *modes[3] = {"shared", "managed", "private"};
        const MTLResourceOptions options[3] = {MTLResourceStorageModeShared, MTLResourceStorageModeManaged, MTLResourceStorageModePrivate};
        int bad = 0;
        for (int op = 0; op < OPS; op++) {
            NSError *err = nil;
            NSString *src = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void k(device atomic_uint *a [[buffer(0)]], uint g [[thread_position_in_grid]]) "
                                                       "{ uint v = (g * 2654435761u) >> 12; %s }", ops[op].body];
            id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
            id<MTLComputePipelineState> pso = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:&err] : nil;
            if (!pso) { printf("%s: %s\n", ops[op].name, err.description.UTF8String); bad++; continue; }
            uint32_t want[WORDS], first[2 * WORDS] = {0};
            expected(op, want);
            for (int i = 0; i < WORDS; i++) first[i] = ops[op].first;
            for (int m = 0; m < 3; m++) {
                id<MTLBuffer> from = [dev newBufferWithBytes:first length:sizeof first options:MTLResourceStorageModeShared];
                id<MTLBuffer> buf = m ? [dev newBufferWithLength:sizeof first options:options[m]] : from;
                id<MTLBuffer> back = [dev newBufferWithLength:sizeof first options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                if (m) {
                    id<MTLBlitCommandEncoder> in = [cb blitCommandEncoder];
                    [in copyFromBuffer:from sourceOffset:0 toBuffer:buf destinationOffset:0 size:sizeof first];
                    [in endEncoding];
                }
                id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
                [c setComputePipelineState:pso];
                [c setBuffer:buf offset:0 atIndex:0];
                [c dispatchThreads:MTLSizeMake(THREADS, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [c endEncoding];
                id<MTLBlitCommandEncoder> out = [cb blitCommandEncoder];
                [out copyFromBuffer:buf sourceOffset:0 toBuffer:back destinationOffset:0 size:sizeof first];
                [out endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                const uint32_t *got = back.contents;
                int wrong = 0;
                for (int i = 0; i < WORDS; i++) wrong += (op == EXCHANGE ? got[i] + got[WORDS + i] : got[i]) != want[i];
                if (wrong || cb.error) bad++;
                printf("%-8s %-8s %-5s %d of %d wrong, %.2f ms\n", ops[op].name, modes[m], wrong || cb.error ? "WRONG" : "ok", wrong, WORDS, (cb.GPUEndTime - cb.GPUStartTime) * 1e3);
            }
        }
        printf("%d failed\n", bad);
        return bad != 0;
    }
}
