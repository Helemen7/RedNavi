// Time of one command buffer that clears a W x H BGRA8 texture, committed and waited for, with the texture over an IOSurface (what a browser's canvas is) or private.
// Usage: rn_present_bench W H [iosurface|private|shared] [iterations]     (run with RN_METAL_COMPUTE=1 on the desktop)
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <mach/mach_time.h>
int main(int argc, char **argv) {
    @autoreleasepool {
        const NSUInteger W = argc > 1 ? atoi(argv[1]) : 2560, H = argc > 2 ? atoi(argv[2]) : 1440;
        const char *mode = argc > 3 ? argv[3] : "iosurface";
        const int N = argc > 4 ? atoi(argv[4]) : 300;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [dev newCommandQueue];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> tex;
        if (!strcmp(mode, "iosurface")) {
            IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @(0x42475241)});
            tex = [dev newTextureWithDescriptor:d iosurface:s plane:0];
        } else { d.storageMode = !strcmp(mode, "shared") ? MTLStorageModeShared : MTLStorageModePrivate; tex = [dev newTextureWithDescriptor:d]; }
        mach_timebase_info_data_t tb; mach_timebase_info(&tb);
        double sum = 0, worst = 0;
        for (int i = 0; i < N + 20; i++) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = tex; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake((i % 10) / 10.0, 0.2, 0.3, 1);
            uint64_t t0 = mach_absolute_time();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            double ms = (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e6;
            if (i >= 20) { sum += ms; if (ms > worst) worst = ms; }
        }
        printf("%lux%lu %s: %.2f ms per clear+commit+wait (worst %.2f)\n", (unsigned long)W, (unsigned long)H, mode, sum / N, worst);
    }
    return 0;
}
