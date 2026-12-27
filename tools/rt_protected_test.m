// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec

// Textures over protected IOSurfaces (IOSurfaceProtectionOptions), as CoreDisplay's scanout surfaces are while a film with copy protection is on the screen. Such a surface locks
// without an error and has no address, so its rows cannot be copied and its pages cannot be wrapped. A texture over it has to be made all the same, keep what the card draws, and
// survive the CPU's access. No film is needed, and nothing reaches the screen: this process is not the window server, so no display surface is leased.
//   clang -fobjc-arc -framework Foundation -framework Metal -framework IOSurface rt_protected_test.m -o rt_protected_test
// usage: rt_protected_test
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

enum { W = 640, H = 360 };
static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("  FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static IOSurfaceRef surface(uint32_t format, BOOL protected_, BOOL scanout) CF_RETURNS_RETAINED {
    NSMutableDictionary *p = [@{(id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfacePixelFormat: @(format)} mutableCopy];
    if (format == '420v') {
        const size_t second = (W * H + 4095) & ~4095;
        p[(id)kIOSurfaceAllocSize] = @(second + W * H / 2 + 4096);
        p[(id)kIOSurfacePlaneInfo] = @[
            @{(id)kIOSurfacePlaneWidth: @(W), (id)kIOSurfacePlaneHeight: @(H), (id)kIOSurfacePlaneBytesPerRow: @(W), (id)kIOSurfacePlaneBytesPerElement: @1,
              (id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @(W * H)},
            @{(id)kIOSurfacePlaneWidth: @(W / 2), (id)kIOSurfacePlaneHeight: @(H / 2), (id)kIOSurfacePlaneBytesPerRow: @(W), (id)kIOSurfacePlaneBytesPerElement: @2,
              (id)kIOSurfacePlaneOffset: @(second), (id)kIOSurfacePlaneSize: @(W * H / 2)}];
    } else p[(id)kIOSurfaceBytesPerElement] = @4;
    if (protected_) p[@"IOSurfaceProtectionOptions"] = @1;
    if (scanout) p[@"IOSurfaceName"] = @"CoreDisplay Scanout";
    return IOSurfaceCreate((__bridge CFDictionaryRef)p);
}
static BOOL has_address(IOSurfaceRef s) {
    if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return NO;
    const BOOL yes = IOSurfaceGetBaseAddress(s) != NULL;
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    return yes;
}
static id<MTLTexture> over(IOSurfaceRef s, NSUInteger plane, MTLPixelFormat f) {
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:plane ? W / 2 : W height:plane ? H / 2 : H mipmapped:NO];
    x.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    return [d newTextureWithDescriptor:x iosurface:s plane:plane];
}
static void finish(id<MTLCommandBuffer> c) {
    [c commit];
    [c waitUntilCompleted];
    CHECK(c.status == MTLCommandBufferStatusCompleted, "command buffer: %s", c.error.localizedDescription.UTF8String);
}
static void clear(id<MTLCommandBuffer> c, id<MTLTexture> t, double v) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    p.colorAttachments[0].clearColor = MTLClearColorMake(v, v, v, v);
    [[c renderCommandEncoderWithDescriptor:p] endEncoding];
}
static void fill(id<MTLTexture> t, double v) {
    id<MTLCommandBuffer> c = [q commandBuffer];
    clear(c, t, v);
    finish(c);
}
// The first byte of the pixel in the middle, as the card reads it.
static int middle(id<MTLTexture> t) {
    id<MTLBuffer> b = [d newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(t.width / 2, t.height / 2, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:b destinationOffset:0
        destinationBytesPerRow:256 destinationBytesPerImage:256];
    [e endEncoding];
    finish(c);
    return *(const uint8_t *)b.contents;
}

static void one(const char *name, uint32_t format, NSUInteger plane, MTLPixelFormat f, BOOL protected_, BOOL scanout) {
    printf("%s\n", name);
    IOSurfaceRef s = surface(format, protected_, scanout);
    if (!s) { CHECK(NO, "no surface"); return; }
    CHECK(has_address(s) == !protected_, "the surface %s an address: this system does not protect it as expected", protected_ ? "has" : "has not");
    @autoreleasepool {
        id<MTLTexture> t = over(s, plane, f);
        CHECK(t, "no texture");
        if (!t) { CFRelease(s); return; }
        int v = middle(t);
        CHECK(v == 0, "a new surface reads as %d, not black", v);
        fill(t, 1);
        v = middle(t);
        CHECK(v == 255, "drawn white, reads as %d", v);
        id<MTLTexture> again = over(s, plane, f);
        v = again ? middle(again) : -1;
        CHECK(v == 255, "a second texture over the surface reads as %d", v);
        // The picture goes to the pages before an event is signalled: here there are none, and what is drawn must not be lost.
        id<MTLSharedEvent> event = [d newSharedEvent];
        id<MTLCommandBuffer> c = [q commandBuffer];
        clear(c, t, 0);
        clear(c, t, 1);
        [c encodeSignalEvent:event value:1];
        finish(c);
        v = middle(t);
        CHECK(event.signaledValue == 1 && v == 255, "after an event: value %llu, reads as %d", event.signaledValue, v);
        // The CPU's access: refused or not, it must not end the process, and a refused write leaves the picture.
        uint8_t px[4] = {7, 7, 7, 7};
        [t getBytes:px bytesPerRow:4 fromRegion:MTLRegionMake2D(5, 5, 1, 1) mipmapLevel:0];
        CHECK(protected_ || px[0] == 255, "getBytes gives %d", px[0]);
        [t replaceRegion:MTLRegionMake2D(5, 5, 1, 1) mipmapLevel:0 withBytes:px bytesPerRow:4];
        v = middle(t);
        CHECK(v == 255, "after the CPU's access it reads as %d", v);
    }
    // CoreDisplay makes a new texture for each frame.
    for (int i = 0; i < 60; i++) @autoreleasepool {
        id<MTLTexture> t = over(s, plane, f);
        if (!t) { CHECK(NO, "no texture for frame %d", i); break; }
        fill(t, i & 1);
        if (i % 20 == 19) { const int v = middle(t); CHECK(v == 255, "frame %d reads as %d", i, v); }
    }
    CFRelease(s);
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);      // a crash leaves the name of its part
        d = MTLCreateSystemDefaultDevice();
        q = [d newCommandQueue];
        if (!q) { printf("FAIL: no device\n"); return 1; }
        one("BGRA8, not protected", 'BGRA', 0, MTLPixelFormatBGRA8Unorm, NO, NO);
        one("BGRA8, protected", 'BGRA', 0, MTLPixelFormatBGRA8Unorm, YES, NO);
        one("BGRA8, protected, a scanout surface's name", 'BGRA', 0, MTLPixelFormatBGRA8Unorm, YES, YES);
        one("BGR10A2, protected, a scanout surface's name", 'l10r', 0, MTLPixelFormatBGR10A2Unorm, YES, YES);
        one("420v, protected, luma", '420v', 0, MTLPixelFormatR8Unorm, YES, NO);
        one("420v, protected, chroma", '420v', 1, MTLPixelFormatRG8Unorm, YES, NO);
        printf(bad ? "%d FAILED\n" : "all right\n", bad);
    }
    return bad != 0;
}
