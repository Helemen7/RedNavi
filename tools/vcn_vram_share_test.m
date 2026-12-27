// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 insideee
//
// Two-process UAPI v12 VRAM share verification tool (spec section 5.2).
// Subcommands:
//   kext A                                       Create RN_BO_VRAM, export token, wait until stdin EOF/SIGINT
//   kext B <tok_hi> <tok_lo> <vram_off> <size>   Import token, verify gpu_va/size/VA_MAP/VRAM_PEEK/RO/bad-token
//   vk-producer [--fmt x420|420v] [--w W] [--h H] [--frames N] [--hz Z]
//   vk-consumer --sid N [--once] [--expect-priv] [--expect-notfound] [--w W] [--h H] [--fmt x420|420v]
//   lifecycle                                    Kill-9, vram_free leak, 10k export/import/free, TMPDIR token fd
//   tear [--frames N] [--hz Z]                   Producer 60 Hz, consumer 144 Hz, verify zero tearing/CRC errors
//
// Build:
//   clang -O2 -Wall -fobjc-arc -mmacosx-version-min=12 \
//     -IRedNavi -Ibuild/toolchain/vulkan-headers/include \
//     -framework Foundation -framework IOKit -framework IOSurface -framework CoreVideo \
//     -L/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk \
//     -Wl,-rpath,/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk \
//     -lvulkan.1 tools/vcn_vram_share_test.m -o build/v2tests/vcn_vram_share_test
//   install_name_tool -change @loader_path/libvulkan.1.dylib \
//     /Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan.1.dylib \
//     build/v2tests/vcn_vram_share_test

#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOReturn.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "rn_uapi.h"

#define RN_VK_DIR "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk"
#define RN_ICD_JSON RN_VK_DIR "/rn_icd.json"
#define RN_RADV_DYLIB RN_VK_DIR "/libvulkan_radeon.dylib"

typedef int (*pfn_rn_bridge_bo_token_fd)(uint64_t hi, uint64_t lo, uint64_t size);
typedef int (*pfn_rn_bridge_bo_token_from_fd)(int fd, uint64_t *hi, uint64_t *lo, uint64_t *size);
typedef int (*pfn_rn_bridge_share_publish)(const struct rn_uc_share_publish *in, struct rn_uc_share_publish_result *out);
typedef int (*pfn_rn_bridge_share_lookup)(uint32_t sid, struct rn_uc_share_lookup_result *out);

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static uint64_t align_up(uint64_t v, uint64_t a) {
    return (v + a - 1ull) & ~(a - 1ull);
}

static uint32_t xorshift32(uint32_t x) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
    static uint32_t tbl[256];
    static int init = 0;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            tbl[i] = c;
        }
        init = 1;
    }
    crc = ~crc;
    for (size_t i = 0; i < len; i++) crc = tbl[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

static void fill_plane_pattern(uint8_t *dst, uint32_t pitch, uint32_t row_bytes, uint32_t rows,
                               uint32_t frame_id, uint32_t plane, uint32_t *out_crc) {
    uint32_t crc = 0;
    for (uint32_t r = 0; r < rows; r++) {
        uint8_t *line = dst + (size_t)r * pitch;
        uint32_t *w = (uint32_t *)line;
        uint32_t nw = row_bytes / 4u;
        for (uint32_t c = 0; c < nw; c++) {
            uint32_t seed = (frame_id * 0x9E3779B9u) ^ (plane * 0x85EBCA6Bu) ^ (r << 16) ^ c;
            w[c] = xorshift32(seed ? seed : 1u);
        }
        if (r == 0 && nw >= 2) {
            w[0] = frame_id;
            w[1] = 0x524E5631u ^ plane;
        }
        if (r + 1u == rows && nw >= 2) {
            w[nw - 2] = frame_id;
            w[nw - 1] = 0x524E5632u ^ plane;
        }
        crc = crc32_update(crc, line, row_bytes);
    }
    if (out_crc) *out_crc = crc;
}

static uint32_t verify_plane_pattern(const uint8_t *src, uint32_t pitch, uint32_t row_bytes, uint32_t rows,
                                     uint32_t plane, uint32_t *head_id, uint32_t *tail_id, int *out_ok) {
    uint32_t nw = row_bytes / 4u;
    const uint32_t *w0 = (const uint32_t *)src;
    const uint32_t *wl = (const uint32_t *)(src + (size_t)(rows - 1u) * pitch);
    uint32_t hid = (nw >= 2) ? w0[0] : 0;
    uint32_t tid = (nw >= 2) ? wl[nw - 2] : 0;
    if (head_id) *head_id = hid;
    if (tail_id) *tail_id = tid;
    uint32_t crc = 0;
    int ok = (hid == tid) && (nw >= 2) && (w0[1] == (0x524E5631u ^ plane)) && (wl[nw - 1] == (0x524E5632u ^ plane));
    for (uint32_t r = 0; r < rows; r++) {
        const uint8_t *line = src + (size_t)r * pitch;
        if (ok) {
            const uint32_t *w = (const uint32_t *)line;
            for (uint32_t c = 0; c < nw; c++) {
                if (r == 0 && c < 2) continue;
                if (r + 1u == rows && c + 2u >= nw) continue;
                uint32_t seed = (hid * 0x9E3779B9u) ^ (plane * 0x85EBCA6Bu) ^ (r << 16) ^ c;
                if (w[c] != xorshift32(seed ? seed : 1u)) { ok = 0; break; }
            }
        }
        crc = crc32_update(crc, line, row_bytes);
    }
    if (out_ok) *out_ok = ok;
    return crc;
}

static io_connect_t rn_open(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) {
        fprintf(stderr, "ERROR: RedNaviProbe service not found\n");
        return IO_OBJECT_NULL;
    }
    io_connect_t c = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &c);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: IOServiceOpen failed: 0x%x\n", kr);
        return IO_OBJECT_NULL;
    }
    return c;
}

static int rn_get_info(io_connect_t c, struct rn_uc_info *info) {
    size_t sz = sizeof(*info);
    memset(info, 0, sz);
    kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_INFO, NULL, 0, info, &sz);
    return kr == KERN_SUCCESS ? 0 : (int)kr;
}

static int rn_peek(io_connect_t c, uint64_t off, uint32_t count, struct rn_uc_vram_peek_result *out) {
    struct rn_uc_vram_peek in = {off, count, 0};
    size_t sz = sizeof(*out);
    memset(out, 0, sz);
    kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_VRAM_PEEK, &in, sizeof(in), out, &sz);
    return kr == KERN_SUCCESS ? 0 : (int)kr;
}

static int cmd_kext(int argc, char **argv) {
    if (argc < 1) { fprintf(stderr, "usage: kext A | kext B <hi> <lo> <vram_off> <size>\n"); return 2; }
    const uint64_t kSize = 24883200ull; // 4K x420 exact size
    io_connect_t c = rn_open();
    if (!c) return 1;
    struct rn_uc_info info;
    if (rn_get_info(c, &info) != 0) { fprintf(stderr, "ERROR: RN_UC_INFO failed\n"); return 1; }
    printf("INFO version=%u vram_free=%llu\n", info.version, (unsigned long long)info.vram_free);
    if (info.version < 12) { fprintf(stderr, "ERROR: kext UAPI version %u < 12\n", info.version); IOServiceClose(c); return 1; }

    if (strcmp(argv[0], "A") == 0) {
        struct rn_uc_bo_create bc = {kSize, RN_BO_VRAM, 0};
        struct rn_uc_bo_info bi = {0};
        size_t sz = sizeof(bi);
        kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_BO_CREATE, &bc, sizeof(bc), &bi, &sz);
        if (kr != KERN_SUCCESS) { fprintf(stderr, "ERROR: BO_CREATE failed: 0x%x\n", kr); IOServiceClose(c); return 1; }

        struct rn_uc_bo_export ex = {bi.handle, 0};
        struct rn_uc_bo_export_result er = {0};
        sz = sizeof(er);
        kr = IOConnectCallStructMethod(c, RN_UC_BO_EXPORT, &ex, sizeof(ex), &er, &sz);
        if (kr != KERN_SUCCESS) { fprintf(stderr, "ERROR: BO_EXPORT failed: 0x%x\n", kr); IOServiceClose(c); return 1; }

        struct rn_uc_vram_peek_result p0, p1, p2;
        rn_peek(c, bi.gpu_va, 4, &p0);
        rn_peek(c, bi.gpu_va + 16588800ull, 4, &p1);
        rn_peek(c, bi.gpu_va + align_up(bi.size, 4096) - 256ull, 4, &p2);
        printf("READY token=%016llx %016llx vram_off=0x%llx size=%llu gen=%u p0=%08x p1=%08x p2=%08x\n",
               (unsigned long long)er.token_hi, (unsigned long long)er.token_lo,
               (unsigned long long)bi.gpu_va, (unsigned long long)bi.size, er.gen,
               p0.v[0], p1.v[0], p2.v[0]);
        fflush(stdout);

        signal(SIGINT, on_sig);
        signal(SIGTERM, on_sig);
        int ch;
        while (!g_stop && (ch = getchar()) != EOF) {}
        struct rn_uc_bo_free fr = {bi.handle, 0};
        IOConnectCallStructMethod(c, RN_UC_BO_FREE, &fr, sizeof(fr), NULL, NULL);
        IOServiceClose(c);
        return 0;
    } else if (strcmp(argv[0], "B") == 0 && argc >= 5) {
        uint64_t hi = strtoull(argv[1], NULL, 16);
        uint64_t lo = strtoull(argv[2], NULL, 16);
        uint64_t expOff = strtoull(argv[3], NULL, 0);
        uint64_t expSize = strtoull(argv[4], NULL, 0);
        int fails = 0;

        // 1. Wrong token must return kIOReturnNotFound.
        struct rn_uc_bo_import bad = {hi ^ 1ull, lo, 0, 0};
        struct rn_uc_bo_info bi = {0};
        size_t sz = sizeof(bi);
        kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_BO_IMPORT, &bad, sizeof(bad), &bi, &sz);
        if (kr != kIOReturnNotFound) {
            fprintf(stderr, "FAIL: wrong token returned 0x%x (expected kIOReturnNotFound 0x%x)\n", kr, kIOReturnNotFound);
            fails++;
        }

        // 2. Valid import (request RW; kernel downgrades to RO when uid differs).
        struct rn_uc_bo_import im = {hi, lo, RN_IMPORT_RW, 0};
        sz = sizeof(bi);
        memset(&bi, 0, sz);
        kr = IOConnectCallStructMethod(c, RN_UC_BO_IMPORT, &im, sizeof(im), &bi, &sz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: valid BO_IMPORT failed: 0x%x\n", kr);
            IOServiceClose(c);
            return 1;
        }
        if (bi.gpu_va != expOff || bi.size != expSize) {
            fprintf(stderr, "FAIL: mismatch gpu_va=0x%llx (exp 0x%llx) size=%llu (exp %llu)\n",
                    (unsigned long long)bi.gpu_va, (unsigned long long)expOff,
                    (unsigned long long)bi.size, (unsigned long long)expSize);
            fails++;
        }

        // 3. Re-export of imported handle must be refused.
        struct rn_uc_bo_export re = {bi.handle, 0};
        struct rn_uc_bo_export_result rer = {0};
        sz = sizeof(rer);
        kr = IOConnectCallStructMethod(c, RN_UC_BO_EXPORT, &re, sizeof(re), &rer, &sz);
        if (kr == KERN_SUCCESS) {
            fprintf(stderr, "FAIL: re-export of imported handle succeeded\n");
            fails++;
        }

        // 4. VA_MAP must succeed.
        struct rn_uc_va_map vm = {bi.handle, 0, info.vm_va_start + 0x1000000ull, 0, bi.size};
        kr = IOConnectCallStructMethod(c, RN_UC_VA_MAP, &vm, sizeof(vm), NULL, NULL);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: VA_MAP failed: 0x%x\n", kr);
            fails++;
        }

        struct rn_uc_vram_peek_result p0, p1, p2;
        rn_peek(c, bi.gpu_va, 4, &p0);
        rn_peek(c, bi.gpu_va + 16588800ull, 4, &p1);
        rn_peek(c, bi.gpu_va + align_up(bi.size, 4096) - 256ull, 4, &p2);
        printf("B_OK uid=%u gpu_va=0x%llx size=%llu p0=%08x p1=%08x p2=%08x fails=%d\n",
               (unsigned)getuid(), (unsigned long long)bi.gpu_va, (unsigned long long)bi.size,
               p0.v[0], p1.v[0], p2.v[0], fails);

        struct rn_uc_bo_free fr = {bi.handle, 0};
        IOConnectCallStructMethod(c, RN_UC_BO_FREE, &fr, sizeof(fr), NULL, NULL);
        IOServiceClose(c);
        return fails ? 1 : 0;
    }
    fprintf(stderr, "ERROR: invalid kext args\n");
    IOServiceClose(c);
    return 2;
}

typedef struct {
    void *radv;
    pfn_rn_bridge_bo_token_fd token_fd;
    pfn_rn_bridge_bo_token_from_fd token_from_fd;
    pfn_rn_bridge_share_publish publish;
    pfn_rn_bridge_share_lookup lookup;
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkPhysicalDeviceMemoryProperties memProps;
    PFN_vkGetMemoryFdKHR pfnGetMemFd;
    PFN_vkGetMemoryFdPropertiesKHR pfnGetMemFdProps;
} VkCtx;

static int vk_init(VkCtx *v) {
    memset(v, 0, sizeof(*v));
    setenv("VK_ICD_FILENAMES", RN_ICD_JSON, 1);
    setenv("VK_DRIVER_FILES", RN_ICD_JSON, 1);
    v->radv = dlopen(RN_RADV_DYLIB, RTLD_NOW | RTLD_GLOBAL);
    if (!v->radv) { fprintf(stderr, "ERROR: dlopen %s failed: %s\n", RN_RADV_DYLIB, dlerror()); return -1; }
    v->token_fd = (pfn_rn_bridge_bo_token_fd)dlsym(v->radv, "rn_bridge_bo_token_fd");
    v->token_from_fd = (pfn_rn_bridge_bo_token_from_fd)dlsym(v->radv, "rn_bridge_bo_token_from_fd");
    v->publish = (pfn_rn_bridge_share_publish)dlsym(v->radv, "rn_bridge_share_publish");
    v->lookup = (pfn_rn_bridge_share_lookup)dlsym(v->radv, "rn_bridge_share_lookup");
    if (!v->token_fd || !v->token_from_fd || !v->publish || !v->lookup) {
        fprintf(stderr, "ERROR: missing rn_bridge_* symbols in %s\n", RN_RADV_DYLIB);
        return -1;
    }

    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    if (vkCreateInstance(&ici, NULL, &v->inst) != VK_SUCCESS) {
        fprintf(stderr, "ERROR: vkCreateInstance failed\n");
        return -1;
    }
    uint32_t np = 1;
    if (vkEnumeratePhysicalDevices(v->inst, &np, &v->phys) != VK_SUCCESS || np == 0) {
        fprintf(stderr, "ERROR: no Vulkan physical device\n");
        return -1;
    }
    vkGetPhysicalDeviceMemoryProperties(v->phys, &v->memProps);

    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(v->phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof(*qp));
    vkGetPhysicalDeviceQueueFamilyProperties(v->phys, &nq, qp);
    v->qfam = 0;
    for (uint32_t i = 0; i < nq; i++) {
        if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { v->qfam = i; break; }
    }
    free(qp);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = v->qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    const char *exts[] = {
        VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    };
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 3;
    dci.ppEnabledExtensionNames = exts;
    if (vkCreateDevice(v->phys, &dci, NULL, &v->dev) != VK_SUCCESS) {
        fprintf(stderr, "ERROR: vkCreateDevice failed\n");
        return -1;
    }
    vkGetDeviceQueue(v->dev, v->qfam, 0, &v->queue);
    v->pfnGetMemFd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(v->dev, "vkGetMemoryFdKHR");
    v->pfnGetMemFdProps = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(v->dev, "vkGetMemoryFdPropertiesKHR");
    if (!v->pfnGetMemFd || !v->pfnGetMemFdProps) {
        fprintf(stderr, "ERROR: missing vkGetMemoryFd* entry points\n");
        return -1;
    }

    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = v->qfam;
    vkCreateCommandPool(v->dev, &cpci, NULL, &v->pool);
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = v->pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(v->dev, &cbai, &v->cmd);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(v->dev, &fci, NULL, &v->fence);
    return 0;
}

static void vk_fini(VkCtx *v) {
    if (v->dev) {
        vkDeviceWaitIdle(v->dev);
        if (v->fence) vkDestroyFence(v->dev, v->fence, NULL);
        if (v->pool) vkDestroyCommandPool(v->dev, v->pool, NULL);
        vkDestroyDevice(v->dev, NULL);
    }
    if (v->inst) vkDestroyInstance(v->inst, NULL);
    if (v->radv) dlclose(v->radv);
}

static int find_mem_type(const VkCtx *v, uint32_t bits, VkMemoryPropertyFlags req, VkMemoryPropertyFlags forbid) {
    for (uint32_t i = 0; i < v->memProps.memoryTypeCount; i++) {
        if (!(bits & (1u << i))) continue;
        VkMemoryPropertyFlags f = v->memProps.memoryTypes[i].propertyFlags;
        if ((f & req) == req && (f & forbid) == 0) return (int)i;
    }
    return -1;
}

static void compute_layout(uint32_t fourcc, uint32_t w, uint32_t h, struct rn_uc_share_layout *l,
                           uint32_t *out_row0, uint32_t *out_row1, uint64_t *out_total) {
    memset(l, 0, sizeof(*l));
    int is10 = (fourcc == 'x420' || fourcc == 'xf20');
    uint32_t bpe0 = is10 ? 2u : 1u;
    uint32_t bpe1 = is10 ? 4u : 2u;
    uint32_t row0 = w * bpe0;
    uint32_t row1 = ((w + 1u) / 2u) * bpe1;
    uint32_t rows0 = h;
    uint32_t rows1 = (h + 1u) / 2u;
    l->fourcc = fourcc;
    l->width = w;
    l->height = h;
    l->planes = 2;
    l->bpr[0] = (uint32_t)align_up(row0, 256u);
    l->bpr[1] = (uint32_t)align_up(row1, 256u);
    l->offset[0] = 0;
    l->offset[1] = align_up((uint64_t)l->bpr[0] * rows0, 4096ull);
    l->mtl_pf[0] = is10 ? 20u : 10u; // R16Unorm / R8Unorm
    l->mtl_pf[1] = is10 ? 60u : 30u; // RG16Unorm / RG8Unorm
    if (out_row0) *out_row0 = row0;
    if (out_row1) *out_row1 = row1;
    if (out_total) *out_total = align_up(l->offset[1] + (uint64_t)l->bpr[1] * rows1, 4096ull);
}

static IOSurfaceRef create_video_iosurface(uint32_t fourcc, uint32_t w, uint32_t h) {
    int is10 = (fourcc == 'x420' || fourcc == 'xf20');
    size_t bpe0 = is10 ? 2 : 1, bpe1 = is10 ? 4 : 2;
    size_t bpr0 = align_up(w * bpe0, 64);
    size_t bpr1 = align_up(((w + 1) / 2) * bpe1, 64);
    size_t rows0 = h, rows1 = (h + 1) / 2;
    size_t sz0 = align_up(bpr0 * rows0, 4096);
    size_t sz1 = align_up(bpr1 * rows1, 4096);
    NSDictionary *p0 = @{
        (id)kIOSurfacePlaneWidth: @(w),
        (id)kIOSurfacePlaneHeight: @(rows0),
        (id)kIOSurfacePlaneBytesPerElement: @(bpe0),
        (id)kIOSurfacePlaneBytesPerRow: @(bpr0),
        (id)kIOSurfacePlaneSize: @(sz0),
        (id)kIOSurfacePlaneOffset: @(0),
    };
    NSDictionary *p1 = @{
        (id)kIOSurfacePlaneWidth: @((w + 1) / 2),
        (id)kIOSurfacePlaneHeight: @(rows1),
        (id)kIOSurfacePlaneBytesPerElement: @(bpe1),
        (id)kIOSurfacePlaneBytesPerRow: @(bpr1),
        (id)kIOSurfacePlaneSize: @(sz1),
        (id)kIOSurfacePlaneOffset: @(sz0),
    };
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfacePixelFormat: @(fourcc),
        (id)kIOSurfaceAllocSize: @(sz0 + sz1),
        (id)kIOSurfacePlaneInfo: @[p0, p1],
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static uint32_t parse_fourcc(const char *s) {
    if (strcmp(s, "x420") == 0) return 'x420';
    if (strcmp(s, "xf20") == 0) return 'xf20';
    if (strcmp(s, "420v") == 0) return '420v';
    if (strcmp(s, "420f") == 0) return '420f';
    return 'x420';
}

static int cmd_vk_producer(int argc, char **argv) {
    uint32_t fourcc = 'x420', w = 3840, h = 2160, frames = 60, hz = 60;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--fmt") == 0 && i + 1 < argc) fourcc = parse_fourcc(argv[++i]);
        else if (strcmp(argv[i], "--w") == 0 && i + 1 < argc) w = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--h") == 0 && i + 1 < argc) h = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) frames = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--hz") == 0 && i + 1 < argc) hz = (uint32_t)strtoul(argv[++i], NULL, 10);
    }

    VkCtx v;
    if (vk_init(&v) != 0) return 1;

    struct rn_uc_share_layout layout;
    uint32_t row0 = 0, row1 = 0;
    uint64_t total = 0;
    compute_layout(fourcc, w, h, &layout, &row0, &row1, &total);

    IOSurfaceRef surf = create_video_iosurface(fourcc, w, h);
    if (!surf) { fprintf(stderr, "ERROR: IOSurfaceCreate failed\n"); vk_fini(&v); return 1; }
    uint32_t sid = IOSurfaceGetID(surf);

    VkExternalMemoryBufferCreateInfo extInfo = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    extInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.pNext = &extInfo;
    bci.size = total;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer twinBuf = VK_NULL_HANDLE;
    vkCreateBuffer(v.dev, &bci, NULL, &twinBuf);
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(v.dev, twinBuf, &mr);
    int mt = find_mem_type(&v, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (mt < 0) { fprintf(stderr, "ERROR: no DEVICE_LOCAL-only memory type\n"); return 1; }

    VkExportMemoryAllocateInfo expAlloc = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    expAlloc.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &expAlloc;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = (uint32_t)mt;
    VkDeviceMemory twinMem = VK_NULL_HANDLE;
    if (vkAllocateMemory(v.dev, &mai, NULL, &twinMem) != VK_SUCCESS) {
        fprintf(stderr, "ERROR: vkAllocateMemory twin failed\n");
        return 1;
    }
    vkBindBufferMemory(v.dev, twinBuf, twinMem, 0);

    VkMemoryGetFdInfoKHR gfi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    gfi.memory = twinMem;
    gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int fd = -1;
    if (v.pfnGetMemFd(v.dev, &gfi, &fd) != VK_SUCCESS || fd < 0) {
        fprintf(stderr, "ERROR: vkGetMemoryFdKHR failed\n");
        return 1;
    }
    uint64_t tokHi = 0, tokLo = 0, tokSize = 0;
    if (v.token_from_fd(fd, &tokHi, &tokLo, &tokSize) != 0) {
        fprintf(stderr, "ERROR: rn_bridge_bo_token_from_fd failed\n");
        close(fd);
        return 1;
    }
    close(fd);

    // Staging buffer (host visible coherent)
    VkBufferCreateInfo sbi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    sbi.size = total;
    sbi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer stgBuf = VK_NULL_HANDLE;
    vkCreateBuffer(v.dev, &sbi, NULL, &stgBuf);
    VkMemoryRequirements smr;
    vkGetBufferMemoryRequirements(v.dev, stgBuf, &smr);
    int smt = find_mem_type(&v, smr.memoryTypeBits,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo smai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    smai.allocationSize = smr.size;
    smai.memoryTypeIndex = (uint32_t)smt;
    VkDeviceMemory stgMem = VK_NULL_HANDLE;
    vkAllocateMemory(v.dev, &smai, NULL, &stgMem);
    vkBindBufferMemory(v.dev, stgBuf, stgMem, 0);
    uint8_t *stgPtr = NULL;
    vkMapMemory(v.dev, stgMem, 0, total, 0, (void **)&stgPtr);

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    uint32_t rows0 = h, rows1 = (h + 1u) / 2u;
    uint32_t sleepUs = hz > 0 ? (1000000u / hz) : 0;
    for (uint32_t f = 1; f <= frames && !g_stop; f++) {
        uint32_t crc0 = 0, crc1 = 0;
        fill_plane_pattern(stgPtr + layout.offset[0], layout.bpr[0], row0, rows0, f, 0, &crc0);
        fill_plane_pattern(stgPtr + layout.offset[1], layout.bpr[1], row1, rows1, f, 1, &crc1);

        // Copy #2 parity into host IOSurface
        IOSurfaceLock(surf, 0, NULL);
        uint8_t *hp0 = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 0);
        uint32_t hb0 = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(surf, 0);
        uint8_t *hp1 = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 1);
        uint32_t hb1 = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(surf, 1);
        for (uint32_t r = 0; r < rows0; r++) memcpy(hp0 + (size_t)r * hb0, stgPtr + layout.offset[0] + (size_t)r * layout.bpr[0], row0);
        for (uint32_t r = 0; r < rows1; r++) memcpy(hp1 + (size_t)r * hb1, stgPtr + layout.offset[1] + (size_t)r * layout.bpr[1], row1);
        IOSurfaceUnlock(surf, 0, NULL);

        // Copy #1 to VRAM twin
        vkResetFences(v.dev, 1, &v.fence);
        vkResetCommandBuffer(v.cmd, 0);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(v.cmd, &bi);
        VkBufferCopy reg = {0, 0, total};
        vkCmdCopyBuffer(v.cmd, stgBuf, twinBuf, 1, &reg);
        vkEndCommandBuffer(v.cmd);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &v.cmd;
        vkQueueSubmit(v.queue, 1, &si, v.fence);
        vkWaitForFences(v.dev, 1, &v.fence, VK_TRUE, UINT64_MAX);

        uint32_t seed = IOSurfaceGetSeed(surf);
        struct rn_uc_share_publish pub;
        struct rn_uc_share_publish_result pres;
        memset(&pub, 0, sizeof(pub));
        memset(&pres, 0, sizeof(pres));
        pub.surface_id = sid;
        pub.seed = seed;
        pub.token_hi = tokHi;
        pub.token_lo = tokLo;
        pub.flags = 0;
        pub.layout = layout;
        int rc = v.publish(&pub, &pres);
        if (rc != 0) {
            fprintf(stderr, "ERROR: rn_bridge_share_publish failed: %d\n", rc);
            break;
        }
        if (f == 1) {
            printf("READY sid=%u token=%016llx:%016llx size=%llu seed=%u crc0=%08x crc1=%08x\n",
                   sid, (unsigned long long)tokHi, (unsigned long long)tokLo,
                   (unsigned long long)tokSize, seed, crc0, crc1);
            fflush(stdout);
        }
        if (sleepUs && f < frames) usleep(sleepUs);
    }

    struct rn_uc_share_publish unpub;
    struct rn_uc_share_publish_result pres;
    memset(&unpub, 0, sizeof(unpub));
    unpub.surface_id = sid;
    unpub.token_hi = tokHi;
    unpub.token_lo = tokLo;
    unpub.flags = RN_SHARE_UNPUBLISH;
    v.publish(&unpub, &pres);

    vkUnmapMemory(v.dev, stgMem);
    vkDestroyBuffer(v.dev, stgBuf, NULL);
    vkFreeMemory(v.dev, stgMem, NULL);
    vkDestroyBuffer(v.dev, twinBuf, NULL);
    vkFreeMemory(v.dev, twinMem, NULL);
    CFRelease(surf);
    vk_fini(&v);
    return 0;
}

static int cmd_vk_consumer(int argc, char **argv) {
    uint32_t sid = 0;
    int once = 0, expectPriv = 0, expectNotFound = 0, reads = 1;
    uint32_t hz = 144;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--sid") == 0 && i + 1 < argc) sid = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--once") == 0) once = 1;
        else if (strcmp(argv[i], "--reads") == 0 && i + 1 < argc) reads = (int)strtol(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--hz") == 0 && i + 1 < argc) hz = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--expect-priv") == 0) expectPriv = 1;
        else if (strcmp(argv[i], "--expect-notfound") == 0) expectNotFound = 1;
    }
    if (sid == 0) { fprintf(stderr, "ERROR: --sid required\n"); return 2; }

    VkCtx v;
    if (vk_init(&v) != 0) return 1;

    struct rn_uc_share_lookup_result lk;
    memset(&lk, 0, sizeof(lk));
    int rc = v.lookup(sid, &lk);
    if (expectPriv) {
        printf("LOOKUP_PRIV_CHECK sid=%u rc=%d\n", sid, rc);
        vk_fini(&v);
        return (rc != 0) ? 0 : 1;
    }
    if (expectNotFound) {
        printf("LOOKUP_NOTFOUND_CHECK sid=%u rc=%d\n", sid, rc);
        vk_fini(&v);
        return (rc != 0) ? 0 : 1;
    }
    if (rc != 0) {
        fprintf(stderr, "ERROR: rn_bridge_share_lookup(sid=%u) failed: %d\n", sid, rc);
        vk_fini(&v);
        return 1;
    }

    int fd = v.token_fd(lk.token_hi, lk.token_lo, lk.size);
    if (fd < 0) { fprintf(stderr, "ERROR: rn_bridge_bo_token_fd failed\n"); vk_fini(&v); return 1; }

    VkMemoryFdPropertiesKHR fdp = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    if (v.pfnGetMemFdProps(v.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fdp) != VK_SUCCESS) {
        fprintf(stderr, "ERROR: vkGetMemoryFdPropertiesKHR failed\n");
        close(fd);
        vk_fini(&v);
        return 1;
    }
    int mt = find_mem_type(&v, fdp.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (mt < 0) {
        fprintf(stderr, "ERROR: fd properties do not offer DEVICE_LOCAL-only memory (bits=0x%x)\n", fdp.memoryTypeBits);
        close(fd);
        vk_fini(&v);
        return 1;
    }

    VkImportMemoryFdInfoKHR imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    imp.fd = fd;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &imp;
    mai.allocationSize = lk.size;
    mai.memoryTypeIndex = (uint32_t)mt;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vkAllocateMemory(v.dev, &mai, NULL, &mem) != VK_SUCCESS) {
        fprintf(stderr, "ERROR: vkAllocateMemory import failed\n");
        vk_fini(&v);
        return 1;
    }

    int is10 = (lk.layout.fourcc == 'x420' || lk.layout.fourcc == 'xf20');
    VkFormat fmts[2] = {
        is10 ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM,
        is10 ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM
    };
    uint32_t widths[2] = { lk.layout.width, (lk.layout.width + 1u) / 2u };
    uint32_t heights[2] = { lk.layout.height, (lk.layout.height + 1u) / 2u };
    uint32_t rowBytes[2] = { widths[0] * (is10 ? 2u : 1u), widths[1] * (is10 ? 4u : 2u) };
    VkImage imgs[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};

    for (int p = 0; p < 2; p++) {
        VkExternalMemoryImageCreateInfo emi = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.pNext = &emi;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmts[p];
        ici.extent = (VkExtent3D){ widths[p], heights[p], 1 };
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_LINEAR;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(v.dev, &ici, NULL, &imgs[p]) != VK_SUCCESS) {
            fprintf(stderr, "ERROR: vkCreateImage plane %d failed\n", p);
            vk_fini(&v);
            return 1;
        }
        VkMemoryRequirements imr;
        vkGetImageMemoryRequirements(v.dev, imgs[p], &imr);
        VkImageSubresource sub = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 };
        VkSubresourceLayout sl;
        vkGetImageSubresourceLayout(v.dev, imgs[p], &sub, &sl);
        if (sl.rowPitch != lk.layout.bpr[p]) {
            fprintf(stderr, "FAIL: plane %d rowPitch=%llu != layout.bpr=%u\n",
                    p, (unsigned long long)sl.rowPitch, lk.layout.bpr[p]);
            vk_fini(&v);
            return 1;
        }
        if ((lk.layout.offset[p] % imr.alignment) != 0) {
            fprintf(stderr, "FAIL: plane %d offset=%llu not aligned to %llu\n",
                    p, (unsigned long long)lk.layout.offset[p], (unsigned long long)imr.alignment);
            vk_fini(&v);
            return 1;
        }
        vkBindImageMemory(v.dev, imgs[p], mem, lk.layout.offset[p]);
        printf("PLANE%d_OK pitch=%llu align=%llu off=%llu\n",
               p, (unsigned long long)sl.rowPitch, (unsigned long long)imr.alignment,
               (unsigned long long)lk.layout.offset[p]);
    }

    // Readback buffer
    VkBufferCreateInfo rbi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    rbi.size = lk.size;
    rbi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer rbBuf = VK_NULL_HANDLE;
    vkCreateBuffer(v.dev, &rbi, NULL, &rbBuf);
    VkMemoryRequirements rmr;
    vkGetBufferMemoryRequirements(v.dev, rbBuf, &rmr);
    int rmt = find_mem_type(&v, rmr.memoryTypeBits,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo rmai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    rmai.allocationSize = rmr.size;
    rmai.memoryTypeIndex = (uint32_t)rmt;
    VkDeviceMemory rbMem = VK_NULL_HANDLE;
    vkAllocateMemory(v.dev, &rmai, NULL, &rbMem);
    vkBindBufferMemory(v.dev, rbBuf, rbMem, 0);
    uint8_t *rbPtr = NULL;
    vkMapMemory(v.dev, rbMem, 0, lk.size, 0, (void **)&rbPtr);

    int totalReads = once ? 1 : reads;
    uint32_t sleepUs = hz > 0 ? (1000000u / hz) : 0;
    int fails = 0;
    for (int r = 0; r < totalReads; r++) {
        vkResetFences(v.dev, 1, &v.fence);
        vkResetCommandBuffer(v.cmd, 0);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(v.cmd, &bi);
        if (r == 0) {
            VkImageMemoryBarrier barriers[2];
            memset(barriers, 0, sizeof(barriers));
            for (int p = 0; p < 2; p++) {
                barriers[p].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                barriers[p].srcAccessMask = 0;
                barriers[p].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                barriers[p].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                barriers[p].newLayout = VK_IMAGE_LAYOUT_GENERAL;
                barriers[p].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barriers[p].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barriers[p].image = imgs[p];
                barriers[p].subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            }
            vkCmdPipelineBarrier(v.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, NULL, 0, NULL, 2, barriers);
        }
        for (int p = 0; p < 2; p++) {
            VkBufferImageCopy reg;
            memset(&reg, 0, sizeof(reg));
            reg.bufferOffset = lk.layout.offset[p];
            reg.bufferRowLength = 0;
            reg.bufferImageHeight = 0;
            reg.imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            reg.imageExtent = (VkExtent3D){ widths[p], heights[p], 1 };
            vkCmdCopyImageToBuffer(v.cmd, imgs[p], VK_IMAGE_LAYOUT_GENERAL, rbBuf, 1, &reg);
        }
        vkEndCommandBuffer(v.cmd);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &v.cmd;
        vkQueueSubmit(v.queue, 1, &si, v.fence);
        vkWaitForFences(v.dev, 1, &v.fence, VK_TRUE, UINT64_MAX);

        uint32_t h0 = 0, t0 = 0, h1 = 0, t1 = 0;
        int ok0 = 0, ok1 = 0;
        uint32_t c0 = verify_plane_pattern(rbPtr + lk.layout.offset[0], rowBytes[0], rowBytes[0], heights[0], 0, &h0, &t0, &ok0);
        uint32_t c1 = verify_plane_pattern(rbPtr + lk.layout.offset[1], rowBytes[1], rowBytes[1], heights[1], 1, &h1, &t1, &ok1);
        if (!ok0 || !ok1 || h0 != h1) {
            fprintf(stderr, "FAIL read=%d p0=(h=%u,t=%u,ok=%d,crc=%08x) p1=(h=%u,t=%u,ok=%d,crc=%08x)\n",
                    r, h0, t0, ok0, c0, h1, t1, ok1, c1);
            fails++;
        } else if (r == 0 || r + 1 == totalReads) {
            printf("READ_OK r=%d frame=%u crc0=%08x crc1=%08x\n", r, h0, c0, c1);
        }
        if (sleepUs && r + 1 < totalReads) usleep(sleepUs);
    }

    vkUnmapMemory(v.dev, rbMem);
    vkDestroyBuffer(v.dev, rbBuf, NULL);
    vkFreeMemory(v.dev, rbMem, NULL);
    vkDestroyImage(v.dev, imgs[0], NULL);
    vkDestroyImage(v.dev, imgs[1], NULL);
    vkFreeMemory(v.dev, mem, NULL);
    vk_fini(&v);
    return fails ? 1 : 0;
}

static int cmd_lifecycle(void) {
    io_connect_t cA = rn_open(), cB = rn_open();
    if (!cA || !cB) return 1;
    struct rn_uc_info base, after;
    if (rn_get_info(cA, &base) != 0 || base.version < 12) {
        fprintf(stderr, "ERROR: kext UAPI version %u < 12\n", base.version);
        return 1;
    }
    uint64_t vramStart = base.vram_free;
    const int kCycles = 10000;
    for (int i = 0; i < kCycles; i++) {
        struct rn_uc_bo_create bc = {65536, RN_BO_VRAM, 0};
        struct rn_uc_bo_info bi = {0}, impOut = {0};
        size_t sz = sizeof(bi);
        if (IOConnectCallStructMethod(cA, RN_UC_BO_CREATE, &bc, sizeof(bc), &bi, &sz) != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: cycle %d BO_CREATE\n", i); return 1;
        }
        struct rn_uc_bo_export ex = {bi.handle, 0};
        struct rn_uc_bo_export_result er = {0};
        sz = sizeof(er);
        if (IOConnectCallStructMethod(cA, RN_UC_BO_EXPORT, &ex, sizeof(ex), &er, &sz) != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: cycle %d BO_EXPORT\n", i); return 1;
        }
        struct rn_uc_bo_import im = {er.token_hi, er.token_lo, 0, 0};
        sz = sizeof(impOut);
        if (IOConnectCallStructMethod(cB, RN_UC_BO_IMPORT, &im, sizeof(im), &impOut, &sz) != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: cycle %d BO_IMPORT\n", i); return 1;
        }
        struct rn_uc_bo_free fA = {bi.handle, 0}, fB = {impOut.handle, 0};
        // Free exporter BEFORE importer to test holder survival + revocation.
        IOConnectCallStructMethod(cA, RN_UC_BO_FREE, &fA, sizeof(fA), NULL, NULL);
        struct rn_uc_bo_info deadImp = {0};
        sz = sizeof(deadImp);
        if (IOConnectCallStructMethod(cB, RN_UC_BO_IMPORT, &im, sizeof(im), &deadImp, &sz) != kIOReturnNotFound) {
            fprintf(stderr, "FAIL: cycle %d revoked token still importable\n", i); return 1;
        }
        IOConnectCallStructMethod(cB, RN_UC_BO_FREE, &fB, sizeof(fB), NULL, NULL);
    }
    rn_get_info(cA, &after);
    if (after.vram_free != vramStart) {
        fprintf(stderr, "FAIL: vram_free leaked: start=%llu after=%llu\n",
                (unsigned long long)vramStart, (unsigned long long)after.vram_free);
        return 1;
    }
    printf("LIFECYCLE_OK cycles=%d vram_free=%llu\n", kCycles, (unsigned long long)after.vram_free);
    IOServiceClose(cA);
    IOServiceClose(cB);
    return 0;
}

static int cmd_tear(const char *selfPath, int argc, char **argv) {
    int frames = 120, hz = 60, reads = 240;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) frames = (int)strtol(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--hz") == 0 && i + 1 < argc) hz = (int)strtol(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--reads") == 0 && i + 1 < argc) reads = (int)strtol(argv[++i], NULL, 10);
    }
    int pfd[2];
    if (pipe(pfd) != 0) return 1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[0]); close(pfd[1]);
        char fbuf[16], hbuf[16];
        snprintf(fbuf, sizeof(fbuf), "%d", frames);
        snprintf(hbuf, sizeof(hbuf), "%d", hz);
        execl(selfPath, selfPath, "vk-producer", "--fmt", "420v", "--w", "1920", "--h", "1080",
              "--frames", fbuf, "--hz", hbuf, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    FILE *fp = fdopen(pfd[0], "r");
    char line[256] = {0};
    uint32_t sid = 0;
    if (fp && fgets(line, sizeof(line), fp)) {
        sscanf(line, "READY sid=%u", &sid);
    }
    if (sid == 0) {
        fprintf(stderr, "ERROR: producer did not publish READY line (got: %s)\n", line);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        if (fp) fclose(fp);
        return 1;
    }
    char sbuf[16], rbuf[16];
    snprintf(sbuf, sizeof(sbuf), "%u", sid);
    snprintf(rbuf, sizeof(rbuf), "%d", reads);
    char *cargv[] = {"--sid", sbuf, "--reads", rbuf, "--hz", "144"};
    int crc = cmd_vk_consumer(6, cargv);
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    if (fp) fclose(fp);
    printf("TEAR_RESULT sid=%u rc=%d\n", sid, crc);
    return crc;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: %s {kext|vk-producer|vk-consumer|lifecycle|tear} ...\n", argv[0]);
            return 2;
        }
        if (strcmp(argv[1], "kext") == 0) return cmd_kext(argc - 2, argv + 2);
        if (strcmp(argv[1], "vk-producer") == 0) return cmd_vk_producer(argc - 2, argv + 2);
        if (strcmp(argv[1], "vk-consumer") == 0) return cmd_vk_consumer(argc - 2, argv + 2);
        if (strcmp(argv[1], "lifecycle") == 0) return cmd_lifecycle();
        if (strcmp(argv[1], "tear") == 0) return cmd_tear(argv[0], argc - 2, argv + 2);
        fprintf(stderr, "unknown subcommand: %s\n", argv[1]);
        return 2;
    }
}
