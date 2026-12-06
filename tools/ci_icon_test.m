// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Icon composition through CoreImage on the RedNavi device, compared with CoreImage's CPU renderer. On macOS 26 the icon services compose
// each icon from layers (a background and glyphs with alpha) with CoreImage stitched kernels (affine, colour conversion, source over); on this
// device the glyph layers were lost. Each case renders the same CIImage graph on both contexts, prints how many pixels differ and by how much,
// and writes <out>/<case>_gpu.png and <out>/<case>_cpu.png.
// usage: ci_icon_test <RedNaviMTLDriver.bundle> <outdir> [case]   (RN_METAL_COMPUTE=1, as for ci_test)
#import <Cocoa/Cocoa.h>
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <IOKit/IOKitLib.h>

static id<MTLDevice> rn_device(const char *bundle) {
    NSBundle *b = [NSBundle bundleWithPath:@(bundle)];
    if (![b load]) return nil;
    Class k = objc_getClass("RedNaviMTLDevice");
    io_service_t svc = 0; io_iterator_t it; io_object_t o;
    if (k && IORegistryCreateIterator(kIOMainPortDefault, kIOServicePlane, kIORegistryIterateRecursively, &it) == KERN_SUCCESS)
        while (!svc && (o = IOIteratorNext(it))) { if (IOObjectConformsTo(o, "IOAccelerator")) svc = o; else IOObjectRelease(o); }
    if (!k || !svc) return nil;
    id d = ((id (*)(id, SEL))objc_msgSend)((id)k, sel_registerName("alloc"));
    return ((id (*)(id, SEL, unsigned))objc_msgSend)(d, sel_registerName("initWithAcceleratorPort:"), svc);
}

// A glyph layer: white text on transparent, the alpha carries the shape (like the face of the Finder icon).
static CIImage *glyph(int w, int h, NSString *text) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast);
    NSGraphicsContext *g = [NSGraphicsContext graphicsContextWithCGContext:c flipped:NO];
    [NSGraphicsContext saveGraphicsState]; NSGraphicsContext.currentContext = g;
    [text drawAtPoint:NSMakePoint(w * 0.12, h * 0.2) withAttributes:@{NSFontAttributeName: [NSFont boldSystemFontOfSize:h * 0.55], NSForegroundColorAttributeName: NSColor.whiteColor}];
    [[NSColor colorWithSRGBRed:0.1 green:0.1 blue:0.1 alpha:0.6] setFill];
    NSRectFill(NSMakeRect(w * 0.1, h * 0.08, w * 0.8, h * 0.06));
    [NSGraphicsContext restoreGraphicsState];
    CGImageRef im = CGBitmapContextCreateImage(c);
    CIImage *r = [CIImage imageWithCGImage:im];
    CGImageRelease(im); CGContextRelease(c); CGColorSpaceRelease(cs);
    return r;
}

static void write_png(const uint8_t *px, int w, int h, NSString *path) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate((void *)px, w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast);
    CGImageRef im = CGBitmapContextCreateImage(c);
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:im];
    [[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:path atomically:YES];
    CGImageRelease(im); CGContextRelease(c); CGColorSpaceRelease(cs);
}

static int run(NSString *name, CIImage *img, int w, int h, CIContext *gpu, CIContext *cpu, NSString *dir) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    uint8_t *a = calloc((size_t)w * h, 4), *b = calloc((size_t)w * h, 4);
    [gpu render:img toBitmap:a rowBytes:w * 4 bounds:CGRectMake(0, 0, w, h) format:kCIFormatRGBA8 colorSpace:cs];
    [cpu render:img toBitmap:b rowBytes:w * 4 bounds:CGRectMake(0, 0, w, h) format:kCIFormatRGBA8 colorSpace:cs];
    size_t bad = 0, maxd = 0, firstx = 0, firsty = 0; double sum = 0;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        size_t m = 0;
        for (int k = 0; k < 4; k++) { size_t d = (size_t)abs((int)a[(y * w + x) * 4 + k] - (int)b[(y * w + x) * 4 + k]); if (d > m) m = d; }
        if (m > 3) { if (!bad) { firstx = x; firsty = y; } bad++; }
        if (m > maxd) maxd = m;
        sum += m;
    }
    const uint8_t *pa = a + ((h / 2) * w + w / 2) * 4, *pb = b + ((h / 2) * w + w / 2) * 4;
    printf("%-22s %s: %zu of %d pixels differ by more than 3 (max %zu, mean %.2f)%s; centre gpu %u %u %u %u cpu %u %u %u %u\n", name.UTF8String, bad ? "DIFF" : "same",
           bad, w * h, maxd, sum / (w * h), bad ? [NSString stringWithFormat:@", first at %zu,%zu", firstx, firsty].UTF8String : "",
           pa[0], pa[1], pa[2], pa[3], pb[0], pb[1], pb[2], pb[3]);
    write_png(a, w, h, [dir stringByAppendingFormat:@"/%@_gpu.png", name]);
    write_png(b, w, h, [dir stringByAppendingFormat:@"/%@_cpu.png", name]);
    free(a); free(b); CGColorSpaceRelease(cs);
    return bad != 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (argc < 3) { puts("usage: ci_icon_test <RedNaviMTLDriver.bundle> <outdir> [case]"); return 2; }
        id<MTLDevice> dev = rn_device(argv[1]);
        if (!dev) { puts("no RedNavi device"); return 3; }
        NSString *dir = @(argv[2]);
        [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
        const char *only = argc > 3 ? argv[3] : NULL;
        printf("device %s\n", dev.name.UTF8String);
        NSDictionary *opt = @{kCIContextWorkingColorSpace: (__bridge_transfer id)CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearSRGB), kCIContextCacheIntermediates: @NO};
        CIContext *gpu = [CIContext contextWithMTLDevice:dev options:opt];
        NSMutableDictionary *co = [opt mutableCopy]; co[kCIContextUseSoftwareRenderer] = @YES;
        CIContext *cpu = [CIContext contextWithOptions:co];
        const int S = 256, D = 128;
        CIImage *bg = [[CIImage imageWithColor:[CIColor colorWithRed:0.1 green:0.45 blue:0.95 alpha:1]] imageByCroppingToRect:CGRectMake(0, 0, S, S)];
        CIImage *fg = glyph(S, S, @"F:)");
        CGAffineTransform half = CGAffineTransformMakeScale((CGFloat)D / S, (CGFloat)D / S);
        struct { const char *name; CIImage *img; } cases[] = {
            {"glyph_only", fg},
            {"glyph_scaled", [fg imageByApplyingTransform:half]},
            {"over_flat", [fg imageByCompositingOverImage:bg]},
            {"over_scaled", [[fg imageByCompositingOverImage:bg] imageByApplyingTransform:half]},
            {"scaled_over_scaled", [[fg imageByApplyingTransform:half] imageByCompositingOverImage:[bg imageByApplyingTransform:half]]},
            {"over_clamped", [[[fg imageByClampingToExtent] imageByCroppingToRect:CGRectMake(0, 0, S, S)] imageByCompositingOverImage:bg]},
            // the kernels the icon services ran (2026-12-06 log): source in (a layer masked by another), a blur pyramid (D2F6, F7, U2P3F3) and source over
            {"src_in", [CIFilter filterWithName:@"CISourceInCompositing" withInputParameters:@{kCIInputImageKey: bg, kCIInputBackgroundImageKey: fg}].outputImage},
            {"src_in_scaled", [[CIFilter filterWithName:@"CISourceInCompositing" withInputParameters:@{kCIInputImageKey: bg, kCIInputBackgroundImageKey: fg}].outputImage imageByApplyingTransform:half]},
            {"blur4", [[fg imageByApplyingGaussianBlurWithSigma:4] imageByCroppingToRect:CGRectMake(0, 0, S, S)]},
            {"blur12", [[fg imageByApplyingGaussianBlurWithSigma:12] imageByCroppingToRect:CGRectMake(0, 0, S, S)]},
            {"shadow_under", [fg imageByCompositingOverImage:[[[[fg imageByApplyingGaussianBlurWithSigma:6] imageByCroppingToRect:CGRectMake(0, 0, S, S)]
                                 imageByApplyingFilter:@"CIColorMatrix" withInputParameters:@{@"inputRVector": [CIVector vectorWithX:0 Y:0 Z:0 W:0], @"inputGVector": [CIVector vectorWithX:0 Y:0 Z:0 W:0],
                                 @"inputBVector": [CIVector vectorWithX:0 Y:0 Z:0 W:0], @"inputAVector": [CIVector vectorWithX:0 Y:0 Z:0 W:0.5]}] imageByCompositingOverImage:bg]]},
            {"masked_glyph_over", [[[CIFilter filterWithName:@"CISourceInCompositing" withInputParameters:@{kCIInputImageKey: [[CIImage imageWithColor:[CIColor colorWithRed:1 green:1 blue:1 alpha:1]] imageByCroppingToRect:CGRectMake(0, 0, S, S)], kCIInputBackgroundImageKey: fg}].outputImage
                                    imageByCompositingOverImage:bg] imageByApplyingTransform:half]},
        };
        int fails = 0;
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            if (only && strcmp(only, cases[i].name)) continue;
            const int w = (int)CGRectGetWidth(cases[i].img.extent) ?: S, h = (int)CGRectGetHeight(cases[i].img.extent) ?: S;
            fails += run(@(cases[i].name), cases[i].img, w > S ? S : w, h > S ? S : h, gpu, cpu, dir);
        }
        // A real application icon, as an image the icon services already made, scaled and put over transparent like a Dock tile.
        if (!only || !strcmp(only, "finder_icon")) {
            NSImage *ic = [NSWorkspace.sharedWorkspace iconForFile:@"/System/Library/CoreServices/Finder.app"];
            CGImageRef cg = [ic CGImageForProposedRect:&(NSRect){0, 0, S, S} context:nil hints:nil];
            if (cg) {
                CIImage *im = [CIImage imageWithCGImage:cg];
                im = [im imageByApplyingTransform:CGAffineTransformMakeScale((CGFloat)D / CGImageGetWidth(cg), (CGFloat)D / CGImageGetHeight(cg))];
                fails += run(@"finder_icon", im, D, D, gpu, cpu, dir);
            } else puts("finder_icon: no image");
        }
        printf("%d case(s) differ\n", fails);
        return fails ? 1 : 0;
    }
}
