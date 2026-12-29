// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Taken out of the legacy plug-in's VideoToolbox bridge (rn_vt_open_encoder, commit 809bf30), so that it does not depend on the bridge.
#include "rn_vk_venc_device.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

rn_vk_venc_ctx_t *rn_vk_venc_open_own(const char *vk_dir, rn_vk_venc_caps_t *caps) {
    memset(caps, 0, sizeof(*caps));
#define FAIL(why) do { snprintf(caps->status_reason, sizeof(caps->status_reason), "%s", why); goto fail; } while (0)
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkExtensionProperties *have = NULL;
    PFN_vkDestroyInstance destroy_instance = NULL;
    PFN_vkDestroyDevice destroy_device = NULL;

    char path[1024];
    snprintf(path, sizeof(path), "%s/libvulkan_radeon.dylib", vk_dir ? vk_dir : "");
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    PFN_vkGetInstanceProcAddr gipa = lib ? (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr") : NULL;
    PFN_vkCreateInstance create_instance = gipa ? (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance") : NULL;
    if (!create_instance) FAIL("RADV not loaded");
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "RedNavi encoder", .apiVersion = VK_API_VERSION_1_3};
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (create_instance(&ici, NULL, &inst) != VK_SUCCESS) { inst = VK_NULL_HANDLE; FAIL("no Vulkan instance"); }

#define LOAD(var, name) PFN_##name var = (PFN_##name)gipa(inst, #name)
    destroy_instance = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    destroy_device = (PFN_vkDestroyDevice)gipa(inst, "vkDestroyDevice");
    LOAD(enumerate_devices, vkEnumeratePhysicalDevices);
    LOAD(enumerate_extensions, vkEnumerateDeviceExtensionProperties);
    LOAD(queue_families, vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD(create_device, vkCreateDevice);
#undef LOAD
    if (!destroy_instance || !destroy_device || !enumerate_devices || !enumerate_extensions || !queue_families || !create_device) FAIL("RADV has no device functions");

    uint32_t ndev = 1;
    if (enumerate_devices(inst, &ndev, &phys) < 0 || !ndev || !phys) FAIL("no Vulkan device");

    static const char *const want[] = {
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
    };
    const char *on[COUNT(want)];
    uint32_t non = 0, nhave = 0;
    enumerate_extensions(phys, NULL, &nhave, NULL);
    have = calloc(nhave ? nhave : 1, sizeof(*have));
    if (!have) FAIL("out of memory");
    enumerate_extensions(phys, NULL, &nhave, have);
    for (size_t k = 0; k < COUNT(want); k++)
        for (uint32_t i = 0; i < nhave; i++)
            if (!strcmp(have[i].extensionName, want[k])) { on[non++] = want[k]; break; }

    VkQueueFamilyProperties qf[16];
    uint32_t nq = COUNT(qf);
    queue_families(phys, &nq, qf);
    int tx = -1, enc = -1;
    for (uint32_t i = 0; i < nq; i++) {
        if (tx < 0 && (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) tx = (int)i;
        if (enc < 0 && (qf[i].queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR)) enc = (int)i;
    }
    if (tx < 0 || enc < 0) FAIL("the card has no encode queue here");

    const float prio = 1.0f;
    const VkDeviceQueueCreateInfo qci[2] = {
        {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = (uint32_t)tx, .queueCount = 1, .pQueuePriorities = &prio},
        {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = (uint32_t)enc, .queueCount = 1, .pQueuePriorities = &prio},
    };
    VkPhysicalDeviceHostQueryResetFeatures hq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES, .hostQueryReset = VK_TRUE};
    VkPhysicalDeviceSynchronization2Features s2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, .pNext = &hq, .synchronization2 = VK_TRUE};
    const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &s2, .queueCreateInfoCount = 2, .pQueueCreateInfos = qci,
                                    .enabledExtensionCount = non, .ppEnabledExtensionNames = on};
    if (create_device(phys, &dci, NULL, &dev) != VK_SUCCESS) { dev = VK_NULL_HANDLE; FAIL("vkCreateDevice failed"); }

    const rn_vk_video_shared_device_t shared = {
        .instance = inst, .physical_device = phys, .device = dev, .gipa = (void *)gipa, .tx_queue_family = tx, .decode_queue_family = -1,
        .enabled_dev_extensions = on, .enabled_dev_extension_count = non,
    };
    rn_vk_venc_ctx_t *ctx = rn_vk_venc_open_shared(&shared, caps);          // fills status_reason
    if (ctx && !caps->codecs_mask) { rn_vk_venc_close(ctx); ctx = NULL; }
    if (!ctx) goto fail;
    free(have);
    return ctx;

fail:
    free(have);
    if (dev) destroy_device(dev, NULL);
    if (inst && destroy_instance) destroy_instance(inst, NULL);
    return NULL;
#undef FAIL
}
