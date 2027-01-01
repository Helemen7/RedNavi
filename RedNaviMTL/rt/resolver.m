// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#import "rt.h"
#import <objc/runtime.h>
#include <dlfcn.h>

// Selectors that Metal and its clients send to the plug-in's objects and that the plug-in does not implement (private SPI of the Apple classes: -[MTLTexture protectionOptions] from
// QuartzCore's MetalContext, found with ca_renderer_test): an unrecognized selector throws, which ends the process, so they are answered with a zero of the right kind and logged. The
// kind comes from the Metal protocols (public and SPI) when one declares the selector, else it is an integer. Struct results are not handled (a zero in the integer registers).
static uintptr_t rn_stub_int(id self, SEL _cmd) { return 0; }
static float rn_stub_float(id self, SEL _cmd) { return 0; }
static double rn_stub_double(id self, SEL _cmd) { return 0; }
static const char *rn_selector_types(SEL sel) {
    static const char *const protos[] = {"MTLDevice", "MTLDeviceSPI", "MTLTexture", "MTLTextureSPI", "MTLResource", "MTLResourceSPI", "MTLBuffer", "MTLBufferSPI", "MTLCommandQueue", "MTLCommandQueueSPI", "MTLCommandBuffer",
        "MTLCommandBufferSPI", "MTLCommandEncoder", "MTLRenderCommandEncoder", "MTLRenderCommandEncoderSPI", "MTLComputeCommandEncoder", "MTLBlitCommandEncoder", "MTLLibrary", "MTLFunction",
        "MTLRenderPipelineState", "MTLComputePipelineState", "MTLSamplerState", "MTLDepthStencilState", "MTLSharedEvent", "MTLEvent", "MTLDrawable", "MTLHeap", "MTLHeapSPI"};
    for (unsigned i = 0; i < sizeof(protos) / sizeof(protos[0]); i++) {
        Protocol *p = objc_getProtocol(protos[i]);
        if (!p) continue;
        for (int req = 1; req >= 0; req--) {
            struct objc_method_description d = protocol_getMethodDescription(p, sel, req, YES);
            if (d.name && d.types) return d.types;
        }
    }
    return NULL;
}
static BOOL rn_resolve_default(id self, SEL _cmd, SEL sel) {
    // -originalObject belongs to Metal's tool and capture wrappers (as for the device in plugin.m): AppleMetalOpenGLRenderer asks respondsToSelector: and then talks to the answer, so
    // a stub answering nil sent its texture bindings to nil (2026-11-21). Not answering it makes the caller use the object itself.
    if (sel == sel_registerName("originalObject")) return NO;
    const char *types = rn_selector_types(sel);
    const char *r = types ? types : "Q16@0:8";
    while (*r == 'r' || *r == 'n' || *r == 'N' || *r == 'o' || *r == 'O' || *r == 'R' || *r == 'V') r++;
    IMP imp = (r[0] == 'f') ? (IMP)rn_stub_float : (r[0] == 'd') ? (IMP)rn_stub_double : (IMP)rn_stub_int;
    class_addMethod((Class)self, sel, imp, types ? types : "Q16@0:8");
    rn_log("no implementation of -[%s %s]: answering zero%s",class_getName((Class)self), sel_getName(sel), types ? "" : " (no protocol declares it)");
    return YES;
}
static void rn_add_default_resolver(Class c) { class_addMethod(object_getClass(c), @selector(resolveInstanceMethod:), (IMP)rn_resolve_default, "c@::"); }

// Every class of this bundle gets the resolver; the classes under them inherit it.
void rn_resolver_install(void) {
    Dl_info here;
    if (!dladdr((const void *)rn_resolver_install, &here)) return;
    unsigned n = 0;
    const char **names = objc_copyClassNamesForImage(here.dli_fname, &n);
    for (unsigned i = 0; i < n; i++) { Class c = objc_getClass(names[i]); if (c) rn_add_default_resolver(c); }
    free(names);
}
