// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Surfaces named as CoreDisplay's scanout surfaces are, in a process that is not the window server (so no display surface is leased and nothing reaches the screen): the frame the card
// keeps has to reach the surface's pages with each command buffer, keep what earlier frames drew through textures made anew, and be what a texture over the surface reads.
// Run this with the new plug-in only: the installed one writes such surfaces to the display.
// usage: rt_scanout_test
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

enum { W = 640, H = 360 };
static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static int failures;

static IOSurfaceRef surface(uint8_t value) CF_RETURNS_RETAINED {
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    IOSurfaceSetValue(s, CFSTR("IOSurfaceName"), CFSTR("CoreDisplay Scanout"));
    IOSurfaceLock(s, 0, NULL);
    memset(IOSurfaceGetBaseAddress(s), value, IOSurfaceGetAllocSize(s));
    IOSurfaceUnlock(s, 0, NULL);
    return s;
}
static id<MTLTexture> texture(IOSurfaceRef s, MTLPixelFormat f) {
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:W height:H mipmapped:NO];
    x.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    return [d newTextureWithDescriptor:x iosurface:s plane:0];
}
static void expect(IOSurfaceRef s, int x, int y, int want, const char *what) {
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const int got = ((const uint8_t *)IOSurfaceGetBaseAddress(s))[y * IOSurfaceGetBytesPerRow(s) + x * 4];
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    if (got != want) { printf("FAIL: %s: pixel %d,%d is %d, not %d\n", what, x, y, got, want); failures++; }
}
static void finish(id<MTLCommandBuffer> cb, const char *what) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { printf("FAIL: %s: %s\n", what, cb.error.description.UTF8String); failures++; }
}
// A 16x16 patch of one value at (x, 0).
static void patch(id<MTLTexture> t, int x, uint8_t value, const char *what) {
    id<MTLBuffer> b = [d newBufferWithLength:16 * 16 * 4 options:MTLResourceStorageModeShared];
    memset(b.contents, value, b.length);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:0 sourceSize:MTLSizeMake(16, 16, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(x, 0, 0)];
    [e endEncoding];
    finish(cb, what);
}
static void clear(id<MTLTexture> t, double value, const char *what) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    p.colorAttachments[0].clearColor = MTLClearColorMake(value, value, value, 1);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    [[cb renderCommandEncoderWithDescriptor:p] endEncoding];
    finish(cb, what);
}

int main(void) {
    @autoreleasepool {
        d = MTLCreateSystemDefaultDevice();
        q = [d newCommandQueue];
        printf("device: %s\n", d.name.UTF8String);
        IOSurfaceRef a = surface(10), b = surface(77);
        @autoreleasepool { patch(texture(a, MTLPixelFormatBGRA8Unorm), 0, 200, "first frame"); }
        expect(a, 3, 3, 200, "first frame");
        expect(a, 100, 100, 10, "what the surface held before");
        @autoreleasepool { patch(texture(a, MTLPixelFormatBGRA8Unorm_sRGB), 32, 150, "sRGB texture, second frame"); }
        expect(a, 35, 3, 150, "sRGB texture, second frame");
        expect(a, 3, 3, 200, "the first frame after the second");
        @autoreleasepool {
            id<MTLTexture> t = texture(a, MTLPixelFormatBGRA8Unorm);
            id<MTLBuffer> out = [d newBufferWithLength:W * 4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 3, 0) sourceSize:MTLSizeMake(W, 1, 1) toBuffer:out destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * 4];
            [e endEncoding];
            finish(cb, "reading");
            const uint8_t *p = out.contents;
            if (p[3 * 4] != 200 || p[35 * 4] != 150 || p[100 * 4] != 10) { printf("FAIL: reading: %d %d %d\n", p[3 * 4], p[35 * 4], p[100 * 4]); failures++; }
            patch([t newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB], 64, 90, "a view's frame");
            expect(a, 67, 3, 90, "a view's frame");
        }
        // Another surface of the ring: a plug-in that carries the newest frame over shows it around the patch, else the surface's own pixels stay.
        @autoreleasepool { patch(texture(b, MTLPixelFormatBGRA8Unorm), 96, 40, "second surface"); }
        expect(b, 99, 3, 40, "second surface");
        IOSurfaceLock(b, kIOSurfaceLockReadOnly, NULL);
        const BOOL carried = ((const uint8_t *)IOSurfaceGetBaseAddress(b))[3 * IOSurfaceGetBytesPerRow(b) + 3 * 4] == 200;
        IOSurfaceUnlock(b, kIOSurfaceLockReadOnly, NULL);
        printf("second surface %s the newest frame\n", carried ? "starts from" : "does not start from");
        expect(b, 3, 3, carried ? 200 : 77, "around the second surface's patch");
        expect(b, 100, 100, carried ? 10 : 77, "below the second surface's patch");
        @autoreleasepool { clear(texture(a, MTLPixelFormatBGRA8Unorm), 1.0, "render pass"); }
        expect(a, 3, 3, 255, "render pass");
        expect(a, W - 1, H - 1, 255, "render pass");
        CFRelease(a);
        CFRelease(b);
        printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
    }
    return failures != 0;
}
