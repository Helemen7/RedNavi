// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
//
// The reflection of visible functions that Core Image needs (RedNaviMTL/rn_visible_reflection.inc).
//   ci_kernel_test                     makes a colour kernel from source, as Preview does when it opens an image, and renders one pixel with it
//   ci_kernel_test <file.metallib>     prints the result type and the arguments of every stitchable function of a library; the output of an Intel or AMD driver by Apple and of
//                                      RedNavi must not differ (Core Image's are in /System/Library/Frameworks/CoreImage.framework/Resources)
//                                      Functions with function constants are left out where the driver lists the constants (Intel does, RedNavi does not yet).
// clang -fobjc-arc -framework Foundation -framework Metal -framework CoreImage -framework CoreGraphics tools/ci_kernel_test.m -o ci_kernel_test
#import <Foundation/Foundation.h>
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

static id obj(id o, NSString *s) { SEL q = NSSelectorFromString(s); return [o respondsToSelector:q] ? ((id (*)(id, SEL))objc_msgSend)(o, q) : nil; }
static unsigned long num(id o, NSString *s) { SEL q = NSSelectorFromString(s); return [o respondsToSelector:q] ? ((unsigned long (*)(id, SEL))objc_msgSend)(o, q) : 9999; }

static void print_type(id t) {
    if (!t) { printf("none"); return; }
    const unsigned long dt = num(t, @"dataType");
    printf("%lu", dt);
    if (dt == MTLDataTypeStruct) {
        printf(" %s {", [obj(t, @"typeName") UTF8String]);
        for (id m in obj(t, @"members")) printf(" %s@%lu:%lu", [obj(m, @"name") UTF8String], num(m, @"offset"), num(m, @"dataType"));
        printf(" }");
    }
    NSArray *more = dt == MTLDataTypePointer ? @[@"elementType", @"alignment", @"dataSize"] : dt == MTLDataTypeTexture ? @[@"textureType", @"textureDataType", @"access"] : @[];
    for (NSString *k in more) printf(" %s=%lu", k.UTF8String, num(t, k));
}

static int dump(id<MTLDevice> dev, NSString *path) {
    NSError *e = nil;
    id<MTLLibrary> l = [dev newLibraryWithURL:[NSURL fileURLWithPath:path] error:&e];
    if (!l) { fprintf(stderr, "%s\n", e.localizedDescription.UTF8String); return 1; }
    for (NSString *n in [l.functionNames sortedArrayUsingSelector:@selector(compare:)]) @autoreleasepool {
        id<MTLFunction> f = [l newFunctionWithName:n];
        if (f.functionType != MTLFunctionTypeVisible || f.functionConstantsDictionary.count) continue;
        printf("%s returns ", n.UTF8String);
        print_type(obj(f, @"returnType"));
        puts("");
        for (id a in obj(f, @"arguments")) {
            printf("    %s type %lu: ", [obj(a, @"name") UTF8String], num(a, @"type"));
            print_type(obj(a, @"dataTypeDescription"));
            puts("");
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "no Metal device\n"); return 2; }
        fprintf(stderr, "device %s\n", dev.name.UTF8String);
        if (argc > 1) return dump(dev, @(argv[1]));

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        CIColorKernel *k = [CIColorKernel kernelWithString:@"kernel vec4 swap(__sample s, float g) { return vec4(s.b, s.g * g, s.r, s.a); }"];
#pragma clang diagnostic pop
        printf("kernel %s\n", k ? k.name.UTF8String : "none");
        if (!k) return 1;
        CIContext *ctx = [CIContext contextWithMTLDevice:dev options:@{kCIContextWorkingColorSpace: [NSNull null], kCIContextOutputColorSpace: [NSNull null]}];
        const uint8_t src[4] = {200, 100, 40, 255};
        CIImage *in = [CIImage imageWithBitmapData:[NSData dataWithBytes:src length:4] bytesPerRow:4 size:CGSizeMake(1, 1) format:kCIFormatRGBA8 colorSpace:nil];
        CIImage *out = [k applyWithExtent:in.extent arguments:@[in, @0.5]];
        uint8_t px[4] = {0};
        [ctx render:out toBitmap:px rowBytes:4 bounds:in.extent format:kCIFormatRGBA8 colorSpace:nil];
        const BOOL ok = abs(px[0] - 40) <= 1 && abs(px[1] - 50) <= 1 && abs(px[2] - 200) <= 1 && px[3] == 255;
        printf("pixel %u %u %u %u, expected 40 50 200 255: %s\n", px[0], px[1], px[2], px[3], ok ? "ok" : "WRONG");
        return ok ? 0 : 1;
    }
}
