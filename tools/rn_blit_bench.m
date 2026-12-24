// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
// Times the blits that start from a Shared buffer and checks every byte they write: to another Shared buffer, and to a texture over an IOSurface (what a browser uploads a tile with).
// The buffers are filled with a new pattern before each copy. Exit code 1 when a byte is wrong.
// clang -arch x86_64 -O2 -fobjc-arc -framework Metal -framework Foundation -framework IOSurface tools/rn_blit_bench.m -o rn_blit_bench; usage: rn_blit_bench [rounds]
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <mach/mach_time.h>

static double now(void) { static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb); return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6; }
static int cmp(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static void fill(uint32_t *p, size_t n, uint32_t seed) { for (size_t i = 0; i < n; i++) p[i] = (uint32_t)i * 2654435761u ^ seed * 40503u; }

int main(int argc, char **argv) { @autoreleasepool {
    const int rounds = argc > 1 && atoi(argv[1]) > 0 ? atoi(argv[1]) : 9;
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> q = [dev newCommandQueue];
    double *t = calloc((size_t)rounds, sizeof(*t));
    unsigned long wrong = 0;
    printf("%s, %d rounds\n", dev.name.UTF8String, rounds);
    static const size_t sizes[] = {256, 4096, 65536, 1u << 20, 4u << 20};
    for (unsigned k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
        const size_t n = sizes[k];
        // read back through a Managed buffer: reading a Shared one that lives on the card would take a quarter of a second for 4 MB
        id<MTLBuffer> a = [dev newBufferWithLength:n options:MTLResourceStorageModeShared], b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared], c = [dev newBufferWithLength:n options:MTLResourceStorageModeManaged];
        uint32_t *want = malloc(n);
        for (int r = 0; r < rounds; r++) @autoreleasepool {
            fill(want, n / 4, (uint32_t)(r + 1)); memcpy(a.contents, want, n);
            const double t0 = now();
            id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:n]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            t[r] = now() - t0;
            cb = [q commandBuffer]; e = [cb blitCommandEncoder];
            [e copyFromBuffer:b sourceOffset:0 toBuffer:c destinationOffset:0 size:n]; [e synchronizeResource:c]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            wrong += memcmp(c.contents, want, n) != 0;
        }
        free(want);
        qsort(t, (size_t)rounds, sizeof(*t), cmp);
        printf("shared to shared  %8zu bytes: median %8.3f ms, max %8.3f\n", n, t[rounds / 2], t[rounds - 1]);
    }
    static const size_t dims[][2] = {{64, 64}, {256, 256}, {1720, 512}};
    for (unsigned k = 0; k < sizeof(dims) / sizeof(dims[0]); k++) {
        const size_t w = dims[k][0], h = dims[k][1], bpr = w * 4 + 64;              // rows with gaps
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> x = [dev newTextureWithDescriptor:d iosurface:s plane:0];
        id<MTLBuffer> a = [dev newBufferWithLength:bpr * h options:MTLResourceStorageModeShared];
        uint32_t *want = malloc(bpr * h);
        for (int r = 0; r < rounds; r++) @autoreleasepool {
            fill(want, bpr * h / 4, (uint32_t)(r + 100)); memcpy(a.contents, want, bpr * h);
            const double t0 = now();
            id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e copyFromBuffer:a sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:bpr * h sourceSize:MTLSizeMake(w, h, 1) toTexture:x destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            t[r] = now() - t0;
            IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
            const uint8_t *p = IOSurfaceGetBaseAddress(s); const size_t sp = IOSurfaceGetBytesPerRow(s);
            for (size_t y = 0; y < h; y++) if (memcmp(p + y * sp, (uint8_t *)want + y * bpr, w * 4)) { wrong++; break; }
            IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
        }
        free(want); CFRelease(s);
        qsort(t, (size_t)rounds, sizeof(*t), cmp);
        printf("shared to surface %4zux%-4zu      : median %8.3f ms, max %8.3f\n", w, h, t[rounds / 2], t[rounds - 1]);
    }
    printf(wrong ? "%lu copies WRONG\n" : "every copy is right\n", wrong);
    return wrong != 0;
} }
