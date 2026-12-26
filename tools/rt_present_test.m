// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Presentation in an application, with a CAMetalLayer that is in no window (nothing is shown): drawables come back after presentDrawable: and its timed variants, their surfaces hold what
// was rendered once the command buffer has completed, presented handlers and the compositor's private commitAndWaitUntil... work.
// usage: rt_present_test
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>

@protocol RNPrivate <MTLCommandBuffer>
- (void)commitAndWaitUntilSubmitted;
- (void)commitAndWaitUntilScheduled;
- (void)commitAndWaitUntilCompleted;
@end

static int failures;
static void check(BOOL ok, const char *what, int frame) {
    if (!ok && failures++ < 12) printf("FAIL: %s, frame %d\n", what, frame);
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [d newCommandQueue];
        printf("device: %s\n", d.name.UTF8String);
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = d;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        layer.drawableSize = CGSizeMake(640, 360);
        layer.allowsNextDrawableTimeout = YES;
        __block int shown = 0, handled = 0;
        for (int i = 0; i < 12; i++) {
            @autoreleasepool {
                id<CAMetalDrawable> drawable = [layer nextDrawable];
                check(drawable != nil, "nextDrawable", i);
                if (!drawable) break;
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = drawable.texture;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(i / 255.0, 0.5, 1, 1);
                id<RNPrivate> cb = (id)[q commandBuffer];
                [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
                [drawable addPresentedHandler:^(id<MTLDrawable> x) { shown++; }];
                if (i % 3 == 0) [cb presentDrawable:drawable];
                else if (i % 3 == 1) [cb presentDrawable:drawable atTime:CACurrentMediaTime()];
                else [cb presentDrawable:drawable afterMinimumDuration:1.0 / 144];
                [cb addCompletedHandler:^(id<MTLCommandBuffer> x) { handled++; }];
                if (i % 4 == 0) { [cb commit]; [cb waitUntilCompleted]; }
                else if (i % 4 == 1) [cb commitAndWaitUntilSubmitted];
                else if (i % 4 == 2) { [cb commitAndWaitUntilScheduled]; }
                else [cb commitAndWaitUntilCompleted];
                [cb waitUntilCompleted];
                check(cb.status == MTLCommandBufferStatusCompleted, "status", i);
                IOSurfaceRef s = drawable.texture.iosurface;
                check(s != NULL, "drawable without a surface", i);
                if (s) {
                    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
                    const uint8_t *p = (const uint8_t *)IOSurfaceGetBaseAddress(s) + 180 * IOSurfaceGetBytesPerRow(s) + 320 * 4;
                    check(p[0] == 255 && p[2] == i, "pixel", i);
                    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
                }
            }
        }
        [NSThread sleepForTimeInterval:0.3];
        printf("completed handlers %d of 12, presented handlers %d\n", handled, shown);
        printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
    }
    return failures != 0;
}
