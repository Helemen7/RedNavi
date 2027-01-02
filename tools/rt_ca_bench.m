// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 Felipe Eliseu

// What a frame of Core Animation costs the processor in the plug-in and QuartzCore together: a CARenderer draws a tree of moving layers (plain, text, gradients, shadows, rounded corners)
// into a private texture, one frame at a time. To compare two builds of the plug-in, run them in turn with tools/rt_redirect.m.
//   clang -fobjc-arc -framework AppKit -framework Metal -framework QuartzCore tools/rt_ca_bench.m -o rt_ca_bench
//   rt_ca_bench [frames] [layers]
// Median and 90th percentile of the CPU time of the whole process, and of the wall time from the change of the layers to the completion on the card.
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <sys/resource.h>

static double cpu_us(void) { struct rusage r; getrusage(RUSAGE_SELF, &r); return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1e6 + r.ru_utime.tv_usec + r.ru_stime.tv_usec; }
static int by_value(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
int main(int argc, char **argv) {
    @autoreleasepool {
        const int frames = argc > 1 ? atoi(argv[1]) : 400, count = argc > 2 ? atoi(argv[2]) : 60, W = 1280, H = 720;
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [d newCommandQueue];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [d newTextureWithDescriptor:td];
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H); root.backgroundColor = [NSColor colorWithSRGBRed:.2 green:.2 blue:.25 alpha:1].CGColor;
        NSMutableArray<CALayer *> *moving = [NSMutableArray new];
        for (int i = 0; i < count; i++) {
            CALayer *l;
            if (i % 4 == 1) { CATextLayer *t = [CATextLayer layer]; t.string = [NSString stringWithFormat:@"layer %d", i]; t.fontSize = 18; l = t; }
            else if (i % 4 == 2) { CAGradientLayer *g = [CAGradientLayer layer]; g.colors = @[(id)NSColor.systemRedColor.CGColor, (id)NSColor.systemBlueColor.CGColor]; l = g; }
            else l = [CALayer layer];
            l.bounds = CGRectMake(0, 0, 90 + i, 60 + i % 30);
            l.backgroundColor = [NSColor colorWithSRGBRed:(i * 37 % 100) / 100. green:(i * 53 % 100) / 100. blue:(i * 71 % 100) / 100. alpha:i % 3 ? 1 : .6].CGColor;
            l.cornerRadius = i % 5 ? 0 : 12; l.masksToBounds = i % 10 == 5;
            if (i % 8 == 0) { l.shadowOpacity = .5; l.shadowRadius = 8; }
            [root addSublayer:l]; [moving addObject:l];
        }
        CARenderer *r = [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue: q}];
        r.layer = root; r.bounds = root.frame;
        double *cpu = calloc(frames, 8), *wall = calloc(frames, 8);
        for (int f = -20; f < frames; f++) @autoreleasepool {
            const double c0 = cpu_us(), w0 = CACurrentMediaTime();
            [CATransaction begin]; [CATransaction setDisableActions:YES];
            int i = 0;
            for (CALayer *l in moving) {
                const double a = f * .02 + i * .7;
                l.position = CGPointMake(W / 2 + cos(a) * (80 + i * 8), H / 2 + sin(a * 1.3) * (40 + i * 4));
                if (i % 7 == 3) l.transform = CATransform3DMakeRotation(a, 0, 0, 1);
                if (i % 9 == 4) l.opacity = .5 + .5 * sin(a);
                i++;
            }
            [CATransaction commit]; [CATransaction flush];
            [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL]; [r addUpdateRect:r.bounds]; [r render]; [r endFrame];
            id<MTLCommandBuffer> cb = [q commandBuffer]; [cb commit]; [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) { printf("FAIL: frame %d\n", f); return 1; }
            if (f >= 0) { cpu[f] = cpu_us() - c0; wall[f] = (CACurrentMediaTime() - w0) * 1e6; }
        }
        qsort(cpu, frames, 8, by_value); qsort(wall, frames, 8, by_value);
        printf("CPU %.0f us a frame (p90 %.0f) | wall %.0f us (p90 %.0f), %d frames, %d layers, %s\n", cpu[frames / 2], cpu[frames * 9 / 10], wall[frames / 2], wall[frames * 9 / 10], frames, count, d.name.UTF8String);
    }
    return 0;
}
