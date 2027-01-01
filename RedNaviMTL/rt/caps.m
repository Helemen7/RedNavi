// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// What the device answers about itself. Metal's base class reads these from tables the vendor's driver fills in, which a device made by this plug-in does not have: it would answer 0 or NO,
// or call through a null pointer. The two tables are compute.m's, where each value's origin is told.
#import "rt.h"
#import <IOKit/IOKitLib.h>

static const struct { const char *name; BOOL value; } caps[] = {
    {"supportsBufferlessClientStorageTexture", YES}, {"isHeadless", NO},   /* WindowServer composes the display with Metal only if some device is not headless (WSSystemCanCompositeWithMetal asks isHeadless of every device); this one drives a display */ {"supportsExtendedXR10Formats", NO}, {"supportsMemorylessRenderTargets", NO}, {"supportsNativeHardwareFP16", YES},
    {"supportsRasterOrderGroups", NO}, {"supportsSIMDGroup", YES}, {"supportsSIMDReduction", YES}, {"supportsSIMDShuffleAndFill", YES}, {"supportsSIMDShufflesAndBroadcast", YES},
    {"supportsSIMDGroupMatrix", NO}, {"isQuadDataSharingSupported", YES}, {"supportsQuadGroup", YES}, {"supportsQuadReduction", YES}, {"supportsQuadShufflesAndBroadcast", YES},
    {"supportsTileShaders", NO},
    {"supportsUnalignedVertexFetch", YES},   /* Vulkan has no stride or offset alignment rule of 4 bytes for vertex buffers (RADV fetches 1-byte strides); with NO the OpenGL renderer repacks the attributes per vertex and splits instanced draws into one draw per instance with instance_id 0 (Kitty's cells, 2026-11-21) */
    {"isFramebufferReadSupported", YES}, {"supportsProgrammableBlending", YES}, {"supportsYCBCRFormats12", NO}, {"supportsYCBCRPackedFormats12", NO}, {"supportsExpectedWakeupBeforeCommitDeadline", NO},
    // what a real device answers and RADV on Navi 32 can do too (tools/mtl_limits.m lists them): QuartzCore chooses data formats and shader variants from these
    {"supports32BitFloatFiltering", YES}, {"supportsFloat16InfNanFiltering", YES}, {"supportsTextureSwizzle", YES}, {"supportsQueryTextureLOD", YES}, {"supportsInt64", YES},
    {"supportsBaseVertexInstanceDrawing", YES}, {"supportsFragmentBufferWrites", YES}, {"supportsRenderTextureWrites", YES}, {"supportsExtendedVertexFormats", YES},
    {"supportsInvariantVertexPosition", YES}, {"supportsNonUniformThreadgroupSize", YES}, {"supportsShaderMinLODClamp", YES}, {"supportsSamplerReductionMode", YES},
    {"supportsSamplerCompareFunction", YES}, {"supportsMirrorClampToEdgeSamplerMode", YES}, {"supportsBlackOrWhiteSamplerBorderColors", YES},
    {"supportsCustomBorderColor", NO}, {"isCustomBorderColorSupported", NO},   /* rn-m2rt/src/sampler.rs supports TransparentBlack/OpaqueBlack/OpaqueWhite (0..2), not MTLSamplerBorderColorCustom (3) */
    {"supportsSRGBwrites", YES}, {"supportsRenderMemoryBarrier", YES}, {"supportsPartialRenderMemoryBarrier", YES}, {"supportsComputeMemoryBarrier", YES},
    {"supportsCombinedMSAAStoreAndResolveAction", YES}, {"supportsMSAADepthResolve", YES}, {"supportsMSAADepthResolveFilter", YES},
    {"supportsMSAAStencilResolve", YES}, {"supportsMSAAStencilResolveFilter", NO}, {"supports32BitMSAA", YES},
    {"supportsFastMathInfNaNPropagation", YES},
    {"supportsFixedLinePointFillDepthGradient", YES}, {"supportsRelaxedTextureViewRequirements", YES}, {"supportsTextureOutOfBoundsReads", YES}, {"supportsLinearTextureFromSharedBuffer", YES},
    {"supportsPullModelInterpolation", YES}, {"supportsSharedTextureHandles", YES}, {"supportsDynamicAttributeStride", YES}, {"supportsCountingOcclusionQuery", YES}};

static const struct { const char *name; double value; } limits[] = {
    {"maxTextureWidth1D", 16384}, {"maxTextureWidth2D", 16384}, {"maxTextureHeight2D", 16384}, {"maxTextureWidth3D", 2048}, {"maxTextureHeight3D", 2048}, {"maxTextureDepth3D", 2048},
    {"maxTextureDimensionCube", 16384}, {"maxTextureLayers", 2048}, {"maxTextureBufferWidth", 134217728}, {"maxColorAttachments", 8}, {"maxVertexBuffers", 31}, {"maxFragmentBuffers", 31},
    {"maxComputeBuffers", 31}, {"maxTileBuffers", 31}, {"maxFragmentTextures", 128}, {"maxComputeTextures", 128}, {"maxTileTextures", 128}, {"maxFragmentSamplers", 16},
    {"maxComputeSamplers", 16}, {"maxTileSamplers", 16}, {"maxVertexAttributes", 31}, {"maxComputeAttributes", 31}, {"maxInterpolants", 32}, {"maxInterpolatedComponents", 124},
    {"maxTotalComputeThreadsPerThreadgroup", 1024}, {"maxComputeThreadgroupMemory", 32768}, {"maxConstantBufferArguments", 31}, {"maxFunctionConstantIndices", 65536},
    {"maxLineWidth", 1}, {"maxPointSize", 511}, {"maxBufferLength", 2147483648.0}, {"maxFramebufferStorageBits", 256}, {"maxVertexInlineDataSize", 4096}, {"maxFragmentInlineDataSize", 4096},
    {"maxComputeInlineDataSize", 4096}, {"maxTileInlineDataSize", 4096}, {"maxCustomSamplePositions", 16}, {"maxTessellationFactor", 64},
    {"linearTextureAlignmentBytes", 256}, {"deviceLinearTextureAlignmentBytes", 256}, {"deviceLinearReadOnlyTextureAlignmentBytes", 256}, {"linearTextureArrayAlignmentBytes", 0},
    {"linearTextureArrayAlignmentSlice", 0}, {"iosurfaceTextureAlignmentBytes", 16}, {"iosurfaceReadOnlyTextureAlignmentBytes", 16},
    // the same ones on a real device (tools/mtl_limits.m): QuartzCore lays its vertex/constant arena out with the constant buffer alignment
    {"minConstantBufferAlignmentBytes", 32}, {"minBufferNoCopyAlignmentBytes", 4096}, {"maxComputeThreadgroupMemoryAlignmentBytes", 16}};

static BOOL rn_metal3(void) {      // Metal 3 implies mesh shaders, function pointers and more: only for who has run with it (compute.m) or was opted in by name
    static BOOL yes;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        for (const char **p = (const char *[]){"WindowServer", "system_profiler", "System Information", "SystemInformation", NULL}; *p; p++) if (!strcmp(me, *p)) yes = YES;
        NSString *names = [NSString stringWithContentsOfFile:@"/Users/Shared/rednavi-metal3" encoding:NSUTF8StringEncoding error:nil];
        if (names && (!names.length || [[names componentsSeparatedByString:@"\n"] containsObject:@(me)])) yes = YES;
    });
    return yes;
}

static void rn_answer(Class k, Class sup, const char *name, const char *enc, id block) {
    SEL s = sel_registerName(name);
    Method m = class_getInstanceMethod(sup, s);
    class_addMethod(k, s, imp_implementationWithBlock(block), m ? method_getTypeEncoding(m) : enc);
}

void rn_caps_install(Class k, Class sup) {
    rn_answer(k, sup, "supportsFamily:", "B24@0:8q16", ^BOOL(id self, NSInteger f) { return f == 2001 || f == 2002 || (f >= 3001 && f <= 3003) || (f == 5001 && rn_metal3()); });
    rn_answer(k, sup, "supportsFeatureSet:", "B24@0:8Q16", ^BOOL(id self, NSUInteger f) { return f >= 10000 && f <= 10005 && f != 10002; });
    for (size_t i = 0; i < sizeof caps / sizeof caps[0]; i++) { const BOOL v = caps[i].value; rn_answer(k, sup, caps[i].name, "c16@0:8", ^BOOL(id self) { return v; }); }
    rn_answer(k, sup, "supportsPrimitiveRestartOverride", "c16@0:8", ^BOOL(id self) { return rn_supports_restart_index(); });
    rn_answer(k, sup, "supportsSampleCount:", "c24@0:8Q16", ^BOOL(id self, NSUInteger n) { return rn_supports_sample_count(n); });
    for (size_t i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        Method m = class_getInstanceMethod(sup, sel_registerName(limits[i].name));
        if (!m) continue;
        char type[8];
        method_getReturnType(m, type, sizeof type);
        const double v = limits[i].value;
        if (type[0] == 'f') rn_answer(k, sup, limits[i].name, "", ^float(id self) { return (float)v; });
        else if (type[0] == 'd') rn_answer(k, sup, limits[i].name, "", ^double(id self) { return v; });
        else rn_answer(k, sup, limits[i].name, "", ^uint64_t(id self) { return (uint64_t)v; });       // every integer width: the caller reads the low part
    }
    rn_answer(k, sup, "maxThreadgroupMemoryLength", "Q16@0:8", ^NSUInteger(id self) { return 32768; });
    rn_answer(k, sup, "maxThreadsPerThreadgroup", "{?=QQQ}16@0:8", ^MTLSize(id self) { return MTLSizeMake(1024, 1024, 1024); });
    rn_answer(k, sup, "hasUnifiedMemory", "B16@0:8", ^BOOL(id self) { return NO; });
    rn_answer(k, sup, "globalTraceObjectID", "Q16@0:8", ^uint64_t(id self) { return (uint64_t)(uintptr_t)self; });
    rn_answer(k, sup, "gpuCoreCount", "Q16@0:8", ^NSUInteger(id self) {
        static NSUInteger cached = 32;
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            const char *name = rn_rt() ? rn_rt_device_name(rn_rt()) : NULL;
            if (name) {
                if (strstr(name, "7600")) { cached = 32; return; }
                if (strstr(name, "7700")) { cached = 54; return; }
                if (strstr(name, "7800")) { cached = 60; return; }
                if (strstr(name, "7900 XTX")) { cached = 96; return; }
                if (strstr(name, "7900 XT")) { cached = 84; return; }
                if (strstr(name, "7900")) { cached = 80; return; }
            }
            io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
            if (svc) {
                io_service_t parent = 0;
                if (IORegistryEntryGetParentEntry(svc, kIOServicePlane, &parent) == KERN_SUCCESS && parent) {
                    CFDataRef did = IORegistryEntryCreateCFProperty(parent, CFSTR("device-id"), kCFAllocatorDefault, 0);
                    CFDataRef rev = IORegistryEntryCreateCFProperty(parent, CFSTR("revision-id"), kCFAllocatorDefault, 0);
                    uint32_t devId = 0, rv = 0;
                    if (did && CFGetTypeID(did) == CFDataGetTypeID() && CFDataGetLength(did) >= 2)
                        memcpy(&devId, CFDataGetBytePtr(did), 2);
                    if (rev && CFGetTypeID(rev) == CFDataGetTypeID() && CFDataGetLength(rev) >= 1)
                        rv = CFDataGetBytePtr(rev)[0];
                    if (did) CFRelease(did);
                    if (rev) CFRelease(rev);
                    IOObjectRelease(parent);
                    IOObjectRelease(svc);
                    if (devId == 0x7480) cached = 32;
                    else if (devId == 0x747e) cached = (rv == 0xff ? 54 : 60);
                    else if (devId == 0x744c) cached = 96;
                } else {
                    IOObjectRelease(svc);
                }
            }
        });
        return cached;
    });
    // CL_FP_DENORM | CL_FP_INF_NAN | CL_FP_ROUND_TO_NEAREST | CL_FP_ROUND_TO_ZERO | CL_FP_ROUND_TO_INF | CL_FP_FMA
    rn_answer(k, sup, "singleFPConfig", "Q16@0:8", ^uint64_t(id self) { return 0x3Full; });
    if (strcmp(getprogname(), "WindowServer")) {      // WindowServer keeps the names the registry gives
        rn_answer(k, sup, "name", "@16@0:8", ^id(id self) { return @(rn_rt_device_name(rn_rt())); });
        rn_answer(k, sup, "vendorName", "@16@0:8", ^id(id self) { return @"AMD"; });
    }
    // The binary archive loader (Notes, through RenderBox) asserts that this is not nil; one left at zero passes (compute.m).
    Class arch = NSClassFromString(@"MTLTargetDeviceArchitecture");
    if (arch) { id a = [arch new]; rn_answer(k, sup, "targetDeviceArchitecture", "@16@0:8", ^id(id self) { return a; }); }
}
