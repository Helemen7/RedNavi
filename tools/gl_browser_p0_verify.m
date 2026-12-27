// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Browser / OpenGL / ANGLE P0 verification harness (RN_M2V_RT=1).
// Covers all checks from browser_opengl_round_spec.md section 4:
//   1. Device SPI capability probes & honest-cap checks
//   2. MTLTexture metadata, views, and 6 SNORM formats
//   3. Guard-page BC7 compressed replaceRegion:/getBytes: OOB check (isolated child)
//   4. MTLFence creation/encoding and sandbox-safe MTLEvent (Seatbelt child)
//   5. OpenGL 4.1 rendering checks (primitive restart, polygon offset, depth clamp,
//      GL_LINE fill mode, provoking vertex, MSAA FBO resolve, negative-Z depth)
//      plus Metal openGLModeEnabled default-viewport negative-Z depth check.

#define GL_SILENCE_DEPRECATION 1

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>

#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static int g_pass = 0;
static int g_fail = 0;
static int g_info = 0;

static void report(const char *tag, bool ok, const char *fmt, ...) {
    va_list ap;
    if (ok) g_pass++; else g_fail++;
    printf("[%s] %-40s ", ok ? "PASS" : "FAIL", tag);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static void report_info(const char *tag, const char *fmt, ...) {
    va_list ap;
    g_info++;
    printf("[INFO] %-40s ", tag);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

// Check if a class (or its superclass chain, excluding NSObject) already has a concrete
// instance method BEFORE invoking it, so we can detect RedNavi's rn_resolve_default stubs.
static bool class_has_concrete_method(Class cls, SEL sel) {
    for (Class c = cls; c && c != [NSObject class]; c = class_getSuperclass(c)) {
        unsigned int n = 0;
        Method *ms = class_copyMethodList(c, &n);
        bool found = false;
        for (unsigned int i = 0; i < n; i++) {
            if (method_getName(ms[i]) == sel) { found = true; break; }
        }
        free(ms);
        if (found) return true;
    }
    return false;
}

static BOOL query_bool_cap(id dev, const char *name, bool *responded) {
    SEL sel = sel_registerName(name);
    if (![dev respondsToSelector:sel]) {
        if (responded) *responded = false;
        return NO;
    }
    if (responded) *responded = true;
    return ((BOOL (*)(id, SEL))objc_msgSend)(dev, sel);
}

// Spawn a child command with a timeout in seconds.
// Returns 0 if exited normally (exit code in *out_code), 1 if killed by signal (*out_sig),
// 2 if timed out (child killed), -1 on spawn error.
static int run_child_timeout(char *const argv[], int timeout_sec, int *out_code, int *out_sig) {
    pid_t pid = 0;
    int rc = posix_spawn(&pid, argv[0], NULL, NULL, argv, environ);
    if (rc != 0) return -1;

    struct timespec ts0, ts1;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    for (;;) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            if (WIFEXITED(st)) {
                if (out_code) *out_code = WEXITSTATUS(st);
                return 0;
            }
            if (WIFSIGNALED(st)) {
                if (out_sig) *out_sig = WTERMSIG(st);
                return 1;
            }
            return -1;
        }
        clock_gettime(CLOCK_MONOTONIC, &ts1);
        double elapsed = (double)(ts1.tv_sec - ts0.tv_sec) + (double)(ts1.tv_nsec - ts0.tv_nsec) * 1e-9;
        if (elapsed >= (double)timeout_sec) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            return 2;
        }
        usleep(10000);
    }
}

// -----------------------------------------------------------------------------
// Child entrypoints (invoked via posix_spawn so crashes/sandboxes are isolated)
// -----------------------------------------------------------------------------

static int child_bc7_guard_page(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "bc7-child: no MTLDevice\n"); return 10; }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC7_RGBAUnorm
                                                                                      width:64
                                                                                     height:64
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        if (!tex) { fprintf(stderr, "bc7-child: newTextureWithDescriptor(BC7) returned nil\n"); return 11; }

        // 64x64 BC7 = 16x16 blocks * 16 bytes/block = 4096 bytes exactly (1 page).
        // Map 2 pages and guard the second page with PROT_NONE so any OOB read/write SIGSEGVs.
        const size_t page = 4096;
        uint8_t *src = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        uint8_t *dst = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (src == MAP_FAILED || dst == MAP_FAILED) {
            fprintf(stderr, "bc7-child: mmap failed\n");
            return 12;
        }
        if (mprotect(src + page, page, PROT_NONE) != 0 || mprotect(dst + page, page, PROT_NONE) != 0) {
            fprintf(stderr, "bc7-child: mprotect failed\n");
            return 13;
        }
        for (size_t i = 0; i < page; i++) src[i] = (uint8_t)((i * 37u + 0xA5u) & 0xFFu);
        memset(dst, 0xCC, page);

        const NSUInteger bpr = 16 * 16; // 256 bytes per block-row
        [tex replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:src bytesPerRow:bpr];
        [tex getBytes:dst bytesPerRow:bpr fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];

        int diff = 0;
        for (size_t i = 0; i < page; i++) {
            if (dst[i] != src[i]) { diff++; break; }
        }
        munmap(src, page * 2);
        munmap(dst, page * 2);
        if (diff) {
            fprintf(stderr, "bc7-child: readback mismatch\n");
            return 14;
        }
        return 0;
    }
}

static int child_event_self_signal_wait(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return 10;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLEvent> ev = [dev newEvent];
        if (!q || !ev) return 11;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        if (!cb) return 12;
        [cb encodeSignalEvent:ev value:1];
        [cb encodeWaitForEvent:ev value:1];
        [cb commit];
        [cb waitUntilCompleted];
        return (cb.status == MTLCommandBufferStatusCompleted) ? 0 : 13;
    }
}

static int child_sandbox_event(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "sandbox-event: no MTLDevice\n"); return 10; }
        id<MTLEvent> ev = [dev newEvent];
        if (!ev) { fprintf(stderr, "sandbox-event: [dev newEvent] returned nil under Seatbelt\n"); return 11; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) { fprintf(stderr, "sandbox-event: no queue\n"); return 12; }
        id<MTLCommandBuffer> cb1 = [q commandBuffer];
        id<MTLCommandBuffer> cb2 = [q commandBuffer];
        [cb1 encodeSignalEvent:ev value:7];
        [cb2 encodeWaitForEvent:ev value:7];
        [cb1 commit];
        [cb2 commit];
        [cb2 waitUntilCompleted];
        if (cb2.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "sandbox-event: cb2 status=%lu\n", (unsigned long)cb2.status);
            return 13;
        }
        return 0;
    }
}

// -----------------------------------------------------------------------------
// Suite 1: Device SPI Caps Probe
// -----------------------------------------------------------------------------

static void suite1_device_caps(id<MTLDevice> dev) {
    printf("\n=== Suite 1: Device SPI Caps Probe ===\n");
    report_info("device", "name='%s' class=%s",
                dev.name ? dev.name.UTF8String : "(nil)",
                class_getName(object_getClass(dev)));

    const char *want_yes[] = {
        "supportsSRGBwrites",
        "supportsPrimitiveRestartOverride",
        "supportsBlackOrWhiteSamplerBorderColors",
        "supportsRenderMemoryBarrier",
        "supportsComputeMemoryBarrier",
    };
    for (size_t i = 0; i < sizeof(want_yes) / sizeof(want_yes[0]); i++) {
        bool resp = false;
        BOOL val = query_bool_cap(dev, want_yes[i], &resp);
        char tag[64];
        snprintf(tag, sizeof(tag), "cap.%s", want_yes[i]);
        report(tag, resp && val, "responds=%d value=%d (expected 1)", (int)resp, (int)val);
    }

    // Honest-cap check for supportsDynamicAttributeStride & supportsCountingOcclusionQuery:
    // Create a minimal render encoder to inspect whether the backing encoder methods actually exist
    // before invoking them (detects rn_resolve_default stubs).
    id<MTLCommandQueue> q = [dev newCommandQueue];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:16 height:16 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionDontCare;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];

    Class encCls = enc ? object_getClass(enc) : Nil;
    bool hasDynStrideMeth = encCls && class_has_concrete_method(encCls, @selector(setVertexBuffer:offset:attributeStride:atIndex:));
    bool hasVisResMeth = encCls && class_has_concrete_method(encCls, @selector(setVisibilityResultMode:offset:));
    bool hasPrimRestartMeth = encCls && class_has_concrete_method(encCls, sel_registerName("setPrimitiveRestartEnabled:index:"));
    bool hasProvokingMeth = encCls && class_has_concrete_method(encCls, sel_registerName("setProvokingVertexMode:"));
    bool hasColorResMeth = encCls && class_has_concrete_method(encCls, sel_registerName("setColorResolveTexture:slice:depthPlane:level:yInvert:atIndex:"));
    bool hasFenceUpdMeth = encCls && class_has_concrete_method(encCls, @selector(updateFence:afterStages:));

    if (enc) [enc endEncoding];

    bool respDyn = false;
    BOOL capDyn = query_bool_cap(dev, "supportsDynamicAttributeStride", &respDyn);
    report("cap.supportsDynamicAttributeStride", !capDyn || hasDynStrideMeth,
           "cap=%d concreteMethod=%d (must not claim YES without method)", (int)capDyn, (int)hasDynStrideMeth);

    bool respOcc = false;
    BOOL capOcc = query_bool_cap(dev, "supportsCountingOcclusionQuery", &respOcc);
    report_info("cap.supportsCountingOcclusionQuery", "cap=%d concreteMethod=%d (note: check visibilityResultBuffer)",
                (int)capOcc, (int)hasVisResMeth);

    report("spi.setPrimitiveRestartEnabled:index:", hasPrimRestartMeth, "concrete=%d", (int)hasPrimRestartMeth);
    report("spi.setProvokingVertexMode:", hasProvokingMeth, "concrete=%d", (int)hasProvokingMeth);
    report("spi.setColorResolveTexture:...yInvert:", hasColorResMeth, "concrete=%d", (int)hasColorResMeth);
    report("spi.renderEnc.updateFence:afterStages:", hasFenceUpdMeth, "concrete=%d", (int)hasFenceUpdMeth);
}

// -----------------------------------------------------------------------------
// Suite 2: MTLTexture Metadata, Views & 6 SNORM Formats
// -----------------------------------------------------------------------------

static void suite2_texture_metadata(id<MTLDevice> dev) {
    printf("\n=== Suite 2: MTLTexture Metadata, Views & SNORM Formats ===\n");

    // 2a. TextureBuffer (TBO)
    {
        id<MTLBuffer> buf = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureTypeTextureBuffer;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 64;
        td.height = 1;
        td.depth = 1;
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tbo = buf ? [buf newTextureWithDescriptor:td offset:0 bytesPerRow:256] : nil;
        if (!tbo) tbo = [dev newTextureWithDescriptor:td];
        report("tex.textureType(TextureBuffer)",
               tbo != nil && tbo.textureType == MTLTextureTypeTextureBuffer,
               "tex=%p type=%lu (expected %lu)", (__bridge void *)tbo,
               (unsigned long)(tbo ? tbo.textureType : 999), (unsigned long)MTLTextureTypeTextureBuffer);
    }

    // 2b. 2DMultisampleArray
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DMultisampleArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16;
        td.height = 16;
        td.sampleCount = 4;
        td.arrayLength = 2;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msArr = [dev newTextureWithDescriptor:td];
        report("tex.2DMultisampleArray",
               msArr != nil && msArr.textureType == MTLTextureType2DMultisampleArray && msArr.arrayLength == 2,
               "tex=%p type=%lu arrayLength=%lu (expected type=%lu len=2)",
               (__bridge void *)msArr,
               (unsigned long)(msArr ? msArr.textureType : 999),
               (unsigned long)(msArr ? msArr.arrayLength : 0),
               (unsigned long)MTLTextureType2DMultisampleArray);
    }

    // 2c. CubeArray arrayLength
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureTypeCubeArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16;
        td.height = 16;
        td.arrayLength = 2;
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ca = [dev newTextureWithDescriptor:td];
        report("tex.CubeArray.arrayLength",
               ca != nil && ca.textureType == MTLTextureTypeCubeArray && ca.arrayLength == 2,
               "tex=%p type=%lu arrayLength=%lu (expected type=%lu len=2)",
               (__bridge void *)ca,
               (unsigned long)(ca ? ca.textureType : 999),
               (unsigned long)(ca ? ca.arrayLength : 0),
               (unsigned long)MTLTextureTypeCubeArray);
    }

    // 2d. storageMode & resourceOptions (Private vs Shared)
    {
        MTLTextureDescriptor *tdP = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:16 height:16 mipmapped:NO];
        tdP.storageMode = MTLStorageModePrivate;
        tdP.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tP = [dev newTextureWithDescriptor:tdP];

        MTLTextureDescriptor *tdS = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:16 height:16 mipmapped:NO];
        tdS.storageMode = MTLStorageModeShared;
        tdS.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tS = [dev newTextureWithDescriptor:tdS];

        bool okP = tP != nil && tP.storageMode == MTLStorageModePrivate &&
                   ((tP.resourceOptions & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate);
        bool okS = tS != nil && tS.storageMode == MTLStorageModeShared &&
                   ((tS.resourceOptions & MTLResourceStorageModeMask) == MTLResourceStorageModeShared);
        report("tex.storageMode(Private)", okP,
               "storageMode=%lu resourceOpts=0x%lx (expected Private=%lu)",
               (unsigned long)(tP ? tP.storageMode : 999),
               (unsigned long)(tP ? tP.resourceOptions : 0),
               (unsigned long)MTLStorageModePrivate);
        report("tex.storageMode(Shared)", okS,
               "storageMode=%lu resourceOpts=0x%lx (expected Shared=%lu)",
               (unsigned long)(tS ? tS.storageMode : 999),
               (unsigned long)(tS ? tS.resourceOptions : 0),
               (unsigned long)MTLStorageModeShared);
    }

    // 2e. Cube -> 2DArray view
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                         size:16
                                                                                    mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        id<MTLTexture> view = cube ? [cube newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                             textureType:MTLTextureType2DArray
                                                                  levels:NSMakeRange(0, 1)
                                                                  slices:NSMakeRange(0, 6)] : nil;
        report("tex.view(Cube->2DArray)",
               view != nil && view.textureType == MTLTextureType2DArray && view.arrayLength == 6,
               "cube=%p view=%p type=%lu len=%lu",
               (__bridge void *)cube, (__bridge void *)view,
               (unsigned long)(view ? view.textureType : 999),
               (unsigned long)(view ? view.arrayLength : 0));
    }

    // 2f. 6 SNORM formats
    const struct { const char *name; MTLPixelFormat pf; } snorms[] = {
        {"R8Snorm",     MTLPixelFormatR8Snorm},
        {"R16Snorm",    MTLPixelFormatR16Snorm},
        {"RG8Snorm",    MTLPixelFormatRG8Snorm},
        {"RG16Snorm",   MTLPixelFormatRG16Snorm},
        {"RGBA8Snorm",  MTLPixelFormatRGBA8Snorm},
        {"RGBA16Snorm", MTLPixelFormatRGBA16Snorm},
    };
    int snormOk = 0;
    char missing[128] = "";
    for (size_t i = 0; i < sizeof(snorms) / sizeof(snorms[0]); i++) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:snorms[i].pf
                                                                                      width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        if (t) {
            snormOk++;
        } else {
            strncat(missing, snorms[i].name, sizeof(missing) - strlen(missing) - 2);
            strncat(missing, " ", sizeof(missing) - strlen(missing) - 1);
        }
    }
    report("tex.snorm6Formats", snormOk == 6, "%d/6 created%s%s",
           snormOk, missing[0] ? " missing: " : "", missing);
}

// -----------------------------------------------------------------------------
// Suite 3: Guard-Page BC7 Compressed replaceRegion:/getBytes: (isolated child)
// -----------------------------------------------------------------------------

static void suite3_bc7_guard_page(const char *self_exe) {
    printf("\n=== Suite 3: Guard-Page BC7 Compressed replaceRegion:/getBytes: ===\n");
    char *argv[] = { (char *)self_exe, (char *)"--bc7-child", NULL };
    int code = 0, sig = 0;
    int r = run_child_timeout(argv, 10, &code, &sig);
    if (r == 0 && code == 0) {
        report("bc7.guardPageReplaceGetBytes", true, "child exited 0 (no OOB, readback exact)");
    } else if (r == 1) {
        report("bc7.guardPageReplaceGetBytes", false, "OOB CRASH: child killed by signal %d (%s)", sig, strsignal(sig));
    } else if (r == 2) {
        report("bc7.guardPageReplaceGetBytes", false, "child timed out (>10s)");
    } else {
        report("bc7.guardPageReplaceGetBytes", false, "child exited with code %d (r=%d)", code, r);
    }
}

// -----------------------------------------------------------------------------
// Suite 4: MTLFence & Sandbox-Safe MTLEvent
// -----------------------------------------------------------------------------

static void suite4_fence_and_event(id<MTLDevice> dev, const char *self_exe) {
    printf("\n=== Suite 4: MTLFence & Sandbox-Safe MTLEvent ===\n");

    // 4a. MTLFence creation + concrete encoder methods
    {
        bool hasNewFence = class_has_concrete_method(object_getClass(dev), @selector(newFence));
        id<MTLFence> fence = hasNewFence ? [dev newFence] : nil;
        bool ok = false;
        if (fence) {
            id<MTLCommandQueue> q = [dev newCommandQueue];
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:16 height:16 mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            bool hasUpd = enc && class_has_concrete_method(object_getClass(enc), @selector(updateFence:afterStages:));
            bool hasWait = enc && class_has_concrete_method(object_getClass(enc), @selector(waitForFence:beforeStages:));
            if (enc) {
                if (hasUpd) [enc updateFence:fence afterStages:MTLRenderStageFragment];
                [enc endEncoding];
            }
            id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rpd];
            if (enc2) {
                if (hasWait) [enc2 waitForFence:fence beforeStages:MTLRenderStageVertex];
                [enc2 endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];
            ok = hasUpd && hasWait && cb.status == MTLCommandBufferStatusCompleted;
        }
        report("sync.MTLFence", ok, "hasNewFence=%d fence=%p", (int)hasNewFence, (__bridge void *)fence);
    }

    // 4b. Same-CB MTLEvent signal->wait (must not deadlock for 5s!)
    {
        char *argv[] = { (char *)self_exe, (char *)"--event-self-child", NULL };
        int code = 0, sig = 0;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int r = run_child_timeout(argv, 2, &code, &sig);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ms = ((double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9) * 1000.0;
        if (r == 0 && code == 0) {
            report("sync.MTLEvent.sameCBSignalWait", true, "completed in %.1f ms", ms);
        } else if (r == 2) {
            report("sync.MTLEvent.sameCBSignalWait", false, "DEADLOCK (>2000 ms timeout)");
        } else if (r == 1) {
            report("sync.MTLEvent.sameCBSignalWait", false, "killed by signal %d", sig);
        } else {
            report("sync.MTLEvent.sameCBSignalWait", false, "child exit code %d (%.1f ms)", code, ms);
        }
    }

    // 4c. Sandboxed MTLEvent under Seatbelt (deny ipc-posix-shm*)
    {
        char *argv[] = {
            (char *)"/usr/bin/sandbox-exec",
            (char *)"-p",
            (char *)"(version 1)(allow default)(deny ipc-posix-shm*)",
            (char *)self_exe,
            (char *)"--sandbox-event-child",
            NULL
        };
        int code = 0, sig = 0;
        int r = run_child_timeout(argv, 5, &code, &sig);
        if (r == 0 && code == 0) {
            report("sync.MTLEvent.seatbeltNoShm", true, "newEvent + signal/wait succeeded under deny ipc-posix-shm*");
        } else if (r == 1) {
            report("sync.MTLEvent.seatbeltNoShm", false, "killed by signal %d", sig);
        } else if (r == 2) {
            report("sync.MTLEvent.seatbeltNoShm", false, "timed out (>5s)");
        } else {
            report("sync.MTLEvent.seatbeltNoShm", false, "failed with exit code %d (11 => newEvent returned nil)", code);
        }
    }
}

// -----------------------------------------------------------------------------
// Suite 5: OpenGL 4.1 Rendering Tests + Metal OpenGL-mode Default Viewport Test
// -----------------------------------------------------------------------------

static GLuint gl_compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "GL shader compile error: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint gl_link(const char *vsSrc, const char *fsSrc) {
    GLuint vs = gl_compile(GL_VERTEX_SHADER, vsSrc);
    GLuint fs = gl_compile(GL_FRAGMENT_SHADER, fsSrc);
    if (!vs || !fs) { if (vs) glDeleteShader(vs); if (fs) glDeleteShader(fs); return 0; }
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "GL link error: %s\n", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

static bool px_is(const uint8_t *buf, int W, int x, int y, int r, int g, int b) {
    const uint8_t *p = buf + ((size_t)y * (size_t)W + (size_t)x) * 4u;
    return abs((int)p[0] - r) <= 16 && abs((int)p[1] - g) <= 16 && abs((int)p[2] - b) <= 16;
}

static void suite5_opengl41(id<MTLDevice> mtlDev) {
    printf("\n=== Suite 5: OpenGL 4.1 & Metal OpenGL-Mode Rendering Checks ===\n");

    CGLRendererInfoObj rinfo = NULL;
    GLint nrend = 0;
    CGLContextObj ctx = NULL;
    if (CGLQueryRendererInfo(0xFFFFFFFFu, &rinfo, &nrend) == kCGLNoError && rinfo) {
        for (GLint i = 0; i < nrend && !ctx; i++) {
            GLint rid = 0, accel = 0;
            CGLDescribeRenderer(rinfo, i, kCGLRPRendererID, &rid);
            CGLDescribeRenderer(rinfo, i, kCGLRPAccelerated, &accel);
            if (!accel) continue;
            CGLPixelFormatAttribute attrs[] = {
                kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
                kCGLPFARendererID, (CGLPixelFormatAttribute)rid,
                kCGLPFAAccelerated,
                kCGLPFAAllowOfflineRenderers,
                (CGLPixelFormatAttribute)0
            };
            CGLPixelFormatObj pf = NULL;
            GLint npf = 0;
            if (CGLChoosePixelFormat(attrs, &pf, &npf) == kCGLNoError && pf) {
                CGLCreateContext(pf, NULL, &ctx);
                CGLDestroyPixelFormat(pf);
            }
        }
        CGLDestroyRendererInfo(rinfo);
    }

    if (!ctx) {
        report("gl.contextCreate", false, "could not create accelerated OpenGL 4.1 Core context");
        return;
    }
    CGLSetCurrentContext(ctx);
    report_info("gl.renderer", "%s | %s | %s",
                (const char *)glGetString(GL_VENDOR),
                (const char *)glGetString(GL_RENDERER),
                (const char *)glGetString(GL_VERSION));

    const int W = 64, H = 64;
    GLuint fbo = 0, colorTex = 0, depthRb = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &colorTex);
    glBindTexture(GL_TEXTURE_2D, colorTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorTex, 0);

    glGenRenderbuffers(1, &depthRb);
    glBindRenderbuffer(GL_RENDERBUFFER, depthRb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, H);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthRb);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        report("gl.fboComplete", false, "status=0x%x", (unsigned)glCheckFramebufferStatus(GL_FRAMEBUFFER));
        CGLSetCurrentContext(NULL);
        CGLDestroyContext(ctx);
        return;
    }

    const char *kSmoothVS =
        "#version 410 core\n"
        "layout(location=0) in vec3 pos;\n"
        "layout(location=1) in vec4 col;\n"
        "out vec4 vcol;\n"
        "void main(){ vcol = col; gl_Position = vec4(pos, 1.0); }\n";
    const char *kSmoothFS =
        "#version 410 core\n"
        "in vec4 vcol;\n"
        "out vec4 frag;\n"
        "void main(){ frag = vcol; }\n";
    const char *kFlatVS =
        "#version 410 core\n"
        "layout(location=0) in vec3 pos;\n"
        "layout(location=1) in vec4 col;\n"
        "flat out vec4 vcol;\n"
        "void main(){ vcol = col; gl_Position = vec4(pos, 1.0); }\n";
    const char *kFlatFS =
        "#version 410 core\n"
        "flat in vec4 vcol;\n"
        "out vec4 frag;\n"
        "void main(){ frag = vcol; }\n";

    GLuint progSmooth = gl_link(kSmoothVS, kSmoothFS);
    GLuint progFlat   = gl_link(kFlatVS, kFlatFS);
    GLuint vao = 0, vbo = 0, ibo = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ibo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 7 * sizeof(float), (const void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 7 * sizeof(float), (const void *)(3 * sizeof(float)));

    uint8_t px[64 * 64 * 4];
    glViewport(0, 0, W, H);

    // 5.1 GL_PRIMITIVE_RESTART indexed strip with custom restart index 8 (vertex 8 is red at origin)
    if (progSmooth) {
        const float verts[9 * 7] = {
            -0.9f, -0.5f, 0.0f,  0,1,0,1,
            -0.3f, -0.5f, 0.0f,  0,1,0,1,
            -0.9f,  0.5f, 0.0f,  0,1,0,1,
            -0.3f,  0.5f, 0.0f,  0,1,0,1,
             0.3f, -0.5f, 0.0f,  0,1,0,1,
             0.9f, -0.5f, 0.0f,  0,1,0,1,
             0.3f,  0.5f, 0.0f,  0,1,0,1,
             0.9f,  0.5f, 0.0f,  0,1,0,1,
             0.0f,  0.0f, 0.0f,  1,0,0,1,
        };
        const uint16_t idx[9] = { 0, 1, 2, 3, 8, 4, 5, 6, 7 };
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_DYNAMIC_DRAW);

        glDisable(GL_DEPTH_TEST);
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(progSmooth);
        glEnable(GL_PRIMITIVE_RESTART);
        glPrimitiveRestartIndex(8);
        glDrawElements(GL_TRIANGLE_STRIP, 9, GL_UNSIGNED_SHORT, 0);
        glDisable(GL_PRIMITIVE_RESTART);
        glFinish();
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

        bool okL = px_is(px, W, 12, 32, 0, 255, 0);
        bool okC = px_is(px, W, 32, 32, 0, 0, 255);
        bool okR = px_is(px, W, 52, 32, 0, 255, 0);
        const uint8_t *pC = px + (32 * W + 32) * 4;
        report("gl.primitiveRestart(customIdx=8)", okL && okC && okR,
               "L=%d C=(%u,%u,%u) R=%d (expect L=G C=B R=G)", (int)okL, pC[0], pC[1], pC[2], (int)okR);
    }

    // 5.2 GL_POLYGON_OFFSET_FILL (setDepthBias)
    if (progSmooth) {
        const float redQuad[6 * 7] = {
            -1,-1,0, 1,0,0,1,   1,-1,0, 1,0,0,1,   1, 1,0, 1,0,0,1,
            -1,-1,0, 1,0,0,1,   1, 1,0, 1,0,0,1,  -1, 1,0, 1,0,0,1,
        };
        const float grnQuad[6 * 7] = {
            -0.5f,-0.5f,0, 0,1,0,1,   0.5f,-0.5f,0, 0,1,0,1,   0.5f, 0.5f,0, 0,1,0,1,
            -0.5f,-0.5f,0, 0,1,0,1,   0.5f, 0.5f,0, 0,1,0,1,  -0.5f, 0.5f,0, 0,1,0,1,
        };
        glClearColor(0, 0, 1, 1);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glDepthFunc(GL_LEQUAL);
        glUseProgram(progSmooth);

        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(redQuad), redQuad, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 6);

        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(-2.0f, -2.0f);
        glDepthFunc(GL_LESS);
        glBufferData(GL_ARRAY_BUFFER, sizeof(grnQuad), grnQuad, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glFinish();
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

        const uint8_t *pC = px + (32 * W + 32) * 4;
        report("gl.polygonOffsetFill(setDepthBias)", px_is(px, W, 32, 32, 0, 255, 0),
               "center=(%u,%u,%u) (expect green 0,255,0)", pC[0], pC[1], pC[2]);
    }

    // 5.3 GL_DEPTH_CLAMP (setDepthClipMode:Clamp)
    if (progSmooth) {
        const float farQuad[6 * 7] = {
            -1,-1,2.0f, 0,1,0,1,   1,-1,2.0f, 0,1,0,1,   1, 1,2.0f, 0,1,0,1,
            -1,-1,2.0f, 0,1,0,1,   1, 1,2.0f, 0,1,0,1,  -1, 1,2.0f, 0,1,0,1,
        };
        glDisable(GL_DEPTH_TEST);
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_DEPTH_CLAMP);
        glUseProgram(progSmooth);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(farQuad), farQuad, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glDisable(GL_DEPTH_CLAMP);
        glFinish();
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

        const uint8_t *pC = px + (32 * W + 32) * 4;
        report("gl.depthClamp(z=2.0)", px_is(px, W, 32, 32, 0, 255, 0),
               "center=(%u,%u,%u) (expect green 0,255,0)", pC[0], pC[1], pC[2]);
    }

    // 5.4 GL_LINE polygon mode (setTriangleFillMode:Lines)
    if (progSmooth) {
        const float wireQuad[6 * 7] = {
            -0.8f,-0.8f,0, 0,1,0,1,   0.8f,-0.8f,0, 0,1,0,1,   0.8f, 0.8f,0, 0,1,0,1,
            -0.8f,-0.8f,0, 0,1,0,1,   0.8f, 0.8f,0, 0,1,0,1,  -0.8f, 0.8f,0, 0,1,0,1,
        };
        glDisable(GL_DEPTH_TEST);
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        glUseProgram(progSmooth);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(wireQuad), wireQuad, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        glFinish();
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

        bool interiorBlue = px_is(px, W, 16, 48, 0, 0, 255) && px_is(px, W, 48, 16, 0, 0, 255);
        int greenCount = 0;
        for (int i = 0; i < W * H; i++) {
            if (px[i * 4 + 1] > 200 && px[i * 4 + 2] < 50) greenCount++;
        }
        const uint8_t *pIn = px + (48 * W + 16) * 4;
        report("gl.polygonMode(GL_LINE)", interiorBlue && greenCount > 20 && greenCount < 1500,
               "interior=(%u,%u,%u) greenPx=%d (expect interior=B, 20<green<1500)",
               pIn[0], pIn[1], pIn[2], greenCount);
    }

    // 5.5 glProvokingVertex FIRST vs LAST
    if (progFlat) {
        const float triL[3 * 7] = {
            -0.9f, -0.8f, 0,  1,0,0,1,
            -0.1f, -0.8f, 0,  0,0,1,1,
            -0.5f,  0.8f, 0,  0,1,0,1,
        };
        const float triR[3 * 7] = {
             0.1f, -0.8f, 0,  1,0,0,1,
             0.9f, -0.8f, 0,  0,0,1,1,
             0.5f,  0.8f, 0,  0,1,0,1,
        };
        glDisable(GL_DEPTH_TEST);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(progFlat);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);

        glProvokingVertex(GL_FIRST_VERTEX_CONVENTION);
        glBufferData(GL_ARRAY_BUFFER, sizeof(triL), triL, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        glProvokingVertex(GL_LAST_VERTEX_CONVENTION);
        glBufferData(GL_ARRAY_BUFFER, sizeof(triR), triR, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFinish();
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

        const uint8_t *pL = px + (20 * W + 16) * 4;
        const uint8_t *pR = px + (20 * W + 48) * 4;
        bool okL = px_is(px, W, 16, 20, 255, 0, 0);
        bool okR = px_is(px, W, 48, 20, 0, 255, 0);
        report("gl.provokingVertex(FIRST vs LAST)", okL && okR,
               "FIRST=(%u,%u,%u) LAST=(%u,%u,%u) (expect R, G)",
               pL[0], pL[1], pL[2], pR[0], pR[1], pR[2]);
    }

    // 5.6 Deferred MSAA FBO Resolve (4x MSAA -> single-sample FBO via glBlitFramebuffer)
    if (progSmooth) {
        GLuint msFbo = 0, msCol = 0;
        glGenFramebuffers(1, &msFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, msFbo);
        glGenRenderbuffers(1, &msCol);
        glBindRenderbuffer(GL_RENDERBUFFER, msCol);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, msCol);

        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
            const float slant[3 * 7] = {
                -1.0f, -1.0f, 0,  0,1,0,1,
                 1.0f, -1.0f, 0,  0,1,0,1,
                 0.27f, 1.0f, 0,  0,1,0,1,
            };
            glDisable(GL_DEPTH_TEST);
            glClearColor(0, 0, 1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glUseProgram(progSmooth);
            glBindBuffer(GL_ARRAY_BUFFER, vbo);
            glBufferData(GL_ARRAY_BUFFER, sizeof(slant), slant, GL_DYNAMIC_DRAW);
            glDrawArrays(GL_TRIANGLES, 0, 3);

            glBindFramebuffer(GL_READ_FRAMEBUFFER, msFbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
            glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFinish();
            glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

            bool inG = px_is(px, W, 32, 8, 0, 255, 0);
            bool outB = px_is(px, W, 4, 58, 0, 0, 255);
            int blended = 0;
            for (int i = 0; i < W * H; i++) {
                uint8_t g = px[i * 4 + 1], b = px[i * 4 + 2];
                if (g > 16 && g < 240 && b > 16 && b < 240) blended++;
            }
            const uint8_t *pIn = px + (8 * W + 32) * 4;
            const uint8_t *pOut = px + (58 * W + 4) * 4;
            report("gl.msaaDeferredResolve(4x)", inG && outB && blended > 0,
                   "in=(%u,%u,%u) out=(%u,%u,%u) edgeBlendedPx=%d",
                   pIn[0], pIn[1], pIn[2], pOut[0], pOut[1], pOut[2], blended);
        } else {
            report("gl.msaaDeferredResolve(4x)", false, "MSAA FBO incomplete (0x%x)",
                   (unsigned)glCheckFramebufferStatus(GL_FRAMEBUFFER));
        }
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glDeleteRenderbuffers(1, &msCol);
        glDeleteFramebuffers(1, &msFbo);
    }

    // 5.7a OpenGL negative-Z depth range & ordering (z=-0.8 vs z=-0.5 vs z=-0.9)
    if (progSmooth) {
        const float qNear[6 * 7] = {
            -1,-1,-0.8f, 0,1,0,1,   1,-1,-0.8f, 0,1,0,1,   1, 1,-0.8f, 0,1,0,1,
            -1,-1,-0.8f, 0,1,0,1,   1, 1,-0.8f, 0,1,0,1,  -1, 1,-0.8f, 0,1,0,1,
        };
        const float qBehind[6 * 7] = {
            -0.6f,-0.6f,-0.5f, 1,0,0,1,   0.6f,-0.6f,-0.5f, 1,0,0,1,   0.6f, 0.6f,-0.5f, 1,0,0,1,
            -0.6f,-0.6f,-0.5f, 1,0,0,1,   0.6f, 0.6f,-0.5f, 1,0,0,1,  -0.6f, 0.6f,-0.5f, 1,0,0,1,
        };
        const float qFront[6 * 7] = {
             0.1f, 0.1f,-0.9f, 1,1,0,1,   0.8f, 0.1f,-0.9f, 1,1,0,1,   0.8f, 0.8f,-0.9f, 1,1,0,1,
             0.1f, 0.1f,-0.9f, 1,1,0,1,   0.8f, 0.8f,-0.9f, 1,1,0,1,   0.1f, 0.8f,-0.9f, 1,1,0,1,
        };
        glClearColor(0, 0, 1, 1);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glDepthFunc(GL_LESS);
        glUseProgram(progSmooth);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);

        glBufferData(GL_ARRAY_BUFFER, sizeof(qNear), qNear, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glBufferData(GL_ARRAY_BUFFER, sizeof(qBehind), qBehind, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glBufferData(GL_ARRAY_BUFFER, sizeof(qFront), qFront, GL_DYNAMIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glFinish();
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

        const uint8_t *pC = px + (32 * W + 32) * 4;
        const uint8_t *pUR = px + (48 * W + 48) * 4;
        bool okC = px_is(px, W, 32, 32, 0, 255, 0);
        bool okUR = px_is(px, W, 48, 48, 255, 255, 0);
        report("gl.depthNegZ(z=-0.8,-0.5,-0.9)", okC && okUR,
               "center=(%u,%u,%u)[expect G] UR=(%u,%u,%u)[expect Y]",
               pC[0], pC[1], pC[2], pUR[0], pUR[1], pUR[2]);
    }

    glDeleteProgram(progSmooth);
    glDeleteProgram(progFlat);
    glDeleteBuffers(1, &ibo);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteRenderbuffers(1, &depthRb);
    glDeleteTextures(1, &colorTex);
    glDeleteFramebuffers(1, &fbo);
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);

    // 5.7b Metal openGLModeEnabled default-viewport (no setViewport: call) z=-0.8 depth test
    if (mtlDev) {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 gl_defvp_vs(uint vid [[vertex_id]]) {\n"
             "    const float2 p[6] = { {-1,-1}, {1,-1}, {1,1}, {-1,-1}, {1,1}, {-1,1} };\n"
             "    return float4(p[vid], -0.8f, 1.0f);\n"
             "}\n"
             "fragment float4 gl_defvp_fs() { return float4(0.0f, 1.0f, 0.0f, 1.0f); }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [mtlDev newLibraryWithSource:msl options:nil error:&err];
        id<MTLFunction> vs = lib ? [lib newFunctionWithName:@"gl_defvp_vs"] : nil;
        id<MTLFunction> fs = lib ? [lib newFunctionWithName:@"gl_defvp_fs"] : nil;
        MTLRenderPipelineDescriptor *pdesc = [MTLRenderPipelineDescriptor new];
        pdesc.vertexFunction = vs;
        pdesc.fragmentFunction = fs;
        pdesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdesc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        if ([pdesc respondsToSelector:sel_registerName("setOpenGLModeEnabled:")]) {
            ((void (*)(id, SEL, BOOL))objc_msgSend)(pdesc, sel_registerName("setOpenGLModeEnabled:"), YES);
        }
        id<MTLRenderPipelineState> pso = (vs && fs) ? [mtlDev newRenderPipelineStateWithDescriptor:pdesc error:&err] : nil;

        MTLTextureDescriptor *ctd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:64 height:64 mipmapped:NO];
        ctd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        ctd.storageMode = MTLStorageModeShared;
        id<MTLTexture> ctex = [mtlDev newTextureWithDescriptor:ctd];

        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                       width:64 height:64 mipmapped:NO];
        dtd.usage = MTLTextureUsageRenderTarget;
        dtd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dtex = [mtlDev newTextureWithDescriptor:dtd];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [mtlDev newDepthStencilStateWithDescriptor:dsd];

        if (pso && ctex && dtex && dss) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = ctex;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
            rpd.depthAttachment.texture = dtex;
            rpd.depthAttachment.loadAction = MTLLoadActionClear;
            rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
            rpd.depthAttachment.clearDepth = 1.0;
            if ([rpd respondsToSelector:sel_registerName("setOpenGLModeEnabled:")]) {
                ((void (*)(id, SEL, BOOL))objc_msgSend)(rpd, sel_registerName("setOpenGLModeEnabled:"), YES);
            }
            id<MTLCommandQueue> q = [mtlDev newCommandQueue];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            // Deliberately do NOT call setViewport: to test default viewport in open_gl_mode!
            [enc setRenderPipelineState:pso];
            [enc setDepthStencilState:dss];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            uint8_t mpx[64 * 64 * 4];
            memset(mpx, 0, sizeof(mpx));
            [ctex getBytes:mpx bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
            const uint8_t *pC = mpx + (32 * 64 + 32) * 4;
            report("mtl.openGLDefaultViewport(z=-0.8)", px_is(mpx, 64, 32, 32, 0, 255, 0),
                   "center=(%u,%u,%u) (expect green 0,255,0 without setViewport:)", pC[0], pC[1], pC[2]);
        } else {
            report("mtl.openGLDefaultViewport(z=-0.8)", false, "setup failed: %s",
                   err ? err.localizedDescription.UTF8String : "nil resource");
        }
    }
}

int main(int argc, char **argv) {
    if (argc >= 2) {
        if (strcmp(argv[1], "--bc7-child") == 0) return child_bc7_guard_page();
        if (strcmp(argv[1], "--event-self-child") == 0) return child_event_self_signal_wait();
        if (strcmp(argv[1], "--sandbox-event-child") == 0) return child_sandbox_event();
    }

    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "FATAL: MTLCreateSystemDefaultDevice() returned nil\n");
            return 2;
        }
        suite1_device_caps(dev);
        suite2_texture_metadata(dev);
        suite3_bc7_guard_page(argv[0]);
        suite4_fence_and_event(dev, argv[0]);
        suite5_opengl41(dev);

        printf("\n=== SUMMARY: PASSED=%d  FAILED=%d  INFO=%d ===\n", g_pass, g_fail, g_info);
        return (g_fail == 0) ? 0 : 1;
    }
}
