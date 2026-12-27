// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
//
// Makes one process load the Metal plug-in from RN_BUNDLE instead of /Library/GPUBundles, so that a build can be tested without installing it (scripts/test_metal2vulkan.sh).
// Build: clang -arch x86_64 -dynamiclib -fobjc-arc -framework Foundation tools/rt_redirect.m -o rt_redirect.dylib
// Use: RN_BUNDLE=/path/RedNaviMTLDriver.bundle DYLD_INSERT_LIBRARIES=/path/rt_redirect.dylib PROGRAM   (not for programs of the system: they ignore DYLD_INSERT_LIBRARIES)
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>

static NSString *other(NSString *path) {
    const char *to = getenv("RN_BUNDLE");
    if (!to || ![path containsString:@"/GPUBundles/RedNaviMTLDriver"]) return path;
    fprintf(stderr, "redirected %s to %s\n", path.UTF8String, to);
    return @(to);
}

__attribute__((constructor)) static void redirect(void) {
    Method path = class_getInstanceMethod(NSBundle.class, @selector(initWithPath:)), url = class_getInstanceMethod(NSBundle.class, @selector(initWithURL:));
    id (*path0)(id __attribute__((ns_consumed)), SEL, NSString *) __attribute__((ns_returns_retained)) = (void *)method_getImplementation(path);
    id (*url0)(id __attribute__((ns_consumed)), SEL, NSURL *) __attribute__((ns_returns_retained)) = (void *)method_getImplementation(url);
    method_setImplementation(path, imp_implementationWithBlock(^id __attribute__((ns_returns_retained)) (id __attribute__((ns_consumed)) self, NSString *p) {
        return path0(self, @selector(initWithPath:), other(p));
    }));
    method_setImplementation(url, imp_implementationWithBlock(^id __attribute__((ns_returns_retained)) (id __attribute__((ns_consumed)) self, NSURL *u) {
        NSString *p = other(u.path);
        return url0(self, @selector(initWithURL:), [p isEqual:u.path] ? u : [NSURL fileURLWithPath:p]);
    }));
}
