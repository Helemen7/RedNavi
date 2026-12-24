// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
// Fence polling on unfinished work and semaphores, through RADV and the bridge.
//   vk_sync           polls and waits on an unfinished fence, then 500 binary semaphore hand-overs between the graphics and the compute queue
//   vk_sync timeline  a submit blocked on a timeline value the host signals later. RADV submits from a second thread then. The kext serves one call of a program at a time, so
//                     the submit gets a turn only between the waiting thread's calls: this passes, but takes seconds.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <vulkan/vulkan.h>
static double ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
#define CK(x) do { VkResult r_ = (x); if (r_) { printf("FAIL line %d: %s = %d\n", __LINE__, #x, r_); return 1; } } while (0)
int main(int argc, char **argv) {
  const int timeline = argc > 1 && !strcmp(argv[1], "timeline");
  VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO}; ai.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &ai; VkInstance in; CK(vkCreateInstance(&ici, 0, &in));
  uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(in, &n, &pd); if (!n) return puts("FAIL no device"), 1;
  VkQueueFamilyProperties qf[16]; n = 16; vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, qf);
  uint32_t c = ~0u, g = ~0u; for (uint32_t i = 0; i < n; i++) { if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) g = i; else if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT && c == ~0u) c = i; }
  if (g == ~0u || c == ~0u) return printf("FAIL families g %d c %d\n", g, c), 1;
  float p = 1; VkDeviceQueueCreateInfo qi[2] = {{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,0,0,g,1,&p},{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,0,0,c,1,&p}};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES}; f12.timelineSemaphore = timeline;
  VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; di.pNext = &f12; di.queueCreateInfoCount = 2; di.pQueueCreateInfos = qi; VkDevice d; CK(vkCreateDevice(pd, &di, 0, &d));
  VkQueue q[2]; vkGetDeviceQueue(d, g, 0, &q[0]); vkGetDeviceQueue(d, c, 0, &q[1]);
  VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence f; CK(vkCreateFence(d, &fi, 0, &f));
  int bad = 0; VkResult r = vkGetFenceStatus(d, f); printf("unsubmitted fence: %d (want 1, VK_NOT_READY)\n", r); bad |= r != VK_NOT_READY;
  r = vkWaitForFences(d, 1, &f, 1, 1000000); printf("wait 1 ms on it: %d (want 2, VK_TIMEOUT)\n", r); bad |= r != VK_TIMEOUT;
  VkSemaphoreTypeCreateInfo st = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO}; st.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
  VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; VkSemaphore b, t; CK(vkCreateSemaphore(d, &si, 0, &b));
  VkPipelineStageFlags w = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; double t0;
  if (timeline) {
  uint64_t one = 1; si.pNext = &st; CK(vkCreateSemaphore(d, &si, 0, &t));
  VkTimelineSemaphoreSubmitInfo ti = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO}; ti.waitSemaphoreValueCount = 1; ti.pWaitSemaphoreValues = &one;
  VkSubmitInfo s = {VK_STRUCTURE_TYPE_SUBMIT_INFO}; s.pNext = &ti; s.waitSemaphoreCount = 1; s.pWaitSemaphores = &t; s.pWaitDstStageMask = &w;
  CK(vkQueueSubmit(q[0], 1, &s, f)); r = vkGetFenceStatus(d, f); printf("submitted, blocked on a timeline value: %d (want 1)\n", r); bad |= r != VK_NOT_READY;
  VkSemaphoreSignalInfo sg = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,0,t,1}; CK(vkSignalSemaphore(d, &sg));
  t0 = ms(); r = vkWaitForFences(d, 1, &f, 1, 30000000000ull); printf("after the signal: %d (want 0), %.0f ms\n", r, ms() - t0); bad |= r != 0;
  }
  t0 = ms();
  for (int i = 0; i < 500 && !timeline && !bad; i++) { VkSubmitInfo a = {VK_STRUCTURE_TYPE_SUBMIT_INFO}; a.signalSemaphoreCount = 1; a.pSignalSemaphores = &b; r = vkQueueSubmit(q[i & 1], 1, &a, 0);
    if (!r) { VkSubmitInfo e = {VK_STRUCTURE_TYPE_SUBMIT_INFO}; e.waitSemaphoreCount = 1; e.pWaitSemaphores = &b; e.pWaitDstStageMask = &w; vkResetFences(d, 1, &f); r = vkQueueSubmit(q[!(i & 1)], 1, &e, f); }
    if (!r) r = vkWaitForFences(d, 1, &f, 1, 2000000000ull); if (r) { printf("binary semaphore between queues, round %d: %d\n", i, r); bad = 1; } }
  if (!bad && !timeline) printf("500 semaphore hand-overs between the two queues: ok, %.0f ms\n", ms() - t0); CK(vkDeviceWaitIdle(d)); puts(bad ? "FAIL" : "PASS"); return bad; }
