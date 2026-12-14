// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Shared textures: newSharedTextureWithDescriptor:, the handle, and a second texture opened from the handle that sees the pixels the first one holds.
// Build: clang -fobjc-arc -framework Metal -framework Foundation -framework IOSurface tools/shared_texture_test.m -o shared_texture_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s\n", #c); fails++; } else printf("ok   %s\n", #c); } while (0)

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("device %s\n", dev.name.UTF8String);
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:16 mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> a = [dev newSharedTextureWithDescriptor:d];
        CHECK(a != nil);
        if (!a) return 1;
        MTLSharedTextureHandle *h = [a newSharedTextureHandle];
        CHECK(h != nil);
        CHECK(h.device == dev);
        id<MTLTexture> b = [dev newSharedTextureWithHandle:h];
        CHECK(b != nil && b.width == 32 && b.height == 16 && b.pixelFormat == MTLPixelFormatBGRA8Unorm);
        uint32_t px[32 * 16];
        for (int i = 0; i < 32 * 16; i++) px[i] = 0xff000000u | (uint32_t)i;
        [a replaceRegion:MTLRegionMake2D(0, 0, 32, 16) mipmapLevel:0 withBytes:px bytesPerRow:32 * 4];
        uint32_t out[32 * 16] = {0};
        [b getBytes:out bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(0, 0, 32, 16) mipmapLevel:0];
        CHECK(memcmp(px, out, sizeof px) == 0);
        MTLTextureDescriptor *bad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:8 height:8 mipmapped:NO];
        bad.storageMode = MTLStorageModePrivate;
        CHECK([dev newSharedTextureWithDescriptor:bad] == nil);
        id<MTLTexture> plain = [dev newTextureWithDescriptor:d];
        CHECK([plain newSharedTextureHandle] == nil);
        printf(fails ? "%d FAILED\n" : "all ok\n", fails);
        return fails != 0;
    }
}
