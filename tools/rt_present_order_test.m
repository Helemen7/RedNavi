// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Whether a frame handed to another process is the new one. A producer draws frames into a ring of IOSurfaces, each after some work for the GPU, and tells a consumer process about a frame when
// its command buffer is "scheduled", which is when Chromium gives a surface to Core Animation. The consumer reads the surface with the GPU at once, as WindowServer does. Metal has the
// consumer's reading wait for the producer's writing; where nothing does that, the consumer gets the frame the surface held before, one round of the ring ago: the picture jumps back.
//
//     clang -O1 -fobjc-arc -framework Foundation -framework Metal -framework IOSurface tools/rt_present_order_test.m -o rt_present_order_test
//     ./rt_present_order_test [wait|handler|later|completed] [LOOPS] [once]
//
// wait: waitUntilScheduled; handler: addScheduledHandler; later: waitUntilScheduled on an empty command buffer committed after the frame's; completed: waitUntilCompleted, the control.
// LOOPS sets the work of a frame. The consumer reads each frame a second time once it is complete, as the window server composes it again, but not with `once`. Exit status 0 when no frame was old.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <spawn.h>
#include <unistd.h>

enum { W = 1280, H = 720, RING = 3, FRAMES = 200 };
extern char **environ;
typedef struct { uint32_t frame, surface; } Message;

static id<MTLTexture> texture(id<MTLDevice> d, IOSurfaceRef io) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    return [d newTextureWithDescriptor:t iosurface:io plane:0];
}

// Reads one pixel of each surface it is told of and answers with the frame number found there.
static int consumer(void) {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> q = [d newCommandQueue];
    id<MTLBuffer> out = [d newBufferWithLength:256 options:MTLResourceStorageModeShared];
    NSMutableDictionary<NSNumber *, id<MTLTexture>> *known = [NSMutableDictionary new];
    Message m;
    while (read(0, &m, sizeof m) == sizeof m) @autoreleasepool {
        id<MTLTexture> t = known[@(m.surface)];
        if (!t) {
            IOSurfaceRef io = IOSurfaceLookup(m.surface);
            if (!io) return 3;
            known[@(m.surface)] = t = texture(d, io);
            CFRelease(io);
        }
        id<MTLCommandBuffer> c = [q commandBuffer];
        id<MTLBlitCommandEncoder> b = [c blitCommandEncoder];
        [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(W / 2, H / 2, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:out destinationOffset:0
            destinationBytesPerRow:256 destinationBytesPerImage:256];
        [b endEncoding];
        [c commit];
        [c waitUntilCompleted];
        const uint8_t *p = out.contents;
        const uint32_t found = p[0] | p[1] << 8;
        if (write(1, &found, sizeof found) != sizeof found) return 3;
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 1 && !strcmp(argv[1], "consumer")) return consumer();
        const char *how = argc > 1 ? argv[1] : "wait";
        const uint32_t loops = argc > 2 ? (uint32_t)atoi(argv[2]) : 2000;
        const BOOL again = argc <= 3 || strcmp(argv[3], "once");
        int to[2], from[2];
        if (pipe(to) || pipe(from)) return 2;
        posix_spawn_file_actions_t a;
        posix_spawn_file_actions_init(&a);
        posix_spawn_file_actions_adddup2(&a, to[0], 0); posix_spawn_file_actions_adddup2(&a, from[1], 1);
        posix_spawn_file_actions_addclose(&a, to[1]); posix_spawn_file_actions_addclose(&a, from[0]);
        pid_t child;
        if (posix_spawn(&child, argv[0], &a, NULL, (char *[]){argv[0], "consumer", NULL}, environ)) return 2;
        close(to[0]); close(from[1]);

        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        NSError *e = nil;
        id<MTLLibrary> lib = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void work(device float *o [[buffer(0)]], constant uint &n [[buffer(1)]], uint i [[thread_position_in_grid]]) { float x = i; for (uint k = 0; k < n; k++) x = sin(x) + 1.5; o[i] = x; }"
            options:nil error:&e];
        id<MTLComputePipelineState> work = lib ? [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"work"] error:&e] : nil;
        if (!work) { printf("no pipeline: %s\n", e.description.UTF8String); return 2; }
        id<MTLCommandQueue> q = [d newCommandQueue];
        id<MTLBuffer> scratch = [d newBufferWithLength:(1 << 18) * 4 options:MTLResourceStorageModePrivate];
        IOSurfaceRef io[RING];
        id<MTLTexture> ring[RING];
        for (int i = 0; i < RING; i++) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            io[i] = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4,
                                                                (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'), (id)kIOSurfaceIsGlobal: @YES});
#pragma clang diagnostic pop
            ring[i] = texture(d, io[i]);
        }
        int old = 0, wrong = 0;
        double gpu = 0;
        const CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
        for (uint32_t n = 1; n <= FRAMES; n++) @autoreleasepool {
            id<MTLCommandBuffer> c = [q commandBuffer];
            id<MTLComputeCommandEncoder> k = [c computeCommandEncoder];
            [k setComputePipelineState:work];
            [k setBuffer:scratch offset:0 atIndex:0];
            [k setBytes:&loops length:4 atIndex:1];
            [k dispatchThreads:MTLSizeMake(1 << 18, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [k endEncoding];
            MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
            p.colorAttachments[0].texture = ring[n % RING];
            p.colorAttachments[0].loadAction = MTLLoadActionClear;
            p.colorAttachments[0].storeAction = MTLStoreActionStore;
            p.colorAttachments[0].clearColor = MTLClearColorMake(0, (n >> 8) / 255.0, (n & 255) / 255.0, 1);
            [[c renderCommandEncoderWithDescriptor:p] endEncoding];
            dispatch_semaphore_t told = dispatch_semaphore_create(0);
            if (!strcmp(how, "handler")) [c addScheduledHandler:^(id<MTLCommandBuffer> x) { dispatch_semaphore_signal(told); }];
            [c commit];
            if (!strcmp(how, "handler")) dispatch_semaphore_wait(told, DISPATCH_TIME_FOREVER);
            else if (!strcmp(how, "completed")) [c waitUntilCompleted];
            else if (!strcmp(how, "later")) { id<MTLCommandBuffer> l = [q commandBuffer]; [l commit]; [l waitUntilScheduled]; }
            else [c waitUntilScheduled];
            const Message m = {n, IOSurfaceGetID(io[n % RING])};
            uint32_t found = 0;
            if (write(to[1], &m, sizeof m) != sizeof m || read(from[0], &found, sizeof found) != sizeof found) { printf("the consumer has gone\n"); return 2; }
            if (found + RING == n || (!found && n <= RING)) old++;
            else if (found != n) wrong++;
            [c waitUntilCompleted];
            // the window server composes a picture again while it is on the screen, and then has it complete
            if (again && (write(to[1], &m, sizeof m) != sizeof m || read(from[0], &found, sizeof found) != sizeof found || found != n)) wrong++;
            gpu += c.GPUEndTime - c.GPUStartTime;
        }
        close(to[1]);
        printf("%s, %s: %d frames, %d old (one round of the ring back), %d otherwise wrong; GPU %.2f ms a frame, %.1f s\n", d.name.UTF8String, how, FRAMES, old, wrong, gpu * 1000 / FRAMES,
               CFAbsoluteTimeGetCurrent() - start);
        return old || wrong;
    }
}
