// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
//
// Runs a test program with the plug-in on a Mac without the card: the default Metal device becomes the plug-in's, over the system's Vulkan driver (lavapipe, on the CPU).
// Metal's own part of the device is made over whatever accelerator the Mac has. It shows whether the plug-in is right, never how it does on RADV or how fast it is.
// Build: clang -arch x86_64 -dynamiclib -fobjc-arc -framework Foundation -framework Metal -framework IOKit tools/rt_lavapipe.m -o rt_lavapipe.dylib
// Use: scripts/test_lavapipe.sh
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#include <stdio.h>
#include <stdlib.h>

static id<MTLDevice> ours(void) {
    static id<MTLDevice> d;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *path = getenv("RN_BUNDLE");
        NSError *e = nil;
        (void)[NSClassFromString(@"MTLIOAccelDevice") class];
        if (!path || ![[NSBundle bundleWithPath:@(path)] loadAndReturnError:&e]) { fprintf(stderr, "rt_lavapipe: no plug-in: %s\n", e.description.UTF8String); exit(3); }
        io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
        id raw = ((id (*)(id, SEL))objc_msgSend)(NSClassFromString(@"RedNaviMTLDevice"), sel_registerName("alloc"));
        d = CFBridgingRelease(((void *(*)(void *, SEL, io_service_t))objc_msgSend)((void *)CFBridgingRetain(raw), sel_registerName("initWithAcceleratorPort:"), accel));
        if (!d) { fprintf(stderr, "rt_lavapipe: no device\n"); exit(3); }
        fprintf(stderr, "redirected to %s\n", path);
    });
    return d;
}
static id<MTLDevice> theirs(void) __attribute__((ns_returns_retained)) { return ours(); }
__attribute__((used)) static struct { const void *new, *old; } swap[] __attribute__((section("__DATA,__interpose"))) = {{(void *)theirs, (void *)MTLCreateSystemDefaultDevice}};
