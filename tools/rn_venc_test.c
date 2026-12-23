// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Test of the VCN encoder (RedNaviVideo/rn_vk_video_encode.c) on a Vulkan device of its own: no Metal, no VideoToolbox, no change to any other process. It encodes a
// moving NV12 picture, writes the Annex-B stream and, on request, the source frames, so that a software decoder can compare the two.
//
//     clang -arch x86_64 -O2 -mmacosx-version-min=12.0 -I<vulkan headers> -IRedNaviVideo tools/rn_venc_test.c RedNaviVideo/rn_vk_video_encode.c -o rn_venc_test
//     ./rn_venc_test h264|hevc WIDTH HEIGHT FRAMES OUT.bin [SOURCE.nv12]
//     ffmpeg -i OUT.bin -f rawvideo -pix_fmt nv12 DEC.nv12, then compare DEC with SOURCE as raw video: the psnr filter converts colours when only one input is tagged.
//
// RN_VENC_QP=n encodes at a constant QP in place of the 8 Mbit/s target, RN_VENC_CBR=1 at a constant rate, RN_VENC_STILL=1 repeats the first picture.
// RN_VK_DIR is the folder of libvulkan_radeon.dylib (default: the installed plug-in's). FRAMES 0 stops after the capabilities, before anything reaches the card.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include <vulkan/vulkan.h>

#include "rn_vk_video_encode.h"

static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
static double cpu(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6; }

static void draw(uint8_t *y, uint8_t *uv, int w, int h, int f) {
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) y[j * w + i] = (uint8_t)(16 + ((i + f * 4) / 4 + j / 4) % 220);
    for (int j = 0; j < h / 2; j++) for (int i = 0; i < w / 2; i++) { uv[j * w + i * 2] = (uint8_t)(64 + (i + f) / 8 % 128); uv[j * w + i * 2 + 1] = (uint8_t)(64 + (j + f) / 8 % 128); }
    const int bx = (f * 6) % (w - 128), by = h / 3;
    for (int j = 0; j < 128 && by + j < h; j++) memset(y + (by + j) * w + bx, 235, 128);
}

int main(int argc, char **argv) {
    if (argc < 6) { fprintf(stderr, "usage: %s h264|hevc WIDTH HEIGHT FRAMES OUT [SOURCE]\n", argv[0]); return 2; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    const rn_vk_venc_codec_t codec = !strcmp(argv[1], "hevc") ? RN_VENC_HEVC : RN_VENC_H264;
    const int w = atoi(argv[2]), h = atoi(argv[3]), frames = atoi(argv[4]);

    char path[1024];
    const char *dir = getenv("RN_VK_DIR");
    snprintf(path, sizeof(path), "%s/libvulkan_radeon.dylib", dir ? dir : "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk");
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) { printf("dlopen: %s\n", dlerror()); return 1; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) { printf("no vk_icdGetInstanceProcAddr\n"); return 1; }

    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "rn_venc_test", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = ((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst);
    if (r) { printf("vkCreateInstance %d\n", r); return 1; }
#define I(n) PFN_##n n##_ = (PFN_##n)gipa(inst, #n)
    I(vkEnumeratePhysicalDevices); I(vkEnumerateDeviceExtensionProperties); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkCreateDevice); I(vkGetPhysicalDeviceProperties);
    uint32_t n = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    r = vkEnumeratePhysicalDevices_(inst, &n, &phys);
    if (r < 0 || !n) { printf("no device (%d)\n", r); return 1; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties_(phys, &props);
    printf("device: %s, driver 0x%x\n", props.deviceName, props.driverVersion);

    const char *want[] = {VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME};
    const char *on[4];
    uint32_t non = 0, next = 0;
    vkEnumerateDeviceExtensionProperties_(phys, NULL, &next, NULL);
    VkExtensionProperties *ext = calloc(next, sizeof(*ext));
    vkEnumerateDeviceExtensionProperties_(phys, NULL, &next, ext);
    for (int k = 0; k < 4; k++) {
        int found = 0;
        for (uint32_t i = 0; i < next; i++) if (!strcmp(ext[i].extensionName, want[k])) found = 1;
        printf("  %-32s %s\n", want[k], found ? "yes" : "NO");
        if (found) on[non++] = want[k];
    }

    VkQueueFamilyProperties qf[16];
    uint32_t nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties_(phys, &nq, qf);
    VkDeviceQueueCreateInfo qci[16];
    const float prio = 1.0f;
    int tx = -1, enc = -1;
    for (uint32_t i = 0; i < nq; i++) {
        printf("  queue family %u: flags 0x%x, %u queues\n", i, qf[i].queueFlags, qf[i].queueCount);
        if (tx < 0 && (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) tx = (int)i;
        if (enc < 0 && (qf[i].queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR)) enc = (int)i;
    }
    if (enc < 0) { printf("RESULT: no encode queue\n"); return 3; }
    uint32_t nqci = 0;
    if (tx >= 0) qci[nqci++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = (uint32_t)tx, .queueCount = 1, .pQueuePriorities = &prio};
    qci[nqci++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = (uint32_t)enc, .queueCount = 1, .pQueuePriorities = &prio};
    VkPhysicalDeviceHostQueryResetFeatures hq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES, .hostQueryReset = VK_TRUE};
    VkPhysicalDeviceSynchronization2Features s2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, .pNext = &hq, .synchronization2 = VK_TRUE};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &s2, .queueCreateInfoCount = nqci, .pQueueCreateInfos = qci, .enabledExtensionCount = non, .ppEnabledExtensionNames = on};
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice_(phys, &dci, NULL, &dev);
    if (r) { printf("RESULT: vkCreateDevice %d\n", r); return 3; }

    rn_vk_video_shared_device_t sh = {.instance = inst, .physical_device = phys, .device = dev, .gipa = (void *)gipa, .tx_queue_family = tx, .decode_queue_family = -1, .enabled_dev_extensions = on, .enabled_dev_extension_count = non};
    rn_vk_venc_caps_t caps;
    rn_vk_venc_ctx_t *ctx = rn_vk_venc_open_shared(&sh, &caps);
    printf("encoder: %s; codecs 0x%x, family %u\n", caps.status_reason, caps.codecs_mask, caps.encode_queue_family);
    for (int c = 0; c < 2; c++) printf("  %s: up to %ux%u, %u dpb slots, rate control 0x%x, %llu bit/s\n", c ? "hevc" : "h264", caps.max_width[c], caps.max_height[c], caps.max_dpb_slots[c], caps.rc_modes_mask[c], caps.max_bitrate[c]);
    if (!ctx || !(caps.codecs_mask & (1u << codec))) { printf("RESULT: codec not offered\n"); return 3; }
    if (frames <= 0) { printf("RESULT: capabilities only\n"); return 0; }

    rn_vk_venc_config_t cfg = {.codec = codec, .width = (uint32_t)w, .height = (uint32_t)h, .bit_depth = 8, .fps_num = 60, .fps_den = 1, .gop_length = 60, .rc_mode = RN_VENC_RC_VBR, .target_bitrate_bps = 8000000, .max_bitrate_bps = 12000000, .constant_qp = 26, .low_latency = true};
    if (getenv("RN_VENC_QP")) { cfg.rc_mode = RN_VENC_RC_DISABLED; cfg.constant_qp = atoi(getenv("RN_VENC_QP")); }
    if (getenv("RN_VENC_CBR")) cfg.rc_mode = RN_VENC_RC_CBR;
    const int still = getenv("RN_VENC_STILL") != NULL;
    rn_vk_venc_session_t *s = NULL;
    int e = rn_vk_venc_session_create(ctx, &cfg, &s);
    if (e || !s) { printf("RESULT: session create %d\n", e); return 4; }
    uint8_t hdr[4096];
    size_t hl = 0;
    e = rn_vk_venc_get_headers(s, hdr, sizeof(hdr), &hl);
    printf("headers: %d, %zu bytes\n", e, hl);

    FILE *out = fopen(argv[5], "wb"), *src = argc > 6 ? fopen(argv[6], "wb") : NULL;
    if (!out) { perror(argv[5]); return 1; }
    fwrite(hdr, 1, hl, out);
    const size_t ys = (size_t)w * h, cap = ys * 2 + 65536;
    uint8_t *pic = malloc(ys * 3 / 2), *bs = malloc(cap);
    double wall = 0, used = 0, worst = 0;
    size_t total = 0;
    int keys = 0;
    for (int f = 0; f < frames; f++) {
        draw(pic, pic + ys, w, h, still ? 0 : f);
        if (src) fwrite(pic, 1, ys * 3 / 2, src);
        rn_vk_venc_frame_in_t in = {.width = (uint32_t)w, .height = (uint32_t)h, .bit_depth = 8, .y_plane = pic, .y_stride = (size_t)w, .uv_plane = pic + ys, .uv_stride = (size_t)w, .pts = f};
        rn_vk_venc_frame_out_t o = {.bitstream = bs, .bitstream_cap = cap};
        const double t0 = now(), c0 = cpu();
        e = rn_vk_venc_encode_frame(s, &in, &o);
        const double dt = now() - t0;
        wall += dt; used += cpu() - c0;
        if (dt > worst) worst = dt;
        if (e || !o.bitstream_size) { printf("RESULT: frame %d failed: %d, %zu bytes, %.1f ms\n", f, e, o.bitstream_size, dt * 1e3); return 5; }   // no more work for a queue that did not answer
        if (f < 3) printf("frame %d: %zu bytes, %s, %.2f ms\n", f, o.bitstream_size, o.is_keyframe ? "key" : "delta", dt * 1e3);
        keys += o.is_keyframe;
        total += o.bitstream_size;
        fwrite(bs, 1, o.bitstream_size, out);
    }
    fclose(out);
    if (src) fclose(src);
    printf("RESULT: %d frames %dx%d, %d key, %.2f ms each (worst %.2f), %.0f fps, %.2f ms of CPU each, %.1f Mbit/s at 60 fps\n", frames, w, h, keys, wall / frames * 1e3, worst * 1e3, frames / wall, used / frames * 1e3, total * 8.0 / frames * 60 / 1e6);
    rn_vk_venc_session_destroy(s);
    return 0;
}
