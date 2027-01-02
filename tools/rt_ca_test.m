// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// QuartzCore's own Metal renderer on the device, without the window server: a CARenderer draws a layer tree into a texture, three frames with a change between them, and the pixels are
// written to a file. The picture is a grid of 160x120 cells, one feature each, so that tools/rt_ca_compare.py can name the feature that differs from a reference made on another GPU.
// usage: rt_ca_test out.raw [frames]        (640x360 BGRA8; the frames after the third draw the same picture again, for a profile of the drawing and not of the start)
#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

enum { W = 640, H = 360, CW = 160, CH = 120 };

static CGColorRef rgb(double r, double g, double b, double a) { return [NSColor colorWithSRGBRed:r green:g blue:b alpha:a].CGColor; }
static CALayer *box(CALayer *parent, CGRect f, CGColorRef color) {
    CALayer *l = [CALayer layer];
    l.frame = f;
    l.backgroundColor = color;
    [parent addSublayer:l];
    return l;
}
static CALayer *cell(CALayer *root, int column, int row) {
    CALayer *c = box(root, CGRectMake(column * CW, row * CH, CW, CH), rgb(0.85, 0.85, 0.82, 1));
    c.masksToBounds = YES;
    return c;
}
static CGImageRef image(size_t w, size_t h) CF_RETURNS_RETAINED {
    CGColorSpaceRef s = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, w, h, 8, 0, s, (uint32_t)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    for (size_t y = 0; y < h; y += 8)
        for (size_t x = 0; x < w; x += 8) {
            CGContextSetRGBFillColor(c, (double)x / w, (double)y / h, ((x + y) / 8 & 1) ? 0.9 : 0.2, 1);
            CGContextFillRect(c, CGRectMake(x, y, 8, 8));
        }
    CGImageRef i = CGBitmapContextCreateImage(c);
    CGContextRelease(c);
    CGColorSpaceRelease(s);
    return i;
}
static IOSurfaceRef surface(size_t w, size_t h, uint8_t blue) CF_RETURNS_RETAINED {
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    IOSurfaceLock(s, 0, NULL);
    for (size_t y = 0; y < h; y++) {
        uint8_t *p = (uint8_t *)IOSurfaceGetBaseAddress(s) + y * IOSurfaceGetBytesPerRow(s);
        for (size_t x = 0; x < w; x++, p += 4) { p[0] = blue; p[1] = (uint8_t)(y * 255 / h); p[2] = (uint8_t)(x * 255 / w); p[3] = 255; }
    }
    IOSurfaceUnlock(s, 0, NULL);
    return s;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2 || argc > 3) return 2;
        const int frames = argc > 2 ? MAX(3, atoi(argv[2])) : 3;
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [d newCommandQueue];
        printf("device: %s\n", d.name.UTF8String);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [d newTextureWithDescriptor:td];

        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = rgb(0.1, 0.1, 0.1, 1);

        // 0 solid colours with alpha
        CALayer *c = cell(root, 0, 0);
        box(c, CGRectMake(10, 10, 90, 70), rgb(1, 0, 0, 1));
        box(c, CGRectMake(50, 40, 90, 70), rgb(0, 0.4, 1, 0.5));
        // 1 image, scaled
        c = cell(root, 1, 0);
        CGImageRef picture = image(128, 96);
        box(c, CGRectMake(8, 8, 144, 104), NULL).contents = (__bridge id)picture;
        // 2 text
        c = cell(root, 2, 0);
        CATextLayer *text = [CATextLayer layer];
        text.frame = CGRectMake(5, 20, 150, 80);
        text.string = @"RedNavi 7800\nabcdefgh éàü";
        text.font = (__bridge CFTypeRef)@"Helvetica";
        text.fontSize = 18;
        text.foregroundColor = rgb(0, 0, 0, 1);
        [c addSublayer:text];
        // 3 rounded corners and border
        c = cell(root, 3, 0);
        CALayer *l = box(c, CGRectMake(20, 20, 120, 80), rgb(0.2, 0.6, 0.2, 1));
        l.cornerRadius = 24;
        l.borderWidth = 4;
        l.borderColor = rgb(0, 0, 0.5, 1);
        // 4 shadow
        c = cell(root, 0, 1);
        l = box(c, CGRectMake(35, 30, 80, 55), rgb(1, 1, 1, 1));
        l.cornerRadius = 8;
        l.shadowOpacity = 0.8;
        l.shadowRadius = 9;
        l.shadowOffset = CGSizeMake(8, 8);
        // 5 mask
        c = cell(root, 1, 1);
        l = box(c, CGRectMake(20, 10, 120, 100), rgb(0.8, 0.2, 0.6, 1));
        CAShapeLayer *circle = [CAShapeLayer layer];
        CGPathRef path = CGPathCreateWithEllipseInRect(CGRectMake(10, 0, 100, 100), NULL);
        circle.path = path;
        CGPathRelease(path);
        circle.fillColor = rgb(0, 0, 0, 1);
        l.mask = circle;
        // 6 group opacity
        c = cell(root, 2, 1);
        l = box(c, CGRectMake(10, 10, 140, 100), NULL);
        l.opacity = 0.5;
        l.allowsGroupOpacity = YES;
        box(l, CGRectMake(10, 10, 80, 60), rgb(1, 0, 0, 1));
        box(l, CGRectMake(50, 30, 80, 60), rgb(0, 0, 1, 1));
        // 7 an IOSurface as contents
        c = cell(root, 3, 1);
        IOSurfaceRef io = surface(120, 90, 40), other = surface(120, 90, 220);
        CALayer *shown = box(c, CGRectMake(20, 15, 120, 90), NULL);
        shown.contents = (__bridge id)io;
        // 8 gradient
        c = cell(root, 0, 2);
        CAGradientLayer *g = [CAGradientLayer layer];
        g.frame = CGRectMake(10, 10, 140, 100);
        g.colors = @[(__bridge id)rgb(1, 0.8, 0, 1), (__bridge id)rgb(0.4, 0, 0.8, 1)];
        g.endPoint = CGPointMake(1, 1);
        [c addSublayer:g];
        // 9 rotation and scale
        c = cell(root, 1, 2);
        l = box(c, CGRectMake(30, 30, 100, 60), NULL);
        l.contents = (__bridge id)picture;
        l.transform = CATransform3DMakeRotation(0.4, 0, 0, 1);
        // 10 the window server's own blur: a backdrop layer with a CAFilter (private classes; the cell stays unblurred where they are missing)
        c = cell(root, 2, 2);
        for (int i = 0; i < 8; i++) box(c, CGRectMake(i * 20, 0, 10, CH), rgb(0, 0, 0, 1));
        Class backdrop = NSClassFromString(@"CABackdropLayer"), filter = NSClassFromString(@"CAFilter");
        if (backdrop && filter) {
            CALayer *b = [backdrop layer];
            b.frame = CGRectMake(20, 20, 120, 80);
            id blur = [filter performSelector:NSSelectorFromString(@"filterWithType:") withObject:@"gaussianBlur"];
            [blur setValue:@6 forKey:@"inputRadius"];
            b.filters = @[blur];
            [c addSublayer:b];
        }
        // 11 a filter on a layer's own content, and a compositing filter
        c = cell(root, 3, 2);
        box(c, CGRectMake(10, 10, 100, 80), rgb(0.9, 0.5, 0.1, 1));
        l = box(c, CGRectMake(50, 30, 100, 80), rgb(0.2, 0.7, 0.9, 1));
        if (filter) l.compositingFilter = [filter performSelector:NSSelectorFromString(@"filterWithType:") withObject:@"multiplyBlendMode"];

        CARenderer *r = [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue: q, kCARendererColorSpace: (__bridge_transfer id)CGColorSpaceCreateWithName(kCGColorSpaceSRGB)}];
        r.layer = root;
        r.bounds = root.frame;
        id<MTLBuffer> out = [d newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
        for (int frame = 0; frame < frames; frame++) {
            @autoreleasepool {
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                if (frame == 1) shown.contents = (__bridge id)other;
                if (frame == 2) shown.contents = (__bridge id)io;
                [CATransaction commit];
                [CATransaction flush];
                [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
                [r addUpdateRect:r.bounds];
                [r render];
                [r endFrame];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                [e copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:out destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
                [e endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) { printf("FAIL: frame %d: %s\n", frame, cb.error.description.UTF8String); return 1; }
            }
        }
        if (![[NSData dataWithBytes:out.contents length:W * H * 4] writeToFile:@(argv[1]) atomically:YES]) return 1;
        printf("rendered\n");
        CGImageRelease(picture);
        CFRelease(io);
        CFRelease(other);
    }
    return 0;
}
